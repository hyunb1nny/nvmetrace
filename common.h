#ifndef NVMTRACE_COMMON_H
#define NVMTRACE_COMMON_H

#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <json-c/json.h>
#include <limits.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define MAGIC "NVMCMD1\n"
#define MAX_FRAME (64U << 20)
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))

void *xalloc(size_t count, size_t size);
void pathf(char *dst, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
#define TOOL_VERSION "1.1"
enum { ACT_SETUP = 1, ACT_COMPLETE = 2, ACT_ALL = 3 };
int action_mask(const char *arg, bool numeric);
int number(const char *s, int minimum);
void write_all(int fd, const void *data, size_t size);
void read_exact(FILE *fp, void *data, size_t size);
uint64_t get_le(const void *data, unsigned int bytes);
void put_le(void *data, uint64_t value, unsigned int bytes);
char *contents(const char *path);
void setting(const char *instance, const char *name, const char *value);
#endif
