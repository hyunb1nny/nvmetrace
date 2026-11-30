#include <stdarg.h>
#include "common.h"

void *xalloc(size_t count, size_t size)
{
	void *p = calloc(count, size);

	if (!p)
		err(1, "calloc");
	return p;
}

void pathf(char *dst, const char *fmt, ...)
{
	va_list args;
	int len;

	va_start(args, fmt);
	len = vsnprintf(dst, PATH_MAX, fmt, args);
	va_end(args);
	if (len < 0 || len >= PATH_MAX)
		errx(1, "path too long");
}

int number(const char *s, int minimum)
{
	char *end;
	long value;

	errno = 0;
	value = strtol(s, &end, 10);
	if (errno || !*s || *end || value < minimum || value > INT_MAX)
		errx(1, "invalid number: %s", s);
	return value;
}

void write_all(int fd, const void *data, size_t size)
{
	const char *p = data;

	while (size) {
		ssize_t n = write(fd, p, size);

		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0)
			err(1, "write");
		p += n;
		size -= n;
	}
}

void read_exact(FILE *fp, void *data, size_t size)
{
	if (fread(data, 1, size, fp) != size)
		errx(1, "incomplete capture");
}

uint64_t get_le(const void *data, unsigned int bytes)
{
	const unsigned char *p = data;
	uint64_t value = 0;

	for (unsigned int i = 0; i < bytes; i++)
		value |= (uint64_t)p[i] << (8 * i);
	return value;
}

void put_le(void *data, uint64_t value, unsigned int bytes)
{
	unsigned char *p = data;

	for (unsigned int i = 0; i < bytes; i++)
		p[i] = value >> (8 * i);
}

void setting(const char *instance, const char *name, const char *value)
{
	char path[PATH_MAX];
	int fd;

	pathf(path, "%s/%s", instance, name);
	fd = open(path, O_WRONLY);
	if (fd < 0)
		err(1, "%s", path);
	write_all(fd, value, strlen(value));
	if (close(fd))
		err(1, "%s", path);
}

char *contents(const char *path)
{
	FILE *fp = fopen(path, "r");
	size_t cap = 0;
	char *data = NULL;

	if (!fp || getdelim(&data, &cap, '\0', fp) <= 0 || ferror(fp))
		err(1, "%s", path);
	fclose(fp);
	return data;
}

int action_mask(const char *arg, bool numeric)
{
	if (numeric) {
		char *end;
		unsigned long mask = strtoul(arg, &end, 16);
		if (!*arg || *end || !mask || mask > ACT_ALL)
			errx(1, "NVMe action mask must be 1, 2, or 3");
		return mask;
	}
	if (!strcmp(arg, "setup") || !strcmp(arg, "S"))
		return ACT_SETUP;
	if (!strcmp(arg, "complete") || !strcmp(arg, "C"))
		return ACT_COMPLETE;
	if (!strcmp(arg, "all"))
		return ACT_ALL;
	errx(1, "unknown NVMe action %s", arg);
}
