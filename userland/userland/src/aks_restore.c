/*
 * Supply the no-passcode system bag normally created during an iOS restore.
 * Adapted from Fajita's aks_restore; stock keybagd still loads/sets the bag.
 * Deliberately RAMFS-only: this bring-up helper must never initialize a real
 * data volume or replace an existing/corrupt system bag. No SEP protection.
 */
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <unistd.h>

#define DIR "/private/var/keybags"
#define BAG DIR "/systembag.kb"
#define TEMP BAG ".writing"

static int
write_all(int fd, const uint8_t *bytes, size_t length)
{
	while (length) {
		ssize_t n = write(fd, bytes, length);
		if (n < 0 && errno == EINTR) {
			continue;
		}
		if (n <= 0) {
			return -1;
		}
		bytes += n;
		length -= (size_t)n;
	}
	return 0;
}

int
main(void)
{
	struct stat st;
	struct statfs fs;
	io_service_t service = 0;
	io_connect_t connection = 0;
	uint64_t create[6] = { 0, UINT64_MAX, 0, 0, 0, 0 }, handle = 0;
	uint32_t count = 1;
	uint8_t bytes[0x8000] = { 0 };
	size_t length = sizeof(bytes);
	CFDataRef bag = NULL, plist = NULL;
	CFDictionaryRef dict = NULL;
	int fd = -1, result = 1, temporary_created = 0;
	kern_return_t ret;

	if (statfs("/private/var", &fs) != 0 || strcmp(fs.f_fstypename, "ramfs") != 0 ||
	    strcmp(fs.f_mntonname, "/private/var") != 0) {
		printf("aks_restore: refusing non-RAM /private/var\n");
		goto done;
	}
	if (lstat(BAG, &st) == 0) {
		printf("aks_restore: existing bag left untouched; keybagd must validate it\n");
		result = 0;
		goto done;
	}
	if (errno != ENOENT) {
		goto done;
	}
	if (lstat(TEMP, &st) == 0 || errno != ENOENT) {
		printf("aks_restore: existing recovery file left untouched\n");
		goto done;
	}
	if (mkdir(DIR, 0700) != 0 && errno != EEXIST) {
		goto done;
	}
	if (lstat(DIR, &st) != 0 || !S_ISDIR(st.st_mode) || st.st_uid != 0 || (st.st_mode & 077) != 0) {
		printf("aks_restore: unsafe keybags directory\n");
		goto done;
	}
	service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("AppleKeyStore"));
	if (service == 0 || IOServiceOpen(service, mach_task_self(), 0, &connection) != KERN_SUCCESS) {
		printf("aks_restore: no AppleKeyStore connection\n");
		goto done;
	}
	ret = IOConnectCallMethod(connection, 0x02, create, 6, NULL, 0, &handle, &count, NULL, NULL);
	if (ret != KERN_SUCCESS || count != 1 || handle == 0) {
		printf("aks_restore: create failed 0x%x (requires aks_keys=1 and entitlement)\n", ret);
		goto done;
	}
	ret = IOConnectCallMethod(connection, 0x03, &handle, 1, NULL, 0, NULL, NULL, bytes, &length);
	IOConnectCallMethod(connection, 0x04, &handle, 1, NULL, 0, NULL, NULL, NULL, NULL);
	if (ret != KERN_SUCCESS || length == 0 || length > sizeof(bytes)) {
		printf("aks_restore: save failed 0x%x\n", ret);
		goto done;
	}
	bag = CFDataCreate(NULL, bytes, (CFIndex)length);
	if (bag == NULL) {
		goto done;
	}
	const void *key = CFSTR("KeyBagKeys"), *value = bag;
	dict = CFDictionaryCreate(NULL, &key, &value, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
	if (dict == NULL) {
		goto done;
	}
	plist = CFPropertyListCreateData(NULL, dict, kCFPropertyListBinaryFormat_v1_0, 0, NULL);
	if (plist == NULL) {
		goto done;
	}
	fd = open(TEMP, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
	if (fd < 0) {
		goto done;
	}
	temporary_created = 1;
	if (write_all(fd, CFDataGetBytePtr(plist), (size_t)CFDataGetLength(plist)) != 0 || fsync(fd) != 0) {
		goto done;
	}
	if (close(fd) != 0) {
		fd = -1;
		goto done;
	}
	fd = -1;
	/* Atomic no-replace publication; never overwrite a bag created by another caller. */
	if (link(TEMP, BAG) != 0) {
		goto done;
	}
	printf("aks_restore: created RAM-only systembag.kb (%zu bag bytes, %ld plist bytes)\n",
	    length, (long)CFDataGetLength(plist));
	result = 0;
done:
	if (fd >= 0) {
		close(fd);
	}
	if (temporary_created) {
		unlink(TEMP);
	}
	if (plist) CFRelease(plist);
	if (dict) CFRelease(dict);
	if (bag) CFRelease(bag);
	if (connection) IOServiceClose(connection);
	if (service) IOObjectRelease(service);
	memset(bytes, 0, sizeof(bytes));
	if (result) {
		printf("aks_restore: initialization failed; no success substituted for keybagd\n");
	}
	return result;
}
