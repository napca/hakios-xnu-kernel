/*
 * MiniAppleKeyStore: a stand-in for Apple's AppleKeyStore (the kernel side of the keybag,
 * which on real hardware talks to the Secure Enclave), as seen by MobileKeyBag.framework
 * and libaks.
 *
 * It describes one fixed situation: a device that has no passcode -- never locked, unlocked
 * since boot. No keys exist here. The keychain (securityd) gives every item a key of its own and
 * has it wrapped by the key of the item's protection class (kAKSWrapKey) before it stores it, and
 * unwrapped (kAKSUnwrapKey) to read the item: that is answered, so that the keychain works -- but
 * with nothing secret to wrap with, the "wrapping" is a reversible transformation and protects
 * nothing. The keychain lives in /private/var, in memory, and is gone at the next start -- unless
 * the data volume is kept in the phone's flash (init/var_store.c) and the keychain with it, which
 * var_store does only when asked (var_store_keychain=1): then whoever reads the flash reads every
 * item, as good as in plaintext. The passcode-only class is refused, as on a device without a
 * passcode.
 * Requests that would need real keys or bags otherwise (creating or loading bags, keys kept in the
 * key store) are refused, logged once.
 *
 * Opt-in aks_keys=1 instead implements no-passcode bags and AES key wrap using
 * MiniAKSBag.h (shared Fajita protocol). Only device-entitled clients manage
 * bags; device/keychain-entitled clients wrap keys. Serialized bags contain the
 * device key in plaintext: no SEP, no hardware binding, no passcode protection.
 * aks_log=1 logs bounded selector metadata, never key material or passcodes.
 *
 * The protocol was worked out from the user-space side of Darwin 16.5: selectors, and the
 * DER-encoded answers ("SET of SEQUENCE { UTF8String key, INTEGER value }").
 */

#include <IOKit/IOLib.h>
#include <IOKit/IOKitKeys.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <sys/systm.h>
#include <sys/proc.h>
#include <sys/random.h>
#include <pexpert/pexpert.h>
#include <libkern/crypto/aes.h>

#include "MiniDrivers.h"
#include "MiniAKSBag.h"

enum {
	kAKSOpenCheck           = 0x00,
	kAKSCreateBag           = 0x02,
	kAKSSaveBag             = 0x03,
	kAKSUnloadBag           = 0x04,
	kAKSSetSystem           = 0x05,
	kAKSLoadBag             = 0x06,
	kAKSGetLockState        = 0x07,         /* in: handle; out: state flags */
	kAKSLockDevice          = 0x08,
	kAKSUnlockDevice        = 0x09,
	kAKSWrapKey             = 0x0a,         /* in: handle, class; a key; out: the class, the key wrapped */
	kAKSUnwrapKey           = 0x0b,         /* in: handle, class; a wrapped key; out: the key */
	kAKSUnlockBag           = 0x0c,
	kAKSGetSystem           = 0x0e,         /* out: the handle of the system keybag */
	kAKSGetDeviceState      = 0x11,         /* in: handle; out: DER */
	kAKSGetBagUUID          = 0x17,         /* out: 16 bytes */
	kAKSAssertHold          = 0x1a,
	kAKSAssertDrop          = 0x1b,
	kAKSGetConfiguration    = 0x1f,         /* in: handle; out: DER (a big buffer, so out of line) */
	kAKSLockDeviceNow       = 0x20,
	kAKSGetExtendedState    = 0x23,         /* as kAKSGetDeviceState */
	kAKSGeneration          = 0x28,
	kAKSAssertPromote       = 0x64,
	kAKSAssertConsume       = 0x65,
	kAKSNotifyStateSet      = 0x66,         /* "the first-unlock notification has been posted" */
	kAKSNotifyStateIsSet    = 0x67,
	kAKSPrewarm             = 0x73,
};

/*
 * The protection classes, numbered as libaks numbers them (key_class_ak = 6, ck, dk, aku, cku, dku, akpu:
 * Security's SecKeybagSupport.h): the last, kSecAttrAccessibleWhenPasscodeSetThisDeviceOnly, is wrapped by a
 * key only a passcode makes, and there is none.
 */
#define kAKSClassPasscodeOnly   12

/* state flags: bit 1 no passcode, bit 2 unlocked since boot */
#define kAKSStateFlags          0x6
/* lock state: 0 unlocked, 1 locked, 2 locking, 3 disabled (no passcode) */
#define kAKSLockStateDisabled   3

static uint64_t gAKSLogged[4];          /* selectors already reported */
static bool     gAKSNotifyState;
static uint32_t gAKSKeys, gAKSLog;
static uint8_t  gAKSCalls[256];
static IOLock * gAKSLock;

/* Append SEQUENCE { UTF8String key, INTEGER value } for a value below 128; returns the new length. */
static size_t
derPut(uint8_t * buf, size_t length, const char * key, uint8_t value)
{
	size_t keyLength = strlen(key);

	buf[length++] = 0x30;
	buf[length++] = (uint8_t) (keyLength + 5);
	buf[length++] = 0x0c;
	buf[length++] = (uint8_t) keyLength;
	memcpy(buf + length, key, keyLength);
	length += keyLength;
	buf[length++] = 0x02;
	buf[length++] = 0x01;
	buf[length++] = value;
	return length;
}

/* The answer to "device state": every field zero, except the two that say "no passcode, unlocked". */
static size_t
deviceState(uint8_t * buf)
{
	size_t length = 2;

	length = derPut(buf, length, "sb", 0);          /* backoff */
	length = derPut(buf, length, "sr", 0);
	length = derPut(buf, length, "ss", kAKSStateFlags);
	length = derPut(buf, length, "sas", 0);         /* assertion set */
	length = derPut(buf, length, "sfa", 0);         /* failed attempts */
	length = derPut(buf, length, "sgs", 0);         /* generation state */
	length = derPut(buf, length, "sls", kAKSLockStateDisabled);
	length = derPut(buf, length, "sgpe", 0);        /* grace period enabled */
	length = derPut(buf, length, "srcd", 0);        /* recovery countdown */
	buf[0] = 0x31;
	buf[1] = (uint8_t) (length - 2);
	return length;
}

static size_t
configuration(uint8_t * buf)
{
	size_t length = 2;

	length = derPut(buf, length, "bd", 0);          /* backoff delay */
	length = derPut(buf, length, "gp", 0);          /* grace period */
	length = derPut(buf, length, "mua", 10);        /* maximum unlock attempts */
	buf[0] = 0x31;
	buf[1] = (uint8_t) (length - 2);
	return length;
}

/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * */

class AppleKeyStore : public IOService
{
	OSDeclareDefaultStructors(AppleKeyStore);

public:
	virtual bool start(IOService * provider) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(AppleKeyStore, IOService);

bool
AppleKeyStore::start(IOService * provider)
{
	if (!IOService::start(provider)) {
		return false;
	}
	setProperty(kIOUserClientClassKey, "AppleKeyStoreUserClient");
	setName("AppleKeyStore");
	registerService();
	return true;
}

class AppleKeyStoreUserClient : public IOUserClient
{
	OSDeclareDefaultStructors(AppleKeyStoreUserClient);

	static IOReturn answer(IOExternalMethodArguments * args, const uint8_t * bytes, size_t length);
	bool fDevice, fKeychainKeys;

public:
	virtual bool initWithTask(task_t owningTask, void * securityID, UInt32 type) APPLE_KEXT_OVERRIDE;
	virtual IOReturn clientClose(void) APPLE_KEXT_OVERRIDE;
	virtual IOReturn registerNotificationPort(mach_port_t port, UInt32 type, io_user_reference_t refCon) APPLE_KEXT_OVERRIDE;
	virtual IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments * args,
	    IOExternalMethodDispatch * dispatch, OSObject * target, void * reference) APPLE_KEXT_OVERRIDE;
private:
	IOReturn method(uint32_t selector, IOExternalMethodArguments * args);
	IOReturn keysMethod(uint32_t selector, IOExternalMethodArguments * args);
};

OSDefineMetaClassAndStructors(AppleKeyStoreUserClient, IOUserClient);

static bool
hasEntitlement(task_t task, const char *name)
{
	OSObject *value = IOUserClient::copyClientEntitlement(task, name);
	bool held = value == kOSBooleanTrue;
	OSSafeReleaseNULL(value);
	return held;
}

bool
AppleKeyStoreUserClient::initWithTask(task_t owningTask, void *securityID, UInt32 type)
{
	if (!IOUserClient::initWithTask(owningTask, securityID, type)) {
		return false;
	}
	fDevice = hasEntitlement(owningTask, "com.apple.keystore.device");
	fKeychainKeys = hasEntitlement(owningTask, "com.apple.keystore.access-keychain-keys");
	return true;
}

IOReturn
AppleKeyStoreUserClient::clientClose(void)
{
	if (!isInactive()) {
		terminate();
	}
	return kIOReturnSuccess;
}

/* keybagd asks to be told about keys to back up and bags to save; there never are any. */
IOReturn
AppleKeyStoreUserClient::registerNotificationPort(mach_port_t port, UInt32 type, io_user_reference_t refCon)
{
	releaseNotificationPort(port);
	return kIOReturnSuccess;
}

/*
 * kAKSWrapKey and kAKSUnwrapKey. A wrapped key is 8 bytes longer than the key, as with AES key
 * wrap (RFC 3394), which is what callers size their buffers for: a mark, the class, and the key
 * mixed with a fixed pattern. Not encryption: there is no secret here to encrypt with. So the
 * copies on the stack are as good as the key itself, and are cleared before the call returns.
 */
static const uint8_t kWrapMark[4] = { 'H', 'K', 'w', 'r' };

static void
wrapMix(uint8_t * bytes, size_t length)
{
	for (size_t i = 0; i < length; i++) {
		bytes[i] ^= (uint8_t)(0x5a + 37 * i);
	}
}

/* A structure answer; a big buffer on the other side arrives as a memory descriptor. */
IOReturn
AppleKeyStoreUserClient::answer(IOExternalMethodArguments * args, const uint8_t * bytes, size_t length)
{
	if (args->structureOutputDescriptor != NULL) {
		IOMemoryDescriptor * out = args->structureOutputDescriptor;
		IOReturn ret;

		if (out->getLength() < length) {
			return kIOReturnNoSpace;
		}
		ret = out->prepare();
		if (ret == kIOReturnSuccess) {
			if (out->writeBytes(0, bytes, length) != length) {
				ret = kIOReturnUnderrun;
			}
			out->complete();
			if (ret == kIOReturnSuccess) {
				args->structureOutputDescriptorSize = (uint32_t) length;
			}
		}
		return ret;
	}
	if (args->structureOutput == NULL || args->structureOutputSize < length) {
		return kIOReturnNoSpace;
	}
	memcpy(args->structureOutput, bytes, length);
	args->structureOutputSize = (uint32_t) length;
	return kIOReturnSuccess;
}

/* (an asynchronous call's wake port is the driver's once it succeeds, and none is kept: given back, not left behind) */
IOReturn
AppleKeyStoreUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments * args,
    IOExternalMethodDispatch * dispatch, OSObject * target, void * reference)
{
	IOReturn result = method(selector, args);

	(void) dispatch;
	(void) target;
	(void) reference;
	if (result == kIOReturnSuccess && args->asyncWakePort != MACH_PORT_NULL) {
		releaseAsyncReference64(args->asyncReference);
	}
	if (gAKSLog == 1 && selector < 256) {
		IOLockLock(gAKSLock);
		bool say = gAKSCalls[selector] < 24;
		if (say) {
			gAKSCalls[selector]++;
		}
		IOLockUnlock(gAKSLock);
		if (say) {
			char name[32] = "?";
			proc_selfname(name, sizeof(name));
			printf("aks: %s[%d] selector=0x%x scalars=%u/%u structure=%u/%u result=0x%x\n",
			    name, proc_selfpid(), selector, args->scalarInputCount, args->scalarOutputCount,
			    args->structureInputSize, args->structureOutputSize, result);
		}
	}
	return result;
}

/* Strict, opt-in software-keybag ABI; unhandled state selectors use method(). */
IOReturn
AppleKeyStoreUserClient::keysMethod(uint32_t selector, IOExternalMethodArguments *args)
{
	const uint64_t *in = args->scalarInput;
	uint64_t *out = args->scalarOutput;
	IOReturn ret = kIOReturnSuccess;
	AKSBag *bag;
	int handle;
	if (selector >= kAKSCreateBag && selector <= kAKSLoadBag) {
		if (!fDevice) {
			return kIOReturnNotPrivileged;
		}
	} else if (selector == kAKSWrapKey || selector == kAKSUnwrapKey) {
		if (!fDevice && !fKeychainKeys) {
			return kIOReturnNotPrivileged;
		}
	}
	switch (selector) {
	case kAKSCreateBag:
		if (args->scalarInputCount != 6 || args->scalarOutputCount < 1) {
			return kIOReturnBadArgument;
		}
		/* Only a no-passcode system bag. Never claim support for other bag types. */
		if (in[0] != 0 || in[1] != UINT64_MAX || in[2] != 0 || in[3] != 0 || in[4] != 0 || in[5] != 0) {
			return kIOReturnUnsupported;
		}
		IOLockLock(gAKSLock);
		handle = bagCreate(0);
		IOLockUnlock(gAKSLock);
		if (handle < 0) {
			return kIOReturnNoResources;
		}
		out[0] = (uint64_t)handle;
		args->scalarOutputCount = 1;
		return kIOReturnSuccess;
	case kAKSSaveBag: {
		AKSBagBlob blob = {};
		if (args->scalarInputCount < 1) {
			return kIOReturnBadArgument;
		}
		IOLockLock(gAKSLock);
		bag = bagFor(in[0]);
		if (bag != NULL) {
			bagSave(bag, &blob);
		}
		IOLockUnlock(gAKSLock);
		ret = bag != NULL ? answer(args, (const uint8_t *)&blob, sizeof(blob)) : kIOReturnNotFound;
		memset_s(&blob, sizeof(blob), 0, sizeof(blob));
		return ret;
	}
	case kAKSLoadBag: {
		AKSBagBlob blob = {};
		if (args->scalarOutputCount < 1) {
			return kIOReturnBadArgument;
		}
		if (args->structureInputDescriptor != NULL) {
			IOMemoryDescriptor *desc = args->structureInputDescriptor;
			if (desc->getLength() != sizeof(blob)) {
				return kIOReturnBadArgument;
			}
			ret = desc->prepare();
			if (ret != kIOReturnSuccess) {
				return ret;
			}
			bool whole = desc->readBytes(0, &blob, sizeof(blob)) == sizeof(blob);
			desc->complete();
			if (!whole) {
				memset_s(&blob, sizeof(blob), 0, sizeof(blob));
				return kIOReturnBadArgument;
			}
		} else if (args->structureInput != NULL && args->structureInputSize == sizeof(blob)) {
			memcpy(&blob, args->structureInput, sizeof(blob));
		} else {
			return kIOReturnBadArgument;
		}
		IOLockLock(gAKSLock);
		handle = bagLoad(&blob, sizeof(blob));
		IOLockUnlock(gAKSLock);
		memset_s(&blob, sizeof(blob), 0, sizeof(blob));
		if (handle < 0) {
			return handle == -2 ? kIOReturnNoResources : kIOReturnBadArgument;
		}
		out[0] = (uint64_t)handle;
		args->scalarOutputCount = 1;
		return kIOReturnSuccess;
	}
	case kAKSUnloadBag:
		if (args->scalarInputCount < 1) {
			return kIOReturnBadArgument;
		}
		IOLockLock(gAKSLock);
		if (in[0] == 0 || bagFor(in[0]) == NULL) {
			ret = kIOReturnNotFound;
		} else if (in[0] == (uint64_t)gAKSSystem) {
			ret = kIOReturnNotPermitted;
		} else {
			bagUnload((int)in[0]);
		}
		IOLockUnlock(gAKSLock);
		return ret;
	case kAKSSetSystem:
		if (args->scalarInputCount < 1) {
			return kIOReturnBadArgument;
		}
		if (args->scalarInputCount >= 4 && in[3] != 0) {
			return kIOReturnUnsupported;
		}
		IOLockLock(gAKSLock);
		ret = bagSetSystem(in[0]) ? kIOReturnSuccess : kIOReturnNotReady;
		IOLockUnlock(gAKSLock);
		return ret;
	case kAKSGetSystem:
		if (args->scalarOutputCount < 1) {
			return kIOReturnBadArgument;
		}
		IOLockLock(gAKSLock);
		handle = gAKSSystem;
		IOLockUnlock(gAKSLock);
		if (handle < 0) {
			return kIOReturnNotFound;
		}
		out[0] = (uint64_t)handle;
		args->scalarOutputCount = 1;
		return kIOReturnSuccess;
	case kAKSGetBagUUID: {
		uint8_t uuid[16];
		if (args->scalarInputCount < 1) {
			return kIOReturnBadArgument;
		}
		IOLockLock(gAKSLock);
		bag = bagFor(in[0]);
		if (bag != NULL) {
			memcpy(uuid, bag->uuid, sizeof(uuid));
		}
		IOLockUnlock(gAKSLock);
		return bag != NULL ? answer(args, uuid, sizeof(uuid)) : kIOReturnNotFound;
	}
	case kAKSWrapKey:
	case kAKSUnwrapKey: {
		uint8_t bytes[72] = {};
		size_t length = args->structureInputSize;
		bool wrapping = selector == kAKSWrapKey;
		if (args->scalarInputCount < 2 || args->structureInput == NULL || length % 8 != 0 ||
		    (wrapping ? (length < 16 || length > 64) : (length < 24 || length > 72))) {
			return kIOReturnBadArgument;
		}
		uint64_t keyClass = in[1] & 0xff;
		if (keyClass < 1 || keyClass > AKS_CLASSES) {
			return kIOReturnBadArgument;
		}
		if (keyClass == kAKSClassPasscodeOnly) {
			return kIOReturnNotPermitted;
		}
		IOLockLock(gAKSLock);
		bag = bagFor(in[0]);
		if (bag == NULL) {
			ret = kIOReturnNotReady;
		} else if (wrapping) {
			kwWrap(bag->classKey[keyClass - 1], (const uint8_t *)args->structureInput, length, bytes);
		} else if (!kwUnwrap(bag->classKey[keyClass - 1], (const uint8_t *)args->structureInput, length, bytes)) {
			ret = kIOReturnNotPermitted;
		}
		IOLockUnlock(gAKSLock);
		if (ret == kIOReturnSuccess) {
			if (wrapping && args->scalarOutputCount >= 1) {
				out[0] = in[1];
				args->scalarOutputCount = 1;
			}
			ret = answer(args, bytes, wrapping ? length + 8 : length - 8);
		}
		memset_s(bytes, sizeof(bytes), 0, sizeof(bytes));
		return ret;
	}
	default:
		return kIOReturnInvalid;
	}
}

IOReturn
AppleKeyStoreUserClient::method(uint32_t selector, IOExternalMethodArguments * args)
{
	static const uint8_t bagUUID[16] = { 0x72, 0x65, 0x64, 0x77, 0x6f, 0x6f, 0x64, 0x00, 0x6b, 0x65, 0x79, 0x62, 0x61, 0x67, 0x00, 0x01 };
	uint8_t der[128];
	uint64_t * out = args->scalarOutput;

	if (gAKSKeys == 1) {
		IOReturn ret = keysMethod(selector, args);
		if (ret != kIOReturnInvalid) {
			return ret;
		}
	}
	switch (selector) {
	case kAKSOpenCheck:
	case kAKSLockDevice:
	case kAKSLockDeviceNow:
	case kAKSUnlockDevice:
	case kAKSUnlockBag:
	case kAKSAssertHold:
	case kAKSAssertDrop:
	case kAKSAssertPromote:
	case kAKSAssertConsume:
	case kAKSPrewarm:
		return kIOReturnSuccess;

	case kAKSGetLockState:
		if (args->scalarOutputCount < 1) {
			return kIOReturnBadArgument;
		}
		out[0] = kAKSStateFlags;
		args->scalarOutputCount = 1;
		return kIOReturnSuccess;

	case kAKSGetSystem:
	case kAKSGeneration:
		if (args->scalarOutputCount >= 1) {
			out[0] = 0;
			args->scalarOutputCount = 1;
		}
		return kIOReturnSuccess;

	case kAKSGetDeviceState:
	case kAKSGetExtendedState:
		return answer(args, der, deviceState(der));

	case kAKSGetConfiguration:
		return answer(args, der, configuration(der));

	case kAKSGetBagUUID:
		return answer(args, bagUUID, sizeof(bagUUID));

	case kAKSNotifyStateSet:
		gAKSNotifyState = true;
		return kIOReturnSuccess;

	case kAKSWrapKey: {
		uint8_t wrapped[8 + 64];
		size_t length = args->structureInputSize;
		IOReturn ret;

		if (args->structureInput == NULL || length == 0 || length > 64 || args->scalarInputCount < 2) {
			return kIOReturnBadArgument;
		}
		/* (the class as the wrapped key keeps it: its low byte) */
		if ((uint8_t)args->scalarInput[1] == kAKSClassPasscodeOnly) {
			return kIOReturnNotPermitted;
		}
		memcpy(wrapped, kWrapMark, sizeof(kWrapMark));
		wrapped[4] = (uint8_t)args->scalarInput[1];
		wrapped[5] = wrapped[6] = wrapped[7] = 0;
		memcpy(wrapped + 8, args->structureInput, length);
		wrapMix(wrapped + 8, length);
		if (args->scalarOutputCount >= 1) {
			out[0] = args->scalarInput[1];
			args->scalarOutputCount = 1;
		}
		ret = answer(args, wrapped, 8 + length);
		memset_s(wrapped, sizeof(wrapped), 0, sizeof(wrapped));
		return ret;
	}

	case kAKSUnwrapKey: {
		uint8_t key[64];
		const uint8_t * wrapped = (const uint8_t *)args->structureInput;
		size_t length = args->structureInputSize;
		IOReturn ret;

		if (wrapped == NULL || length <= 8 || length > 8 + sizeof(key) || memcmp(wrapped, kWrapMark, sizeof(kWrapMark)) != 0) {
			return kIOReturnBadArgument;
		}
		/* a key wrapped for one class is not given out to a caller that asks for it under another */
		if (args->scalarInputCount >= 2 && wrapped[4] != (uint8_t)args->scalarInput[1]) {
			return kIOReturnNotPermitted;
		}
		memcpy(key, wrapped + 8, length - 8);
		wrapMix(key, length - 8);
		ret = answer(args, key, length - 8);
		memset_s(key, sizeof(key), 0, sizeof(key));
		return ret;
	}

	case kAKSNotifyStateIsSet:
		if (args->scalarOutputCount < 1) {
			return kIOReturnBadArgument;
		}
		out[0] = gAKSNotifyState;
		args->scalarOutputCount = 1;
		return kIOReturnSuccess;

	default:
		break;
	}

	if (selector < 256 && !(gAKSLogged[selector / 64] & (1ULL << (selector % 64)))) {
		char procname[32] = "?";

		gAKSLogged[selector / 64] |= 1ULL << (selector % 64);
		proc_selfname(procname, sizeof(procname));
		IOLog("MiniAppleKeyStore: %s[%d] selector 0x%x not implemented (scalars %u in, %u out; structure %u in, %u out)\n",
		    procname, proc_selfpid(), selector, args->scalarInputCount, args->scalarOutputCount, args->structureInputSize,
		    args->structureOutputSize);
	}
	return kIOReturnUnsupported;
}

/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * */

void
MiniAppleKeyStoreStart(void)
{
	/* user space looks for it by class, and by the path IOService:/IOResources/AppleKeyStore */
	IOService * resources = IOService::getResourceService();
	AppleKeyStore * store = OSTypeAlloc(AppleKeyStore);
	PE_parse_boot_argn("aks_keys", &gAKSKeys, sizeof(gAKSKeys));
	PE_parse_boot_argn("aks_log", &gAKSLog, sizeof(gAKSLog));
	gAKSLock = IOLockAlloc();
	if (gAKSLock == NULL) {
		OSSafeReleaseNULL(store);
		printf("MiniAppleKeyStore: cannot allocate bag lock\n");
		return;
	}
	if (gAKSKeys == 1) {
		/* No AppleEffaceableStorage/SEP: keybagd must read the plain plist. */
		IORegistryEntry *defaults = IORegistryEntry::fromPath("/defaults", gIODTPlane);
		OSData *yes = OSData::withBytes("\1\0\0\0", 4);
		if (defaults == NULL || yes == NULL || !defaults->setProperty("no-effaceable-storage", yes)) {
			printf("MiniAppleKeyStore: cannot publish no-effaceable-storage\n");
		} else {
			printf("MiniAppleKeyStore: software no-passcode bags; no effaceable storage or SEP protection\n");
		}
		OSSafeReleaseNULL(yes);
		OSSafeReleaseNULL(defaults);
	}

	if (resources == NULL || store == NULL || !store->init() || !store->attach(resources)) {
		OSSafeReleaseNULL(store);
		IOLog("MiniAppleKeyStore: cannot create the service\n");
		return;
	}
	if (!store->start(resources)) {
		store->detach(resources);
	}
	store->release();
}
