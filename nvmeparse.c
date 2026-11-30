#include <ctype.h>
#include <inttypes.h>
#include <search.h>
#include <sys/stat.h>
#include "common.h"

struct field {
	size_t offset, size;
};

struct layout {
	int id;
	struct field ctrl, qid, cid, nsid, opcode, dwords, status, retries;
};

struct command {
	unsigned int nsid, opcode, blocks;
	uint64_t slba;
	int plid;
};

struct event {
	uint64_t ts, order;
	unsigned int cpu, ctrl, qid, cid, status, retries;
	bool setup;
	struct command cmd;
};

struct cpu {
	FILE *fp;
	unsigned char *page;
	size_t pos, end;
	uint64_t ts, progress, bytes;
	unsigned int id;
};

struct request {
	unsigned int ctrl, qid, cid;
	uint64_t ts;
	struct command cmd;
	bool collision;
};

static struct layout setup = {.id = -1}, complete = {.id = -1};
static struct field timestamp, commit, data;
static size_t page_size, nr_cpus;
static struct cpu *cpus;
static struct event *heap;
static size_t nr_events, capacity;
static uint64_t serial, first_ts, last_ts, outstanding, collisions, unmatched;
static uint64_t setups, completions, loss;
static void *requests;
static unsigned int namespace_id;
static int qid_filter = -1;
static bool summary, strict, have_first;
static char sep = '\t';
static FILE *out;

static json_object *member(json_object *obj, const char *name, enum json_type type)
{
	json_object *value;

	if (!json_object_object_get_ex(obj, name, &value) ||
	    !json_object_is_type(value, type))
		errx(1, "missing or invalid metadata field %s", name);
	return value;
}

static uint64_t integer(json_object *obj, const char *name)
{
	int64_t n = json_object_get_int64(member(obj, name, json_type_int));

	if (n < 0)
		errx(1, "negative metadata field %s", name);
	return n;
}

static const char *string(json_object *obj, const char *name)
{
	return json_object_get_string(member(obj, name, json_type_string));
}

/* Match the declarator name, including tracefs fixed-size arrays. */
static struct field find_field(const char *fmt, const char *name)
{
	const char *p = fmt;
	size_t len = strlen(name);

	while ((p = strstr(p, "field:"))) {
		const char *end = strchr(p, ';');
		if (!end)
			break;
		const char *id = p + 6;
		p = end + 1;
		const char *array = memchr(id, '[', end - id);
		if (array)
			end = array;
		while (end > id && isspace((unsigned char)end[-1]))
			end--;
		if ((size_t)(end - id) <= len || memcmp(end - len, name, len) ||
		    !isspace((unsigned char)*(end - len - 1)))
			continue;
		struct field f;
		if (sscanf(p, " offset:%zu; size:%zu;", &f.offset, &f.size) == 2)
			return f;
		break;
	}
	errx(1, "invalid trace field %s", name);
}

static const unsigned char *address(const unsigned char *buf, size_t len,
				    struct field f)
{
	if (!f.size || f.offset > len || f.size > len - f.offset)
		errx(1, "field outside record");
	return buf + f.offset;
}

static uint64_t scalar(const unsigned char *buf, size_t len, struct field f)
{
	if (f.size > 8)
		errx(1, "oversized scalar");
	return get_le(address(buf, len, f), f.size);
}

static void init_layout(json_object *formats, const char *key, struct layout *l)
{
	json_object *entry;
	if (!json_object_object_get_ex(formats, key, &entry))
		return;
	const char *fmt = json_object_get_string(entry);
	const char *id = fmt ? strstr(fmt, "ID:") : NULL;
	if (!id || sscanf(id, "ID: %d", &l->id) != 1 || l->id < 0 || l->id > UINT16_MAX)
		errx(1, "invalid event ID");
	l->ctrl = find_field(fmt, "ctrl_id");
	l->qid = find_field(fmt, "qid");
	l->cid = find_field(fmt, "cid");
	if (l == &setup) {
		l->nsid = find_field(fmt, "nsid");
		l->opcode = find_field(fmt, "opcode");
		l->dwords = find_field(fmt, "cdw10");
		if (l->dwords.size != 24)
			errx(1, "expected CDW10..15");
	} else {
		l->status = find_field(fmt, "status");
		l->retries = find_field(fmt, "retries");
	}
}

static void init_metadata(json_object *meta)
{
	if (integer(meta, "version") != 1 || strcmp(string(meta, "endian"), "little"))
		errx(1, "unsupported capture ABI");
	page_size = integer(meta, "page");
	if (!page_size || page_size > MAX_FRAME)
		errx(1, "invalid page size");
	namespace_id = integer(meta, "nsid");
	const char *header = string(meta, "header");
	timestamp = find_field(header, "timestamp");
	commit = find_field(header, "commit");
	data = find_field(header, "data");
	json_object *formats = member(meta, "formats", json_type_object);
	init_layout(formats, "setup", &setup);
	init_layout(formats, "complete", &complete);
	if (setup.id == complete.id)
		errx(1, "missing or duplicate event ID");
	json_object *list = member(meta, "cpus", json_type_object);
	nr_cpus = json_object_object_length(list);
	if (!nr_cpus)
		errx(1, "missing CPUs");
	cpus = xalloc(nr_cpus, sizeof(*cpus));
	size_t i = 0;
	json_object_object_foreach(list, key, info)
	{
		(void)info;
		cpus[i++].id = number(key, 0);
	}
}

static void start_page(struct cpu *c)
{
	uint64_t used = scalar(c->page, page_size, commit) & 0x7ffffff;

	c->ts = scalar(c->page, page_size, timestamp);
	c->pos = data.offset;
	if (c->pos > page_size || used > page_size - c->pos)
		errx(1, "invalid page length");
	c->end = c->pos + used;
	c->bytes += page_size;
}

static uint32_t word(struct cpu *c)
{
	if (c->end - c->pos < 4)
		errx(1, "truncated trace word");
	c->pos += 4;
	return get_le(c->page + c->pos - 4, 4);
}

static void decode_record(struct event *e, const unsigned char *raw, size_t len)
{
	if (len < 2)
		errx(1, "short trace event");
	int id = get_le(raw, 2);
	struct layout *l = id == setup.id ? &setup : &complete;
	if (id != l->id)
		errx(1, "unexpected event ID %d", id);
	e->ctrl = scalar(raw, len, l->ctrl);
	e->qid = scalar(raw, len, l->qid);
	e->cid = scalar(raw, len, l->cid);
	e->setup = l == &setup;
	if (!e->setup) {
		e->status = scalar(raw, len, l->status);
		e->retries = scalar(raw, len, l->retries);
		return;
	}
	struct command *cmd = &e->cmd;
	const unsigned char *cdw = address(raw, len, l->dwords);
	uint32_t cdw12 = get_le(cdw + 8, 4);

	cmd->nsid = scalar(raw, len, l->nsid);
	cmd->opcode = scalar(raw, len, l->opcode);
	cmd->plid = -1;
	if (cmd->opcode == 1 || cmd->opcode == 2) {
		cmd->slba = get_le(cdw, 8);
		cmd->blocks = (cdw12 & 0xffff) + 1;
		if (cmd->opcode == 1 && ((cdw12 >> 20) & 15) == 2)
			cmd->plid = get_le(cdw + 14, 2);
	}
}

/* Linux ring_buffer_event: padding, time extension, absolute time, or data. */
static bool next_event(struct cpu *c, struct event *e)
{
	while (c->pos < c->end) {
		uint32_t h = word(c), type = h & 31, delta = h >> 5;
		size_t len = type * 4;

		if (type == 29 && !delta) {
			c->pos = c->end;
			break;
		}
		if (type >= 30) {
			uint64_t ext = ((uint64_t)word(c) << 27) | delta;
			if (type == 30)
				c->ts += ext;
			else
				c->ts = (c->ts & (~UINT64_C(0) << 59)) | ext;
			continue;
		}
		c->ts += delta;
		if (type == 0 || type == 29) {
			len = word(c);
			if (len < 4)
				errx(1, "invalid extended length");
			len -= 4;
		}
		if (len > c->end - c->pos)
			errx(1, "record exceeds committed bytes");
		const unsigned char *raw = c->page + c->pos;
		c->pos += len;
		if (type == 29)
			continue;
		*e = (struct event){.ts = c->ts, .order = serial++, .cpu = c - cpus};
		decode_record(e, raw, len);
		return true;
	}
	return false;
}

static bool before(const struct event *a, const struct event *b)
{
	return a->ts < b->ts || (a->ts == b->ts && a->order < b->order);
}

static void enqueue(struct event e)
{
	if (nr_events == capacity) {
		capacity = capacity ? capacity * 2 : 64;
		heap = reallocarray(heap, capacity, sizeof(*heap));
		if (!heap)
			err(1, "event heap");
	}
	size_t i = nr_events++;
	while (i && before(&e, &heap[(i - 1) / 2])) {
		heap[i] = heap[(i - 1) / 2];
		i = (i - 1) / 2;
	}
	heap[i] = e;
}

static struct event dequeue(void)
{
	struct event result = heap[0], tail = heap[--nr_events];
	size_t i = 0;

	while (2 * i + 1 < nr_events) {
		size_t child = 2 * i + 1;
		if (child + 1 < nr_events && before(&heap[child + 1], &heap[child]))
			child++;
		if (!before(&heap[child], &tail))
			break;
		heap[i] = heap[child];
		i = child;
	}
	heap[i] = tail;
	return result;
}

static int compare_request(const void *left, const void *right)
{
	const struct request *a = left, *b = right;
	if (a->ctrl != b->ctrl)
		return a->ctrl < b->ctrl ? -1 : 1;
	if (a->qid != b->qid)
		return a->qid < b->qid ? -1 : 1;
	return (a->cid > b->cid) - (a->cid < b->cid);
}

static void column(bool present, uint64_t value)
{
	fputc(sep, out);
	if (present)
		fprintf(out, "%" PRIu64, value);
}

static void report(struct event e)
{
	struct request key = {.ctrl = e.ctrl, .qid = e.qid, .cid = e.cid};
	struct request **slot;
	uint64_t latency = 0;
	bool known = e.setup;

	if (!have_first) {
		first_ts = e.ts;
		have_first = true;
	}
	if (e.ts < last_ts)
		errx(1, "event arrived behind the ordering boundary");
	last_ts = e.ts;
	if (qid_filter >= 0 && e.qid != (unsigned int)qid_filter)
		return;
	slot = tfind(&key, &requests, compare_request);
	if (e.setup) {
		if (slot) {
			(*slot)->collision = true;
			collisions++;
		} else {
			struct request *r = xalloc(1, sizeof(*r));
			*r = key;
			r->ts = e.ts;
			r->cmd = e.cmd;
			if (!tsearch(r, &requests, compare_request))
				err(1, "request index");
			outstanding++;
		}
	} else {
		if (slot) {
			struct request *r = *slot;
			known = !r->collision;
			e.cmd = r->cmd;
			latency = e.ts - r->ts;
			tdelete(r, &requests, compare_request);
			free(r);
			outstanding--;
		}
		if (!known)
			unmatched++;
	}
	if (known && e.cmd.nsid != namespace_id)
		return;
	if (e.setup)
		setups++;
	else
		completions++;
	if (summary)
		return;
	fprintf(out, "%" PRIu64, e.ts - first_ts);
	column(true, cpus[e.cpu].id);
	column(true, e.ctrl);
	column(true, e.qid);
	column(true, e.cid);
	fprintf(out, "%c%s", sep, e.setup ? "setup" : "complete");
	column(known, e.cmd.nsid);
	column(known, e.cmd.opcode);
	column(known && e.cmd.blocks, e.cmd.slba);
	column(known && e.cmd.blocks, e.cmd.blocks);
	column(known && e.cmd.plid >= 0, e.cmd.plid);
	column(known && !e.setup, latency);
	column(!e.setup, e.status);
	column(!e.setup, e.retries);
	fputc('\n', out);
}

static uint64_t cpu_bytes(json_object *meta, unsigned int cpu)
{
	char key[32];
	json_object *list = member(meta, "cpus", json_type_object);
	snprintf(key, sizeof(key), "%u", cpu);
	return integer(member(list, key, json_type_object), "bytes");
}

static void refill(struct cpu *c)
{
	struct event e;
	while (!next_event(c, &e)) {
		size_t n = fread(c->page, 1, page_size, c->fp);
		if (!n && feof(c->fp))
			return;
		if (n != page_size)
			errx(1, "short CPU page");
		start_page(c);
	}
	enqueue(e);
}

static void parse_files(const char *input)
{
	static const char *suffixes[] = {".nvmetrace.", ".nvmcmdtrace.", ".nvtrace."};
	char path[PATH_MAX];
	const char *suffix = NULL;
	for (size_t i = 0; i < ARRAY_SIZE(suffixes); i++) {
		pathf(path, "%s%smeta", input, suffixes[i]);
		if (!access(path, F_OK)) {
			suffix = suffixes[i];
			break;
		}
	}
	if (!suffix)
		errx(1, "no capture metadata for %s", input);
	json_object *meta = json_object_from_file(path);
	init_metadata(meta);
	loss = integer(meta, "loss");
	for (size_t i = 0; i < nr_cpus; i++) {
		struct cpu *c = &cpus[i];
		struct stat st;
		pathf(path, "%s%s%u", input, suffix, c->id);
		c->fp = fopen(path, "rb");
		if (!c->fp || fstat(fileno(c->fp), &st))
			err(1, "%s", path);
		if ((uint64_t)st.st_size != cpu_bytes(meta, c->id))
			errx(1, "capture size mismatch: %s", path);
		if (!st.st_size)
			continue;
		c->page = xalloc(page_size, 1);
		refill(c);
	}
	while (nr_events) {
		struct event e = dequeue();
		report(e);
		refill(&cpus[e.cpu]);
	}
	for (size_t i = 0; i < nr_cpus; i++) {
		fclose(cpus[i].fp);
		free(cpus[i].page);
	}
	json_object_put(meta);
}

static struct cpu *lookup_cpu(unsigned int id)
{
	for (size_t i = 0; i < nr_cpus; i++)
		if (cpus[i].id == id)
			return &cpus[i];
	errx(1, "unknown CPU %u", id);
}

static void parse_pipe(void)
{
	char magic[sizeof(MAGIC) - 1];
	unsigned char *buf = NULL;
	size_t allocated = 0;
	signal(SIGINT, SIG_IGN);
	read_exact(stdin, magic, sizeof(magic));
	if (memcmp(magic, MAGIC, sizeof(magic)))
		errx(1, "unknown capture stream");
	for (;;) {
		unsigned char h[9];
		read_exact(stdin, h, sizeof(h));
		size_t len = get_le(h + 5, 4);
		if (len > MAX_FRAME)
			errx(1, "oversized frame");
		if (allocated < len + 1) {
			allocated = len + 1;
			free(buf);
			buf = xalloc(allocated, 1);
		}
		read_exact(stdin, buf, len);
		buf[len] = 0;
		if (!cpus) {
			if (h[0] != 'H')
				errx(1, "missing stream header");
			json_object *meta = json_tokener_parse((char *)buf);
			init_metadata(meta);
			json_object_put(meta);
		} else if (h[0] == 'P') {
			struct event e;
			struct cpu *c = lookup_cpu(get_le(h + 1, 4));
			if (len != page_size)
				errx(1, "invalid page size");
			c->page = buf;
			start_page(c);
			while (next_event(c, &e)) {
				c->progress = e.ts;
				enqueue(e);
			}
		} else if (h[0] == 'W') {
			uint64_t mark = UINT64_MAX;
			if (len < 8 || (len - 8) % 4)
				errx(1, "invalid watermark");
			for (size_t i = 8; i < len; i += 4) {
				struct cpu *c = lookup_cpu(get_le(buf + i, 4));
				uint64_t t = get_le(buf, 8);
				if (t > c->progress)
					c->progress = t;
			}
			for (size_t i = 0; i < nr_cpus; i++)
				if (cpus[i].progress < mark)
					mark = cpus[i].progress;
			while (nr_events && heap[0].ts < mark)
				report(dequeue());
			if (fflush(out))
				err(1, "output");
		} else if (h[0] == 'E') {
			json_object *end = json_tokener_parse((char *)buf);
			json_object *list = member(end, "cpus", json_type_object);
			if ((size_t)json_object_object_length(list) != nr_cpus)
				errx(1, "CPU count mismatch");
			for (size_t i = 0; i < nr_cpus; i++)
				if (cpus[i].bytes != cpu_bytes(end, cpus[i].id))
					errx(1, "incomplete CPU stream");
			loss = integer(end, "loss");
			json_object_put(end);
			while (nr_events)
				report(dequeue());
			break;
		} else {
			errx(1, "unexpected frame");
		}
	}
	free(buf);
}

static void usage(FILE *fp)
{
	fputs("Usage: nvmeparse -i PREFIX|- [-o FILE] [-s|--verify] [--strict]\n"
	      "       [--qid QID] [--format text|csv]\n",
	      fp);
}

int main(int argc, char **argv)
{
	static const struct option opts[] = {{"summary", 0, NULL, 's'},
					     {"verify", 0, NULL, 's'},
					     {"strict", 0, NULL, 'S'},
					     {"qid", 1, NULL, 'q'},
					     {"format", 1, NULL, 'f'},
					     {"help", 0, NULL, 'h'},
					     {0}};
	char *input = NULL, *output = NULL;
	int opt;
	while ((opt = getopt_long(argc, argv, "i:o:sh", opts, NULL)) != -1) {
		switch (opt) {
		case 'i':
			input = optarg;
			break;
		case 'o':
			output = optarg;
			break;
		case 's':
			summary = true;
			break;
		case 'S':
			strict = true;
			break;
		case 'q':
			qid_filter = number(optarg, 0);
			break;
		case 'f':
			if (!strcmp(optarg, "csv"))
				sep = ',';
			else if (!strcmp(optarg, "text"))
				sep = '\t';
			else
				errx(1, "unknown output format");
			break;
		case 'h':
			usage(stdout);
			return 0;
		default:
			usage(stderr);
			return 1;
		}
	}
	if (!input || optind != argc) {
		usage(stderr);
		return 1;
	}
	out = output && strcmp(output, "-") ? fopen(output, "wx") : stdout;
	if (!out)
		err(1, "%s", output);
	if (!summary) {
		char header[] = "time_ns cpu ctrl qid cid action nsid opcode slba nlb "
				"plid setup_complete_ns status retries";
		for (char *p = header; *p; p++)
			if (*p == ' ')
				*p = sep;
		fprintf(out, "%s\n", header);
	}
	if (!strcmp(input, "-"))
		parse_pipe();
	else
		parse_files(input);
	fprintf(summary ? out : stderr,
		"setup=%" PRIu64 " complete=%" PRIu64 " collision=%" PRIu64
		" unmatched_complete=%" PRIu64 " loss=%" PRIu64 " outstanding=%" PRIu64
		"\n",
		setups, completions, collisions, unmatched, loss, outstanding);
	if (ferror(out) || fclose(out))
		err(1, "output");
	if (requests)
		tdestroy(requests, free);
	free(heap);
	free(cpus);
	return strict && (!setups || loss || outstanding || collisions || unmatched)
		       ? 2
		       : 0;
}
