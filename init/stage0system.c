/* Bootstrap for system_helpers=1: helpers live in /hakios on the installed
 * read-only system, not on md1. md1 remains available for early firmware reads.
 * This program never writes storage and never initializes a data volume.
 */
#include "mini.h"

int
main(int argc, char **argv, char **envp)
{
	static const char switch_to[] = "/flash private/preboot";
	char *next[] = { "/hakios/sbin/init", NULL };
	int fd = open("/dev/console", O_RDWR, 0);
	struct stat st;

	(void)argc;
	(void)argv;
	dup2(fd, 0);
	dup2(fd, 1);
	dup2(fd, 2);
	if (fd > 2) close(fd);
	printf("stage0system: installed read-only system and helpers on /dev/ufs_darwin\n");
	if (mount("apfs", "/flash", MNT_RDONLY, (void *)"/dev/ufs_darwin") != 0) {
		printf("stage0system: cannot mount system: %s\n", strerror(errno));
	} else if (lstat("/flash/hakios/sbin/init", &st) != 0 || (st.st_mode & S_IFMT) != S_IFREG) {
		printf("stage0system: installed init absent or not a regular file\n");
	} else if (sysctlbyname("kern.hakios_switch_root", NULL, NULL,
	    switch_to, sizeof(switch_to) - 1) != 0) {
		printf("stage0system: cannot switch root: %s\n", strerror(errno));
	} else if (chdir("/") != 0) {
		printf("stage0system: cannot enter new root: %s\n", strerror(errno));
	} else {
		execve(next[0], next, envp);
		printf("stage0system: cannot execute installed init: %s\n", strerror(errno));
	}
	/* No empty-RAM fallback that could look like successfully restored data. */
	reboot(0x08 /* RB_HALT */);
	return 1;
}
