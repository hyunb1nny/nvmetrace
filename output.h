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
	EVENT_PID,
	SETUP_PID,
	BYTE_COUNT,
	SECTOR,
	SECTORS,
	DEV_MAJOR,
	DEV_MINOR,
	NR_FIELDS
};

struct output_row {
	uint64_t value[NR_FIELDS];
	bool present[NR_FIELDS];
	bool setup;
	uint64_t wall_ns;
	const char *comm;
	const unsigned char *pdu;
	size_t pdu_len;
};

struct output_format;
struct output_format *compile_format(const char *spec);
bool format_needs_pdu(const struct output_format *fmt);
void free_format(struct output_format *fmt);
void print_format(FILE *out, const struct output_format *fmt,
		  const struct output_row *row);
void print_table(FILE *out, char sep, const struct output_row *row);
#endif
