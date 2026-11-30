#ifndef NVME_OUTPUT_H
#define NVME_OUTPUT_H
#include "common.h"

enum field_id {
	TIME_NS,
	CPU,
	CTRL,
	QID,
	CID,
	EVENT_ACTION,
	NSID,
	OPCODE,
	SLBA,
	NLB,
	PLID,
	LATENCY,
	STATUS,
	RETRIES,
	NR_FIELDS
};

struct output_row {
	uint64_t value[NR_FIELDS];
	bool present[NR_FIELDS];
	bool setup;
};

struct output_format;
struct output_format *compile_format(const char *spec);
void free_format(struct output_format *fmt);
void print_format(FILE *out, const struct output_format *fmt,
		  const struct output_row *row);
void print_table(FILE *out, char sep, const struct output_row *row);
#endif
