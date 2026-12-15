/* /sbin/launchd on the installed read-only system; no RAM-helper mount. */
#include "mini.h"

int
main(int argc, char **argv, char **envp)
{
	char *next[] = { "/hakios/sbin/init", NULL };
	(void)argc;
	(void)argv;
	execve(next[0], next, envp);
	printf("stage0installed: cannot execute installed init: %s\n", strerror(errno));
	reboot(0x08 /* RB_HALT */);
	return 1;
}
