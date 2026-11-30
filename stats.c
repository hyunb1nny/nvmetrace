#include <inttypes.h>
#include <search.h>
#include "stats.h"

struct task {
	int pid;
	const char *group;
	uint64_t counts[8];
};
static void *index_root;
static struct task **tasks;
static size_t count, capacity;
static const char keys[] = "qQrRwWcC";
static int sort_index;

static int by_pid(const void *a, const void *b)
{
	const struct task *x = a, *y = b;
	if (x->group && y->group)
		return strcmp(x->group, y->group);
	if (x->group || y->group)
		return x->group ? 1 : -1;
	return (x->pid > y->pid) - (x->pid < y->pid);
}

void account_task(int pid, const char *group, bool setup, int opcode, uint64_t bytes)
{
	struct task key = {.pid = pid, .group = group},
		    **slot = tfind(&key, &index_root, by_pid);
	struct task *t;
	if (slot) {
		t = *slot;
	} else {
		t = xalloc(1, sizeof(*t));
		*t = key;
		if (!tsearch(t, &index_root, by_pid))
			err(1, "task index");
		if (count == capacity) {
			capacity = capacity ? capacity * 2 : 16;
			tasks = reallocarray(tasks, capacity, sizeof(*tasks));
			if (!tasks)
				err(1, "task list");
		}
		tasks[count++] = t;
	}
	unsigned int i = setup ? 0 : 6;
	t->counts[i]++;
	t->counts[i + 1] += bytes;
	if (setup && (opcode == 1 || opcode == 2)) {
		i = opcode == 2 ? 2 : 4;
		t->counts[i]++;
		t->counts[i + 1] += bytes;
	}
}

static int by_count(const void *a, const void *b)
{
	const struct task *x = *(struct task *const *)a, *y = *(struct task *const *)b;
	if (sort_index >= 0 && x->counts[sort_index] != y->counts[sort_index])
		return x->counts[sort_index] > y->counts[sort_index] ? -1 : 1;
	return by_pid(x, y);
}

void print_tasks(FILE *out, char sort, bool show_bytes)
{
	const char *p = strchr(keys, sort);
	sort_index = p ? (int)(p - keys) : -1;
	if (count)
		qsort(tasks, count, sizeof(*tasks), by_count);
	for (size_t i = 0; i < count; i++) {
		struct task *t = tasks[i];
		if (t->group)
			fprintf(out, "setup_comm=%s", t->group);
		else
			fprintf(out, "setup_tid=%d", t->pid);
		fprintf(out,
			" setup=%" PRIu64 " read=%" PRIu64 " write=%" PRIu64
			" complete=%" PRIu64,
			t->counts[0], t->counts[2], t->counts[4], t->counts[6]);
		if (show_bytes)
			fprintf(out,
				" setup_bytes=%" PRIu64 " read_bytes=%" PRIu64
				" write_bytes=%" PRIu64 " complete_bytes=%" PRIu64,
				t->counts[1], t->counts[3], t->counts[5], t->counts[7]);
		fputc('\n', out);
	}
	if (index_root)
		tdestroy(index_root, free);
	free(tasks);
}
