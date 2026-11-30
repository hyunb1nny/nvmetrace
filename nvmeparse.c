#include <ctype.h>
#include <inttypes.h>
#include <search.h>
#include <sys/stat.h>
#include "output.h"
#include "stats.h"

#define DUMP_MAGIC "NVMDMP1\n"

struct field {
	size_t offset, size;
};

struct layout {
	int id;
	struct field pid, ctrl, qid, cid, nsid, opcode, dwords, status, retries;
};

struct command {
	unsigned int nsid, opcode, blocks;
	uint64_t slba;
	int plid;
	bool deallocate;
};

struct event {
	unsigned char dwords[24];
	unsigned char *raw;
	size_t raw_len;
	uint64_t ts, order;
	int pid;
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
	int pid;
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
static struct target {
	unsigned int ctrl, nsid, lba_bytes;
	int maj, min;
} *targets;
static size_t nr_targets;
static uint64_t window_start, window_end = UINT64_MAX, selected[2], tracked,
			      max_latency;
static long double total_latency;
static int actions, lba_bytes, verbose;
static bool op_filter[256], filter_ops, geometry_known;
static uint64_t wall_offset;
static bool track, tasks, group_names, need_pdu;
static json_object *task_names;

static const char *task_name(int pid)
{
	if (!task_names || pid < 0)
		return NULL;
	char key[32];
	snprintf(key, sizeof(key), "%d", pid);
	json_object *value = json_object_object_get(task_names, key);
	return value && json_object_is_type(value, json_type_string)
		       ? json_object_get_string(value)
		       : NULL;
}
static unsigned int expected_version;
static char task_sort = 'P';
static unsigned int batch;

static uint64_t seconds_ns(const char *s, const char **end)
{
	uint64_t ns = 0;
	bool digits = false;
	while (isdigit((unsigned char)*s)) {
		if (ns > (UINT64_MAX / 1000000000 - (*s - '0')) / 10)
			errx(1, "stopwatch time overflow");
		ns = ns * 10 + (*s++ - '0');
		digits = true;
	}
	ns *= 1000000000;
	if (*s == '.') {
		s++;
		uint64_t scale = 100000000;
		while (isdigit((unsigned char)*s)) {
			uint64_t add = (*s++ - '0') * scale;
			if (ns > UINT64_MAX - add)
				errx(1, "stopwatch time overflow");
			ns += add;
			scale /= 10;
			digits = true;
		}
	}
	if (!digits)
		errx(1, "invalid stopwatch time");
	*end = s;
	return ns;
}

static void set_window(const char *arg)
{
	uint64_t value = seconds_ns(arg, &arg);
	window_start = 0;
	if (*arg == ':') {
		window_start = value;
		value = seconds_ns(arg + 1, &arg);
	}
	if (*arg || value <= window_start)
		errx(1, "expected END or START:END seconds");
	window_end = value;
}

static struct target *target_for(unsigned int ctrl, unsigned int nsid)
{
	for (size_t i = 0; i < nr_targets; i++)
		if (targets[i].ctrl == ctrl && targets[i].nsid == nsid)
			return &targets[i];
	return NULL;
}
static int qid_filter = -1;
static bool summary, strict, have_first;
static char sep = '\t';
static FILE *out, *dump;
static uint64_t dumped;
static bool no_text, quiet;
static struct output_format *global_format, *action_format[2];

static void dump_frame(char type, unsigned int cpu, const void *a, size_t na,
		       const void *b, size_t nb)
{
	unsigned char h[9] = {type};
	if (na + nb > MAX_FRAME)
		errx(1, "dump record too large");
	put_le(h + 1, cpu, 4);
	put_le(h + 5, na + nb, 4);
	if (fwrite(h, 1, 9, dump) != 9 || fwrite(a, 1, na, dump) != na ||
	    (nb && fwrite(b, 1, nb, dump) != nb))
		err(1, "write binary dump");
}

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
	if (strstr(fmt, " common_pid;"))
		l->pid = find_field(fmt, "common_pid");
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
	uint64_t version = integer(meta, "version");
	if (expected_version && version != expected_version)
		errx(1, "unexpected NVMe metadata version");
	if ((version != 1 && version != 2) || strcmp(string(meta, "endian"), "little"))
		errx(1, "unsupported capture ABI");
	if (dump) {
		const char *header =
			json_object_to_json_string_ext(meta, JSON_C_TO_STRING_PLAIN);
		if (fwrite(DUMP_MAGIC, 1, 8, dump) != 8)
			err(1, "write dump header");
		dump_frame('H', 0, header, strlen(header), NULL, 0);
	}
	page_size = integer(meta, "page");
	if (!page_size || page_size > MAX_FRAME)
		errx(1, "invalid page size");
	namespace_id = integer(meta, "nsid");
	task_names = json_object_get(json_object_object_get(meta, "task_names"));
	if (version == 2 || json_object_object_get(meta, "targets")) {
		json_object *list = member(meta, "targets", json_type_array);
		nr_targets = json_object_array_length(list);
		if (!nr_targets)
			errx(1, "empty target list");
		targets = xalloc(nr_targets, sizeof(*targets));
		for (size_t i = 0; i < nr_targets; i++) {
			json_object *t = json_object_array_get_idx(list, i);
			targets[i].ctrl = integer(t, "ctrl");
			targets[i].nsid = integer(t, "nsid");
			targets[i].maj = -1;
			if (json_object_object_get(t, "major") &&
			    json_object_object_get(t, "minor")) {
				targets[i].maj = integer(t, "major");
				targets[i].min = integer(t, "minor");
			}
			if (json_object_object_get(t, "lba_bytes")) {
				uint64_t v = integer(t, "lba_bytes");
				if (v < 512 || v > INT_MAX || (v & (v - 1)))
					errx(1, "invalid recorded LBA size");
				targets[i].lba_bytes = v;
			}
		}
	}
	geometry_known = nr_targets != 0;
	for (size_t i = 0; i < nr_targets; i++)
		if (!targets[i].lba_bytes)
			geometry_known = false;
	if (json_object_object_get(meta, "wall_offset_ns"))
		wall_offset = integer(meta, "wall_offset_ns");
	if (!lba_bytes && strchr("QRWC", task_sort)) {
		if (!nr_targets)
			errx(1, "byte sorting requires --lba-size");
		for (size_t i = 0; i < nr_targets; i++)
			if (!targets[i].lba_bytes)
				errx(1, "unknown LBA size; supply --lba-size");
	}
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
	if (dump) {
		e->raw = xalloc(len, 1);
		memcpy(e->raw, raw, len);
		e->raw_len = len;
	}
	int id = get_le(raw, 2);
	struct layout *l = id == setup.id ? &setup : &complete;
	if (id != l->id)
		errx(1, "unexpected event ID %d", id);
	e->pid = l->pid.size ? (int)scalar(raw, len, l->pid) : -1;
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
	if (need_pdu)
		memcpy(e->dwords, cdw, sizeof(e->dwords));

	cmd->nsid = scalar(raw, len, l->nsid);
	cmd->opcode = scalar(raw, len, l->opcode);
	cmd->plid = -1;
	/* Admin opcodes use a separate command set. */
	if (!e->qid)
		return;
	cmd->deallocate = cmd->opcode == 9 && (get_le(cdw + 4, 4) & 4);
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

static void report(struct event e)
{
	struct request key = {.ctrl = e.ctrl, .qid = e.qid, .cid = e.cid};
	struct request **slot;
	uint64_t latency = 0;
	bool known = e.setup;
	int submitter = e.setup ? e.pid : -1;

	if (!have_first) {
		first_ts = e.ts;
		have_first = true;
	}
	if (e.ts < last_ts)
		errx(1, "event arrived behind the ordering boundary");
	last_ts = e.ts;
	if (dump) {
		unsigned char ts[8];
		put_le(ts, e.ts, 8);
		dump_frame('R', cpus[e.cpu].id, ts, 8, e.raw, e.raw_len);
		free(e.raw);
		dumped++;
	}
	if (qid_filter >= 0 && e.qid != (unsigned int)qid_filter)
		return;
	slot = tfind(&key, &requests, compare_request);
	if (e.setup) {
		if (slot) {
			(*slot)->collision = true;
			collisions++;
			if (verbose)
				warnx("CID collision ctrl=%u qid=%u cid=%u", e.ctrl,
				      e.qid, e.cid);
		} else {
			struct request *r = xalloc(1, sizeof(*r));
			*r = key;
			r->ts = e.ts;
			r->pid = e.pid;
			r->cmd = e.cmd;
			if (!tsearch(r, &requests, compare_request))
				err(1, "request index");
			outstanding++;
		}
	} else {
		if (slot) {
			struct request *r = *slot;
			known = !r->collision;
			if (known)
				submitter = r->pid;
			e.cmd = r->cmd;
			latency = e.ts - r->ts;
			tdelete(r, &requests, compare_request);
			free(r);
			outstanding--;
		}
		if (!known) {
			unmatched++;
			if (verbose)
				warnx("unmatched completion ctrl=%u qid=%u cid=%u",
				      e.ctrl, e.qid, e.cid);
		}
	}
	struct target *target = known && e.qid ? target_for(e.ctrl, e.cmd.nsid) : NULL;
	if (known && e.qid && (nr_targets ? !target : e.cmd.nsid != namespace_id))
		return;
	if (e.setup)
		setups++;
	else
		completions++;
	uint64_t elapsed = e.ts - first_ts;
	if (elapsed < window_start || elapsed >= window_end ||
	    !(actions & (e.setup ? ACT_SETUP : ACT_COMPLETE)))
		return;
	if (filter_ops && (!e.qid || !known || e.cmd.opcode >= 256 || !op_filter[e.cmd.opcode] ||
			   (e.cmd.opcode == 9 && !e.cmd.deallocate)))
		return;
	selected[e.setup]++;
	unsigned int block_size =
		lba_bytes ? (unsigned)lba_bytes : (target ? target->lba_bytes : 0);
	uint64_t bytes = known ? (uint64_t)e.cmd.blocks * block_size : 0;
	if (tasks && !quiet)
		account_task(submitter, group_names ? task_name(submitter) : NULL,
			     e.setup, known && e.qid ? (int)e.cmd.opcode : -1, bytes);
	if (track && known && !e.setup) {
		tracked++;
		total_latency += latency;
		if (latency > max_latency)
			max_latency = latency;
	}
	if (summary || no_text)
		return;
	bool rw = known && e.cmd.blocks;
	struct output_row row = {.setup = e.setup,
				 .value = {e.ts - first_ts, cpus[e.cpu].id, e.ctrl,
					   e.qid, e.cid, 0, e.cmd.nsid, e.cmd.opcode,
					   e.cmd.slba, e.cmd.blocks, e.cmd.plid,
					   latency, e.status, e.retries},
				 .present = {true, true, true, true, true, true, known,
					     known, rw, rw, known && e.cmd.plid >= 0,
					     known && !e.setup, !e.setup, !e.setup}};
	if (global_format || action_format[e.setup])
		row.comm = task_name(e.pid);
	if (e.setup && need_pdu) {
		row.pdu = e.dwords;
		row.pdu_len = sizeof(e.dwords);
	}
	if (target && target->maj >= 0) {
		row.present[DEV_MAJOR] = true;
		row.present[DEV_MINOR] = true;
		row.value[DEV_MAJOR] = target->maj;
		row.value[DEV_MINOR] = target->min;
	}
	if (wall_offset && e.ts <= UINT64_MAX - wall_offset)
		row.wall_ns = wall_offset + e.ts;
	row.value[EVENT_PID] = e.pid;
	row.present[EVENT_PID] = e.pid >= 0;
	row.value[SETUP_PID] = submitter;
	row.present[SETUP_PID] = submitter >= 0;
	row.value[BYTE_COUNT] = bytes;
	row.present[BYTE_COUNT] = rw && block_size;
	row.value[SECTORS] = bytes / 512;
	row.present[SECTORS] = rw && block_size;
	if (rw && block_size && e.cmd.slba <= UINT64_MAX / (block_size / 512)) {
		row.value[SECTOR] = e.cmd.slba * (block_size / 512);
		row.present[SECTOR] = true;
	}
	struct output_format *fmt = action_format[e.setup];
	if (!fmt)
		fmt = global_format;
	if (fmt)
		print_format(out, fmt, &row);
	else
		print_table(out, sep, &row);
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

struct source {
	char prefix[PATH_MAX];
	json_object *meta;
};

static bool load_source(struct source *src, const char *input)
{
	static const char *suffixes[] = {".nvmetrace.", ".nvmcmdtrace.", ".nvtrace."};
	for (size_t i = 0; i < ARRAY_SIZE(suffixes); i++) {
		char path[PATH_MAX];
		pathf(src->prefix, "%s%s", input, suffixes[i]);
		pathf(path, "%smeta", src->prefix);
		if (access(path, F_OK))
			continue;
		src->meta = json_object_from_file(path);
		if (!src->meta)
			errx(1, "invalid manifest: %s", path);
		return true;
	}
	return false;
}

static void append_target(json_object *list, json_object *t, size_t previous)
{
	uint64_t ctrl = integer(t, "ctrl");
	integer(t, "nsid");
	for (size_t i = 0; i < previous; i++)
		if (integer(json_object_array_get_idx(list, i), "ctrl") == ctrl)
			errx(1, "overlapping controller capture; use one recording per "
				"controller");
	json_object_array_add(list, json_object_get(t));
}

static json_object *merge_metadata(struct source *src, size_t count)
{
	json_object *base = src[0].meta, *meta = NULL;
	if (json_object_deep_copy(base, &meta, NULL))
		errx(1, "copy metadata");
	json_object *all_targets = json_object_new_array(),
		    *all_cpus = json_object_new_object();
	json_object *names = json_object_new_object();
	for (size_t i = 0; i < count; i++) {
		json_object *m = src[i].meta;
		json_object *table = json_object_object_get(m, "task_names");
		if (table && json_object_is_type(table, json_type_object)) {
			json_object_object_foreach(table, pid, comm)
			{
				json_object *prior;
				if (!json_object_object_get_ex(names, pid, &prior))
					json_object_object_add(names, pid,
							       json_object_get(comm));
				else if (!json_object_equal(prior, comm))
					json_object_object_add(names, pid, NULL);
			}
		}
		uint64_t version = integer(m, "version");
		if (strcmp(string(base, "boot_id"), string(m, "boot_id")) ||
		    strcmp(string(m, "clock"), "mono") ||
		    strcmp(string(m, "endian"), "little") ||
		    integer(base, "page") != integer(m, "page") ||
		    strcmp(string(base, "header"), string(m, "header")) ||
		    !json_object_equal(member(base, "formats", json_type_object),
				       member(m, "formats", json_type_object)))
			errx(1, "incompatible capture clocks or layouts");
		size_t previous = json_object_array_length(all_targets);
		if (version == 1 && !json_object_object_get(m, "targets")) {
			const char *ctrl = string(m, "controller");
			if (strncmp(ctrl, "nvme", 4))
				errx(1, "invalid controller");
			json_object *t = json_object_new_object();
			json_object_object_add(
				t, "ctrl", json_object_new_int(number(ctrl + 4, 0)));
			json_object_object_add(
				t, "nsid", json_object_new_int64(integer(m, "nsid")));
			append_target(all_targets, t, previous);
			json_object_put(t);
		} else if (version == 1 || version == 2) {
			json_object *list = member(m, "targets", json_type_array);
			if (!json_object_array_length(list))
				errx(1, "empty target list");
			for (size_t j = 0; j < json_object_array_length(list); j++)
				append_target(all_targets,
					      json_object_array_get_idx(list, j),
					      previous);
		} else
			errx(1, "unsupported capture version");
		json_object *list = member(m, "cpus", json_type_object);
		json_object_object_foreach(list, key, info)
		{
			json_object *total = json_object_object_get(all_cpus, key);
			uint64_t bytes = integer(info, "bytes");
			if (!total) {
				total = json_object_new_object();
				json_object_object_add(all_cpus, key, total);
			} else
				bytes += integer(total, "bytes");
			json_object_object_add(total, "bytes",
					       json_object_new_int64(bytes));
		}
	}
	json_object_object_add(meta, "version", json_object_new_int(2));
	json_object_object_add(meta, "targets", all_targets);
	json_object_object_add(meta, "task_names", names);
	json_object_object_add(meta, "cpus", all_cpus);
	return meta;
}

static bool parse_files(char **inputs, size_t count)
{
	struct source *src = xalloc(count, sizeof(*src));
	size_t lanes = 0;
	for (size_t i = 0; i < count; i++) {
		if (!load_source(&src[i], inputs[i])) {
			if (count != 1)
				errx(1, "multi-input mode requires raw prefixes: %s",
				     inputs[i]);
			free(src);
			return false;
		}
		lanes += json_object_object_length(
			member(src[i].meta, "cpus", json_type_object));
		loss += integer(src[i].meta, "loss");
	}
	json_object *meta =
		count == 1 ? json_object_get(src[0].meta) : merge_metadata(src, count);
	init_metadata(meta);
	json_object_put(meta);
	/* One merge cursor per (source, CPU), even when physical CPU IDs repeat. */
	free(cpus);
	cpus = xalloc(lanes, sizeof(*cpus));
	nr_cpus = lanes;
	size_t lane = 0;
	for (size_t i = 0; i < count; i++) {
		json_object *list = member(src[i].meta, "cpus", json_type_object);
		json_object_object_foreach(list, key, info)
		{
			char path[PATH_MAX];
			struct stat st;
			struct cpu *c = &cpus[lane++];
			c->id = number(key, 0);
			pathf(path, "%s%u", src[i].prefix, c->id);
			c->fp = fopen(path, "rb");
			if (!c->fp || fstat(fileno(c->fp), &st))
				err(1, "%s", path);
			if ((uint64_t)st.st_size != integer(info, "bytes"))
				errx(1, "capture size mismatch: %s", path);
			if (!st.st_size)
				continue;
			c->page = xalloc(page_size, 1);
			refill(c);
		}
		json_object_put(src[i].meta);
	}
	free(src);
	while (nr_events) {
		struct event e = dequeue();
		report(e);
		refill(&cpus[e.cpu]);
	}
	for (size_t i = 0; i < nr_cpus; i++) {
		fclose(cpus[i].fp);
		free(cpus[i].page);
	}
	return true;
}

static struct cpu *lookup_cpu(unsigned int id)
{
	for (size_t i = 0; i < nr_cpus; i++)
		if (cpus[i].id == id)
			return &cpus[i];
	errx(1, "unknown CPU %u", id);
}

static void parse_stream(FILE *input)
{
	char magic[sizeof(MAGIC) - 1];
	unsigned char *buf = NULL;
	size_t allocated = 0;
	if (input == stdin)
		signal(SIGINT, SIG_IGN);
	read_exact(input, magic, sizeof(magic));
	bool merged = !memcmp(magic, DUMP_MAGIC, sizeof(magic));
	uint64_t records = 0;
	if (!merged && memcmp(magic, MAGIC, sizeof(magic)))
		errx(1, "unknown capture stream");
	for (;;) {
		unsigned char h[9];
		read_exact(input, h, sizeof(h));
		size_t len = get_le(h + 5, 4);
		if (len > MAX_FRAME)
			errx(1, "oversized frame");
		if (allocated < len + 1) {
			allocated = len + 1;
			free(buf);
			buf = xalloc(allocated, 1);
		}
		read_exact(input, buf, len);
		buf[len] = 0;
		if (!cpus) {
			if (h[0] != 'H')
				errx(1, "missing stream header");
			json_object *meta = json_tokener_parse((char *)buf);
			init_metadata(meta);
			json_object_put(meta);
		} else if (merged && h[0] == 'R') {
			if (len < 10 || len - 8 > page_size)
				errx(1, "invalid merged record");
			struct event e = {.ts = get_le(buf, 8),
					  .cpu = lookup_cpu(get_le(h + 1, 4)) - cpus};
			decode_record(&e, buf + 8, len - 8);
			report(e);
			records++;
		} else if (merged && h[0] == 'E') {
			if (len != 16 || get_le(buf, 8) != records)
				errx(1, "invalid merged trailer");
			loss = get_le(buf + 8, 8);
			break;
		} else if (merged) {
			errx(1, "invalid merged frame");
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
			unsigned int ready = 0;
			while (nr_events && heap[0].ts < mark) {
				report(dequeue());
				if (batch && ++ready == batch) {
					if (fflush(out))
						err(1, "flush batch");
					ready = 0;
				}
			}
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
	fputs("Usage: nvmeparse [options] -i PREFIX|DUMP|-\n"
	      "  -i, --input NAME            Capture prefix, merged dump, or stdin "
	      "(-)\n"
	      "  -D, --input-directory DIR   Resolve relative input under DIR\n"
	      "  -d, --dump-binary FILE      Save all merged raw NVMe events (or - for "
	      "stdout)\n"
	      "  -o, --output FILE           Text destination (default: stdout)\n"
	      "  -O, --no-text-output        Suppress text rows; use with -d\n"
	      "  -q, --quiet                 Suppress final statistics\n"
	      "  -f, --format FMT            Format all actions; --format text|csv "
	      "selects a table\n"
	      "  -F, --format-spec A,FMT     Override setup (S) or complete (C); "
	      "repeatable\n"
	      "      --qid N                 Select queue N for analysis\n"
	      "  -s, --per-program-stats     Summary by setup-context task ID (-1 "
	      "unknown)\n"
	      "      --hash-by-name          Group known cached task names (-h with "
	      "input)\n"
	      "  -S, --sort-program-stats K  Sort by N (name), q/r/w/c counts or "
	      "Q/R/W/C bytes\n"
	      "      --lba-size BYTES        Override logical block size for selected "
	      "devices\n"
	      "  -a ACTION, -A HEX           setup/complete (mask 1/2/3); "
	      "read/write/flush/discard\n"
	      "  -w, --stopwatch [START:]END Relative seconds; end excluded\n"
	      "  -t, --track-ios             Summarize matched setup-to-complete "
	      "latency\n"
	      "  -b, --batch COUNT           Flush safe live rows in batches of COUNT\n"
	      "  -v, --verbose               Diagnose individual matching errors\n"
	      "  -V, --version               Print version\n"
	      "      --trace-version 1|2     Require this native metadata version\n"
	      "  -M, --no-msgs               Native dumps contain no block "
	      "notification messages\n"
	      "      --summary, --verify     Print verification counts only\n"
	      "      --strict                Exit 2 on loss, empty setup, or "
	      "correlation errors\n"
	      "  -h, --help                  Show this help\n\n"
	      "Format: %a action code, %c CPU, %T seconds, %t nanosecond fraction,\n"
	      "        %D block major,minor (%M major, %m minor) if recorded,\n"
	      "        %C cached task name, %P setup CDW10..15 hex bytes,\n"
	      "        %z local clock time from capture anchor (if available),\n"
	      "        %p event TID, %d R/W/F, %S sector, %n sectors, %N bytes,\n"
	      "        %u matched latency (us), %e NVMe status, %% percent.\n"
	      "        %{time_ns,cpu,ctrl,qid,cid,action,nsid,opcode,slba,nlb,plid,\n"
	      "          setup_complete_ns,status,retries} (one name per conversion).\n"
	      "        Optional width, left (-) or zero padding; escapes \\n \\t \\r "
	      "\\b \\\\.\n"
	      "Example: nvmeparse -D traces -i run -f '%T.%t %a %{qid} %{plid}\\n'\n",
	      fp);
}

int main(int argc, char **argv)
{
	static const struct option opts[] = {{"hash-by-name", 0, NULL, 262},
					     {"act-mask", 1, NULL, 'a'},
					     {"set-mask", 1, NULL, 'A'},
					     {"stopwatch", 1, NULL, 'w'},
					     {"track-ios", 0, NULL, 't'},
					     {"verbose", 0, NULL, 'v'},
					     {"version", 0, NULL, 'V'},
					     {"batch", 1, NULL, 'b'},
					     {"per-program-stats", 0, NULL, 's'},
					     {"sort-program-stats", 1, NULL, 'S'},
					     {"trace-version", 1, NULL, 261},
					     {"no-msgs", 0, NULL, 'M'},
					     {"lba-size", 1, NULL, 260},
					     {"summary", 0, NULL, 258},
					     {"verify", 0, NULL, 258},
					     {"strict", 0, NULL, 259},
					     {"qid", 1, NULL, 256},
					     {"format", 1, NULL, 257},
					     {"format-spec", 1, NULL, 'F'},
					     {"input", 1, NULL, 'i'},
					     {"output", 1, NULL, 'o'},
					     {"dump-binary", 1, NULL, 'd'},
					     {"input-directory", 1, NULL, 'D'},
					     {"no-text-output", 0, NULL, 'O'},
					     {"quiet", 0, NULL, 'q'},
					     {"help", 0, NULL, 'h'},
					     {0}};
	char **inputs = xalloc(argc, sizeof(*inputs));
	char **paths = xalloc(argc, sizeof(*paths));
	size_t input_count = 0;
	char *output = NULL, *directory = NULL, *binary = NULL;
	char path[PATH_MAX];
	int opt;
	while ((opt = getopt_long(argc, argv, "i:o:d:D:f:F:Oqsha:A:w:tb:vVMS:", opts,
				  NULL)) != -1) {
		switch (opt) {
		case 'i':
			inputs[input_count++] = optarg;
			break;
		case 'o':
			output = optarg;
			break;
		case 's':
			tasks = true; /* fall through */
		case 258:
			summary = true;
			break;
		case 'S':
			if (strlen(optarg) != 1 || !strchr("NqQrRwWcC", *optarg))
				errx(1, "invalid task sort key");
			task_sort = *optarg;
			if (task_sort == 'N')
				group_names = true;
			tasks = true;
			summary = true;
			break;
		case 261:
			expected_version = number(optarg, 1);
			if (expected_version > 2)
				errx(1, "expected native version 1 or 2");
			break;
		case 'M': /* Native streams contain only command events. */
			break;
		case 262:
			group_names = true;
			tasks = true;
			break;
		case 260:
			lba_bytes = number(optarg, 512);
			if (lba_bytes & (lba_bytes - 1))
				errx(1, "expected power-of-two LBA size");
			break;
		case 'a':
			if (!strcmp(optarg, "read") || !strcmp(optarg, "write") ||
			    !strcmp(optarg, "flush") || !strcmp(optarg, "discard")) {
				unsigned int op = !strcmp(optarg, "read")    ? 2
						  : !strcmp(optarg, "write") ? 1
						  : !strcmp(optarg, "flush") ? 0
									     : 9;
				op_filter[op] = true;
				filter_ops = true;
			} else
				actions |= action_mask(optarg, false);
			break;
		case 'A':
			actions = action_mask(optarg, true);
			break;
		case 'w':
			set_window(optarg);
			break;
		case 'b':
			batch = number(optarg, 1);
			break;
		case 'v':
			verbose++;
			break;
		case 't':
			track = true;
			break;
		case 'V':
			puts("nvmeparse " TOOL_VERSION);
			return 0;
		case 259:
			strict = true;
			break;
		case 256:
			qid_filter = number(optarg, 0);
			break;
		case 'D':
			directory = optarg;
			break;
		case 'd':
			binary = optarg;
			break;
		case 'O':
			no_text = true;
			break;
		case 'q':
			quiet = true;
			break;
		case 257:
			if (!strcmp(optarg, "text") || !strcmp(optarg, "csv")) {
				sep = *optarg == 'c' ? ',' : '\t';
				free_format(global_format);
				global_format = NULL;
				break;
			}
			/* fall through */
		case 'f':
			free_format(global_format);
			global_format = compile_format(optarg);
			break;
		case 'F': {
			if ((*optarg != 'S' && *optarg != 'C') || optarg[1] != ',')
				errx(1, "expected S,FORMAT or C,FORMAT");
			int i = *optarg == 'S';
			free_format(action_format[i]);
			action_format[i] = compile_format(optarg + 2);
			break;
		}
		case 'h':
			if (argc > 2 && !strcmp(argv[optind - 1], "-h")) {
				group_names = true;
				tasks = true;
				break;
			}
			usage(stdout);
			return 0;
		default:
			usage(stderr);
			return 1;
		}
	}
	need_pdu =
		format_needs_pdu(global_format) || format_needs_pdu(action_format[1]);
	if (!actions)
		actions = ACT_ALL;

	while (optind < argc)
		inputs[input_count++] = argv[optind++];
	if (!input_count) {
		usage(stderr);
		return 1;
	}
	for (size_t i = 0; i < input_count; i++) {
		if (directory && *inputs[i] != '/' && strcmp(inputs[i], "-")) {
			pathf(path, "%s/%s", directory, inputs[i]);
			inputs[i] = paths[i] = strdup(path);
			if (!inputs[i])
				err(1, "input path");
		}
	}
	char *input = inputs[0];
	if (input_count > 1)
		for (size_t i = 0; i < input_count; i++)
			if (!strcmp(inputs[i], "-"))
				errx(1, "stdin requires single-input mode");
	if (binary && !strcmp(binary, "-") && !no_text &&
	    (!output || !strcmp(output, "-")))
		errx(1, "binary stdout requires -O or a separate text output file");
	out = output && strcmp(output, "-") ? fopen(output, "wx") : stdout;
	if (!out)
		err(1, "%s", output);
	if (binary) {
		dump = !strcmp(binary, "-") ? stdout : fopen(binary, "wbx");
		if (!dump)
			err(1, "%s", binary);
	}
	if (!no_text && !summary && !global_format && !action_format[0] &&
	    !action_format[1])
		print_table(out, sep, NULL);
	if (!strcmp(input, "-"))
		parse_stream(stdin);
	else if (!parse_files(inputs, input_count)) {
		FILE *fp = fopen(input, "rb");
		if (!fp)
			err(1, "cannot open capture prefix or dump %s", input);
		parse_stream(fp);
		fclose(fp);
	}
	if (dump) {
		unsigned char trailer[16];
		put_le(trailer, dumped, 8);
		put_le(trailer + 8, loss, 8);
		dump_frame('E', 0, trailer, sizeof(trailer), NULL, 0);
		if (fflush(dump) || (dump != stdout && fclose(dump)))
			err(1, "binary output");
	}
	if (!quiet)
		fprintf(summary && !no_text ? out : stderr,
			"setup=%" PRIu64 " complete=%" PRIu64 " collision=%" PRIu64
			" unmatched_complete=%" PRIu64 " loss=%" PRIu64
			" outstanding=%" PRIu64 "\n",
			setups, completions, collisions, unmatched, loss, outstanding);
	FILE *stats_out = summary && !no_text ? out : stderr;
	if (!quiet && (actions != ACT_ALL || filter_ops || window_start ||
		       window_end != UINT64_MAX))
		fprintf(stats_out,
			"selected_setup=%" PRIu64 " selected_complete=%" PRIu64 "\n",
			selected[1], selected[0]);
	if (!quiet && track)
		fprintf(stats_out,
			"matched=%" PRIu64 " mean_ns=%.1Lf max_ns=%" PRIu64 "\n",
			tracked, tracked ? total_latency / tracked : 0.L, max_latency);
	if (tasks && !quiet)
		print_tasks(stats_out, task_sort, lba_bytes != 0 || geometry_known);
	json_object_put(task_names);
	free(targets);
	for (size_t i = 0; i < input_count; i++)
		free(paths[i]);
	free(paths);
	free(inputs);
	if (ferror(out) || fclose(out))
		err(1, "output");
	free_format(global_format);
	free_format(action_format[0]);
	free_format(action_format[1]);
	if (requests)
		tdestroy(requests, free);
	free(heap);
	free(cpus);
	return strict && (!setups || loss || outstanding || collisions || unmatched)
		       ? 2
		       : 0;
}
