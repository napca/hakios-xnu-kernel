/* Explicit two-boot persistence probe. Only seed writes; verify never creates data. */
#include "mini.h"

#define PROBE_DIR "/private/var/db/hakios-persistence"
#define PROBE_FILE PROBE_DIR "/poco-f1-v1.bin"
#define PROBE_TMP PROBE_DIR "/poco-f1-v1.tmp"
#define PROBE_ATTR "user.hakios.persistence"
static const char token[] = "poco-f1-PUBLIC00-persistent-var-v1";

static int
on_apfs(void)
{
	char text[8192];
	size_t n = sizeof(text) - 1;

	if (sysctlbyname("kern.apfs_rw", text, &n, NULL, 0) != 0) {
		return 0;
	}
	text[n < sizeof(text) ? n : sizeof(text) - 1] = 0;
	for (const char *p = text; *p; p++) {
		if (strncmp(p, "/private/var:", 13) == 0) {
			return 1;
		}
	}
	return 0;
}

int
main(int argc, char **argv, char **envp)
{
	static unsigned char expected[16384], actual[16384];
	char attr[sizeof(token)];
	struct stat st;
	int fd, seed = argc == 2 && strcmp(argv[1], "seed") == 0;
	ssize_t n;

	(void)envp;
	if (argc != 2 || (!seed && strcmp(argv[1], "verify") != 0) || !on_apfs()) {
		printf("VAR_PERSIST FAIL: expected seed|verify on real APFS /private/var\n");
		return 1;
	}
	for (unsigned i = 0; i < sizeof(expected); i++) {
		expected[i] = (unsigned char)((i * 37U + i / 251U) & 255U);
	}
	memcpy(expected, token, sizeof(token));
	if (seed) {
		if (mkdir(PROBE_DIR, 0700) != 0 &&
		    (lstat(PROBE_DIR, &st) != 0 || (st.st_mode & S_IFMT) != S_IFDIR)) {
			goto fail;
		}
		/* A prior successful probe must be verified, never overwritten by a retry. */
		if (lstat(PROBE_FILE, &st) == 0) {
			printf("VAR_PERSIST FAIL: seed already exists; use verify\n");
			return 1;
		}
		fd = open(PROBE_TMP, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
		if (fd < 0) {
			goto fail;
		}
		n = write(fd, expected, sizeof(expected));
		if (n != sizeof(expected) || fsync(fd) != 0) {
			close(fd);
			goto fail;
		}
		close(fd);
		if (setxattr(PROBE_TMP, PROBE_ATTR, token, sizeof(token), 0, XATTR_NOFOLLOW) != 0 ||
		    rename(PROBE_TMP, PROBE_FILE) != 0) {
			goto fail;
		}
		(void)mini_syscall(36 /* SYS_sync */, 0, 0, 0, 0, 0, 0);
	}
	if (lstat(PROBE_FILE, &st) != 0 || (st.st_mode & S_IFMT) != S_IFREG || st.st_size != sizeof(expected)) {
		goto fail;
	}
	fd = open(PROBE_FILE, O_RDONLY | O_NOFOLLOW, 0);
	if (fd < 0) {
		goto fail;
	}
	n = read(fd, actual, sizeof(actual));
	close(fd);
	if (n != sizeof(actual) || memcmp(actual, expected, sizeof(actual)) != 0 ||
	    getxattr(PROBE_FILE, PROBE_ATTR, attr, sizeof(attr), 0, XATTR_NOFOLLOW) != sizeof(token) ||
	    memcmp(attr, token, sizeof(token)) != 0) {
		goto fail;
	}
	printf("VAR_PERSIST PASS: %s token=%s bytes=16384 xattr=verified actual_apfs=1\n", argv[1], token);
	return 0;
fail:
	printf("VAR_PERSIST FAIL: %s errno=%d (%s)\n", argv[1], errno, strerror(errno));
	return 1;
}
