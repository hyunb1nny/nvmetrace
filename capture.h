#ifndef NVMTRACE_CAPTURE_H
#define NVMTRACE_CAPTURE_H
#include "common.h"
void install_handlers(void);
int capture(const char *dir, json_object *meta, const char *prefix, int seconds,
	    bool snapshot, bool strict);
#endif
