#include <ctype.h>
#include <time.h>
#include <inttypes.h>
#include "output.h"

static const char *const names[] = {
	"time_ns", "cpu",     "ctrl", "qid",	   "cid",   "action",
	"nsid",	   "opcode",  "slba", "nlb",	   "plid",  "setup_complete_ns",
	"status",  "retries", "pid",  "setup_pid", "bytes", "sector",
	"sectors", "major",   "minor"};

enum {
	LITERAL = NR_FIELDS,
	ACTION_CODE,
	SECONDS,
	NANOSECONDS,
	MICROSECONDS,
	DIRECTION,
	COMM,
	PDU,
	DEVICE,
	WALL_TIME
};
struct token {
	int field, width;
	bool zero;
	const char *text;
	size_t len;
};
struct output_format {
	size_t count;
	struct token tokens[];
};

static int named_field(const char **spec)
{
	const char *start = *spec, *end = strchr(start, '}');
	if (!end)
		errx(1, "missing } in format");
	*spec = end + 1;
	for (int i = 0; i < NR_FIELDS; i++)
		if (strlen(names[i]) == (size_t)(end - start) &&
		    !strncmp(names[i], start, end - start))
			return i;
	errx(1, "unknown format field %.*s", (int)(end - start), start);
}

struct output_format *compile_format(const char *spec)
{
	/* At most one token per input byte. Literal spans refer to argv. */
	struct output_format *fmt =
		xalloc(1, sizeof(*fmt) + strlen(spec) * sizeof(struct token));
	while (*spec) {
		struct token *t = &fmt->tokens[fmt->count++];
		if (*spec == '\\') {
			const char *escapes = "bnrt\\";
			const char *p = *++spec ? strchr(escapes, *spec) : NULL;
			if (!p)
				errx(1, "invalid escape in format");
			t->field = LITERAL;
			t->text = "\b\n\r\t\\" + (p - escapes);
			t->len = 1;
			spec++;
			continue;
		}
		if (*spec != '%' || spec[1] == '%') {
			t->field = LITERAL;
			t->text = *spec == '%' ? ++spec : spec;
			t->len = *spec == '%' ? 1 : strcspn(spec, "%\\");
			spec += t->len;
			continue;
		}
		spec++;
		bool left = *spec == '-';
		if (left)
			spec++;
		t->zero = *spec == '0' && !left;
		while (isdigit((unsigned char)*spec)) {
			t->width = t->width * 10 + (*spec++ - '0');
			if (t->width > 1024)
				errx(1, "format width exceeds 1024");
		}
		switch (*spec++) {
		case 'a':
			t->field = ACTION_CODE;
			break;
		case 'c':
			t->field = CPU;
			break;
		case 'p':
			t->field = EVENT_PID;
			break;
		case 'd':
			t->field = DIRECTION;
			break;
		case 'S':
			t->field = SECTOR;
			break;
		case 'n':
			t->field = SECTORS;
			break;
		case 'N':
			t->field = BYTE_COUNT;
			break;
		case 'z':
			t->field = WALL_TIME;
			break;
		case 'C':
			t->field = COMM;
			break;
		case 'P':
			t->field = PDU;
			break;
		case 'M':
			t->field = DEV_MAJOR;
			break;
		case 'm':
			t->field = DEV_MINOR;
			break;
		case 'D':
			t->field = DEVICE;
			break;
		case 'e':
			t->field = STATUS;
			break;
		case 'T':
			t->field = SECONDS;
			break;
		case 't':
			t->field = NANOSECONDS;
			t->zero = true;
			if (!t->width)
				t->width = 9;
			break;
		case 'u':
			t->field = MICROSECONDS;
			break;
		case '{':
			t->field = named_field(&spec);
			break;
		default:
			errx(1, "unsupported format conversion (see --help)");
		}
		if (left)
			t->width = -t->width;
	}
	return fmt;
}

bool format_needs_pdu(const struct output_format *fmt)
{
	if (fmt)
		for (size_t i = 0; i < fmt->count; i++)
			if (fmt->tokens[i].field == PDU)
				return true;
	return false;
}

void free_format(struct output_format *fmt)
{
	free(fmt);
}

void print_format(FILE *out, const struct output_format *fmt,
		  const struct output_row *r)
{
	for (size_t i = 0; i < fmt->count; i++) {
		const struct token *t = &fmt->tokens[i];
		int field = t->field;
		uint64_t n;
		if (field == LITERAL) {
			fwrite(t->text, 1, t->len, out);
			continue;
		}
		if (field == WALL_TIME) {
			char text[32] = "";
			if (r->wall_ns) {
				time_t seconds = r->wall_ns / 1000000000;
				struct tm local;
				if (localtime_r(&seconds, &local))
					snprintf(text, sizeof(text),
						 "%02d:%02d:%02d.%06u", local.tm_hour,
						 local.tm_min, local.tm_sec,
						 (unsigned)(r->wall_ns % 1000000000) /
							 1000);
			}
			fprintf(out, "%*s", t->width, text);
			continue;
		}
		if (field == DEVICE) {
			if (r->present[DEV_MAJOR])
				fprintf(out, "%3" PRIu64 ",%-3" PRIu64,
					r->value[DEV_MAJOR], r->value[DEV_MINOR]);
			continue;
		}
		if (field == COMM) {
			fprintf(out, "%*s", t->width, r->comm ? r->comm : "");
			continue;
		}
		if (field == PDU) {
			for (size_t j = 0; j < r->pdu_len; j++)
				fprintf(out, "%s%02x", j ? " " : "", r->pdu[j]);
			continue;
		}
		if (field == EVENT_ACTION || field == ACTION_CODE) {
			const char *act = field == EVENT_ACTION
						  ? (r->setup ? "setup" : "complete")
						  : (r->setup ? "S" : "C");
			fprintf(out, "%*s", t->width, act);
			continue;
		}
		if (field == DIRECTION) {
			const char *direction = "";
			if (r->value[QID] && r->present[OPCODE]) {
				switch (r->value[OPCODE]) {
				case 0:
					direction = "F";
					break;
				case 1:
					direction = "W";
					break;
				case 2:
					direction = "R";
					break;
				}
			}
			fprintf(out, "%*s", t->width, direction);
			continue;
		}
		if (field == MICROSECONDS)
			field = LATENCY;
		if (field == SECONDS || field == NANOSECONDS)
			field = TIME_NS;
		if (!r->present[field]) {
			fprintf(out, "%*s", t->width, "");
			continue;
		}
		n = r->value[field];
		if (t->field == SECONDS)
			n /= 1000000000;
		if (t->field == NANOSECONDS)
			n %= 1000000000;
		if (t->field == MICROSECONDS)
			n /= 1000;
		fprintf(out, t->zero && t->width > 0 ? "%0*" PRIu64 : "%*" PRIu64,
			t->width, n);
	}
}

void print_table(FILE *out, char sep, const struct output_row *row)
{
	for (int i = 0; i <= RETRIES; i++) {
		if (i)
			fputc(sep, out);
		if (!row)
			fputs(names[i], out);
		else if (i == EVENT_ACTION)
			fputs(row->setup ? "setup" : "complete", out);
		else if (row->present[i])
			fprintf(out, "%" PRIu64, row->value[i]);
	}
	fputc('\n', out);
}
