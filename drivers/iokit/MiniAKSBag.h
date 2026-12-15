/*
 * Software no-passcode bags, adapted from the Fajita MiniAppleKeyStore.
 * No SEP/UID secret: the serialized device key is plaintext. This provides
 * RFC3394 integrity, not protection from anyone who can read the bag file.
 * Callers serialize all access with gAKSLock. Also compiled by host tests.
 */
#ifndef MINI_AKS_BAG_H
#define MINI_AKS_BAG_H

#define AKS_CLASSES 16
#define AKS_KEY 32
#define AKS_BAGS 8
#define AKS_BAG_MAGIC 0x42574b52U
#define AKS_BAG_VERSION 1

struct AKSBag {
	bool used;
	uint32_t type;
	uint8_t uuid[16], deviceKey[AKS_KEY], classKey[AKS_CLASSES][AKS_KEY];
};
struct AKSBagBlob {
	uint32_t magic, version, type, classes;
	uint8_t uuid[16], deviceKey[AKS_KEY], wrapped[AKS_CLASSES * AKS_KEY + 8];
};
static_assert(sizeof(AKSBagBlob) == 584, "bag serialization layout");
static AKSBag gAKSBag[AKS_BAGS];
static int gAKSSystem = -1;
static const uint8_t kKWDefaultIV[8] = { 0xa6, 0xa6, 0xa6, 0xa6, 0xa6, 0xa6, 0xa6, 0xa6 };
static const uint8_t kAKSZeroIV[16] = { 0 };

static void
kwWrap(const uint8_t kek[32], const uint8_t *in, size_t length, uint8_t *out)
{
	aes_encrypt_ctx ctx;
	uint8_t b[16];
	size_t n = length / 8;

	aes_encrypt_key256(kek, &ctx);
	memcpy(b, kKWDefaultIV, 8);
	memmove(out + 8, in, length);
	for (size_t j = 0; j < 6; j++) {
		for (size_t i = 1; i <= n; i++) {
			uint64_t t = n * j + i;
			memcpy(b + 8, out + 8 * i, 8);
			aes_encrypt_cbc(b, kAKSZeroIV, 1, b, &ctx);
			for (int k = 0; k < 8; k++) {
				b[7 - k] ^= (uint8_t)(t >> (8 * k));
			}
			memcpy(out + 8 * i, b + 8, 8);
		}
	}
	memcpy(out, b, 8);
	memset_s(&ctx, sizeof(ctx), 0, sizeof(ctx));
	memset_s(b, sizeof(b), 0, sizeof(b));
}

static bool
kwUnwrap(const uint8_t kek[32], const uint8_t *in, size_t length, uint8_t *out)
{
	aes_decrypt_ctx ctx;
	uint8_t b[16];
	size_t n = length / 8 - 1;
	int differ = 0;

	aes_decrypt_key256(kek, &ctx);
	memcpy(b, in, 8);
	memmove(out, in + 8, length - 8);
	for (size_t j = 6; j-- > 0;) {
		for (size_t i = n; i >= 1; i--) {
			uint64_t t = n * j + i;
			for (int k = 0; k < 8; k++) {
				b[7 - k] ^= (uint8_t)(t >> (8 * k));
			}
			memcpy(b + 8, out + 8 * (i - 1), 8);
			aes_decrypt_cbc(b, kAKSZeroIV, 1, b, &ctx);
			memcpy(out + 8 * (i - 1), b + 8, 8);
		}
	}
	for (int k = 0; k < 8; k++) {
		differ |= b[k] ^ kKWDefaultIV[k];
	}
	memset_s(&ctx, sizeof(ctx), 0, sizeof(ctx));
	memset_s(b, sizeof(b), 0, sizeof(b));
	if (differ) {
		memset_s(out, length - 8, 0, length - 8);
	}
	return differ == 0;
}

static AKSBag *
bagFor(uint64_t handle)
{
	if (handle == 0 && gAKSSystem >= 0) {
		handle = (uint64_t)gAKSSystem;
	}
	return handle < AKS_BAGS && gAKSBag[handle].used ? &gAKSBag[handle] : NULL;
}

static int
bagSlot(void)
{
	for (int i = 1; i < AKS_BAGS; i++) {
		if (!gAKSBag[i].used) {
			return i;
		}
	}
	return -1;
}

static int
bagCreate(uint32_t type)
{
	int handle = bagSlot();
	if (handle < 0) {
		return -1;
	}
	AKSBag *bag = &gAKSBag[handle];
	bag->type = type;
	read_random(bag->uuid, sizeof(bag->uuid));
	bag->uuid[6] = (bag->uuid[6] & 0x0f) | 0x40;
	bag->uuid[8] = (bag->uuid[8] & 0x3f) | 0x80;
	read_random(bag->deviceKey, sizeof(bag->deviceKey));
	read_random(bag->classKey, sizeof(bag->classKey));
	bag->used = true;
	return handle;
}

static size_t
bagSave(const AKSBag *bag, AKSBagBlob *blob)
{
	blob->magic = AKS_BAG_MAGIC;
	blob->version = AKS_BAG_VERSION;
	blob->type = bag->type;
	blob->classes = AKS_CLASSES;
	memcpy(blob->uuid, bag->uuid, sizeof(blob->uuid));
	memcpy(blob->deviceKey, bag->deviceKey, sizeof(blob->deviceKey));
	kwWrap(bag->deviceKey, &bag->classKey[0][0], sizeof(bag->classKey), blob->wrapped);
	return sizeof(*blob);
}

/* Validate every load, even a duplicate UUID. Never trust caller-supplied identity. */
static int
bagLoad(const AKSBagBlob *blob, size_t length)
{
	AKSBag candidate = {};
	int handle = -1;
	if (length != sizeof(*blob) || blob->magic != AKS_BAG_MAGIC ||
	    blob->version != AKS_BAG_VERSION || blob->classes != AKS_CLASSES || blob->type != 0) {
		return -1;
	}
	if (!kwUnwrap(blob->deviceKey, blob->wrapped, sizeof(blob->wrapped), &candidate.classKey[0][0])) {
		memset_s(&candidate, sizeof(candidate), 0, sizeof(candidate));
		return -1;
	}
	candidate.used = true;
	candidate.type = blob->type;
	memcpy(candidate.uuid, blob->uuid, sizeof(candidate.uuid));
	memcpy(candidate.deviceKey, blob->deviceKey, sizeof(candidate.deviceKey));
	for (int i = 1; i < AKS_BAGS; i++) {
		if (i != gAKSSystem && gAKSBag[i].used &&
		    memcmp(gAKSBag[i].uuid, candidate.uuid, sizeof(candidate.uuid)) == 0) {
			if (gAKSBag[i].type == candidate.type &&
			    memcmp(gAKSBag[i].deviceKey, candidate.deviceKey, sizeof(candidate.deviceKey)) == 0 &&
			    memcmp(gAKSBag[i].classKey, candidate.classKey, sizeof(candidate.classKey)) == 0) {
				handle = i;
			}
			memset_s(&candidate, sizeof(candidate), 0, sizeof(candidate));
			return handle;
		}
	}
	handle = bagSlot();
	if (handle >= 0) {
		gAKSBag[handle] = candidate;
	}
	memset_s(&candidate, sizeof(candidate), 0, sizeof(candidate));
	return handle < 0 ? -2 : handle;
}

static void
bagUnload(int handle)
{
	memset_s(&gAKSBag[handle], sizeof(gAKSBag[handle]), 0, sizeof(gAKSBag[handle]));
	if (gAKSSystem == handle) {
		gAKSSystem = -1;
	}
}

/* Copy before dropping old state: source may alias the previous system bag. */
static bool
bagSetSystem(uint64_t source)
{
	AKSBag *bag = bagFor(source);
	if (bag == NULL || source == 0) {
		return false;
	}
	if (source == (uint64_t)gAKSSystem) {
		return true;
	}
	int slot = gAKSSystem >= 0 ? gAKSSystem : bagSlot();
	if (slot < 0) {
		return false;
	}
	gAKSBag[slot] = *bag;
	gAKSSystem = slot;
	return true;
}
#endif
