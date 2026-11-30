/* Test-only kernel substitutes for running the collector CLI on /dev/null. */
#include <linux/nvme_ioctl.h>
#include <sys/ioctl.h>
#include "../common.h"

char *__real_realpath(const char *, char *);
char *__real_contents(const char *);

char *__wrap_realpath(const char *path, char *resolved)
{
	if (!strcmp(path, "/sys/dev/char/1:3"))
		return strcpy(resolved, "/fixture/ng0n1");
	return __real_realpath(path, resolved);
}

char *__wrap_contents(const char *path)
{
	if (!strcmp(path, "/sys/class/nvme/nvme0/transport"))
		return strdup("pcie\n");
	return __real_contents(path);
}

int __wrap_ioctl(int fd, unsigned long request, ...)
{
	(void)fd;
	if (request != NVME_IOCTL_ID)
		errx(1, "unexpected fixture ioctl");
	return 3;
}

char *__wrap_mkdtemp(char *path)
{
	/* The test provides the files tracefs normally creates with an instance. */
	return access(path, F_OK) == 0 ? path : NULL;
}
