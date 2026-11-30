#ifndef NVMTRACE_STATS_H
#define NVMTRACE_STATS_H
#include "common.h"

void account_task(int pid, const char *group, bool setup, int opcode, uint64_t bytes);
void print_tasks(FILE *out, char sort, bool show_bytes);
#endif
