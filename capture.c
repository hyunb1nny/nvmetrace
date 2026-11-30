#include <glob.h>
#include <poll.h>
#include <time.h>
#include "capture.h"

struct cpu {
	int id, out;
	uint64_t bytes;
	json_object *info;
};

static const char *instance;
static struct cpu *cpus;
static struct pollfd *fds;
static size_t nr_cpus, page_size;
static unsigned char *page, *watermark;
static bool piping;
static volatile sig_atomic_t stopping;

static void stop(int sig)
{
	(void)sig;
	stopping = 1;
}

void install_handlers(void)
{
	signal(SIGINT, stop);
	signal(SIGTERM, stop);
	signal(SIGALRM, stop);
	signal(SIGPIPE, SIG_IGN);
}

static void close_readers(void)
{
	/* The kernel drops the instance after its raw readers close. */
	for (size_t i = 0; i < nr_cpus; i++)
		if (fds && fds[i].fd >= 0)
			close(fds[i].fd);
	free(fds);
}

static void frame(char kind, int cpu, const void *data, size_t len)
{
	unsigned char header[9] = {kind};

	if (len > MAX_FRAME)
		errx(1, "oversized stream frame");
	put_le(header + 1, cpu, 4);
	put_le(header + 5, len, 4);
	write_all(STDOUT_FILENO, header, sizeof(header));
	write_all(STDOUT_FILENO, data, len);
}

static int new_output(const char *path)
{
	int fd = open(path, O_WRONLY | O_CREAT | O_EXCL, 0666);

	if (fd < 0)
		err(1, "%s", path);
	return fd;
}

static int open_buffers(const char *prefix, json_object *meta)
{
	char path[PATH_MAX], key[32];
	glob_t paths;
	int manifest = -1;
	json_object *list = json_object_new_object();

	pathf(path, "%s/per_cpu/cpu[0-9]*", instance);
	if (glob(path, 0, NULL, &paths))
		errx(1, "no CPU buffers");
	nr_cpus = paths.gl_pathc;
	cpus = xalloc(nr_cpus, sizeof(*cpus));
	fds = xalloc(nr_cpus, sizeof(*fds));
	for (size_t i = 0; i < nr_cpus; i++)
		fds[i].fd = -1;
	page = xalloc(page_size, 1);
	watermark = xalloc(8 + nr_cpus * 4, 1);
	if (!piping) {
		pathf(path, "%s.nvmetrace.meta", prefix);
		manifest = new_output(path);
	}
	for (size_t i = 0; i < nr_cpus; i++) {
		const char *dir = paths.gl_pathv[i];
		struct cpu *cpu = &cpus[i];

		cpu->id = number(strrchr(dir, '/') + 4, 0);
		pathf(path, "%s/trace_pipe_raw", dir);
		fds[i].fd = open(path, O_RDONLY | O_NONBLOCK);
		if (fds[i].fd < 0)
			err(1, "%s", path);
		fds[i].events = POLLIN;
		if (!piping) {
			pathf(path, "%s.nvmetrace.%d", prefix, cpu->id);
			cpu->out = new_output(path);
		}
		snprintf(key, sizeof(key), "%d", cpu->id);
		cpu->info = json_object_new_object();
		json_object_object_add(cpu->info, "bytes", json_object_new_int(0));
		json_object_object_add(list, key, cpu->info);
	}
	globfree(&paths);
	json_object_object_add(meta, "cpus", list);
	return manifest;
}

static bool drain(size_t i)
{
	ssize_t n;

	do {
		n = read(fds[i].fd, page, page_size);
	} while (n < 0 && errno == EINTR);
	if (!n || (n < 0 && errno == EAGAIN))
		return false;
	if (n < 0)
		err(1, "read CPU %d", cpus[i].id);
	if ((size_t)n != page_size)
		errx(1, "short trace page");
	if (piping)
		frame('P', cpus[i].id, page, page_size);
	else
		write_all(cpus[i].out, page, page_size);
	cpus[i].bytes += page_size;
	return true;
}

static uint64_t now_ns(void)
{
	struct timespec t;

	if (clock_gettime(CLOCK_MONOTONIC, &t))
		err(1, "clock_gettime");
	return (uint64_t)t.tv_sec * 1000000000 + t.tv_nsec;
}

static void stream(void)
{
	uint64_t next_sweep = 0;

	while (!stopping) {
		uint64_t now = now_ns();

		if (now >= next_sweep) {
			size_t used = 8;

			put_le(watermark, now, 8);
			for (size_t i = 0; i < nr_cpus; i++) {
				if (!drain(i) && piping) {
					put_le(watermark + used, cpus[i].id, 4);
					used += 4;
				}
			}
			if (piping)
				frame('W', 0, watermark, used);
			next_sweep = now + 100000000;
		}
		int ret = poll(fds, nr_cpus, (next_sweep - now) / 1000000);
		if (ret < 0 && errno == EINTR)
			continue;
		if (ret < 0)
			err(1, "poll");
		for (size_t i = 0; ret && i < nr_cpus; i++) {
			if (!fds[i].revents)
				continue;
			if (fds[i].revents & (POLLNVAL | POLLERR))
				errx(1, "poll error on CPU %d", cpus[i].id);
			drain(i);
			ret--;
		}
	}
}

static uint64_t finish(json_object *meta)
{
	static const char *keys[] = {"overrun:", "commit overrun:", "dropped events:"};
	uint64_t lost = 0;
	char path[PATH_MAX];

	for (size_t i = 0; i < nr_cpus; i++) {
		unsigned int found = 0;
		while (drain(i))
			;
		pathf(path, "%s/per_cpu/cpu%d/stats", instance, cpus[i].id);
		char *stats = contents(path), *rest = stats, *line;
		json_object_object_add(cpus[i].info, "stats",
				       json_object_new_string(stats));
		while ((line = strsep(&rest, "\n"))) {
			for (size_t k = 0; k < ARRAY_SIZE(keys); k++) {
				size_t n = strlen(keys[k]);
				if (!strncmp(line, keys[k], n)) {
					lost += strtoull(line + n, NULL, 10);
					found |= 1U << k;
				}
			}
		}
		free(stats);
		if (found != 7)
			errx(1, "incomplete loss statistics for CPU %d", cpus[i].id);
		json_object_object_add(cpus[i].info, "bytes",
				       json_object_new_int64(cpus[i].bytes));
		if (!piping && close(cpus[i].out))
			err(1, "close capture");
	}
	json_object_object_add(meta, "loss", json_object_new_int64(lost));
	return lost;
}

int capture(const char *dir, json_object *meta, const char *prefix, int seconds,
	    bool snapshot, bool strict)
{
	instance = dir;
	page_size = json_object_get_int64(json_object_object_get(meta, "page"));
	if (!page_size || page_size > MAX_FRAME)
		errx(1, "invalid page size");
	atexit(close_readers);
	piping = !strcmp(prefix, "-");
	int manifest = open_buffers(prefix, meta);
	if (piping) {
		const char *text = json_object_to_json_string(meta);
		write_all(1, MAGIC, sizeof(MAGIC) - 1);
		frame('H', 0, text, strlen(text));
	}
	setting(instance, "tracing_on", "1");
	alarm(seconds);
	if (snapshot) {
		sigset_t mask, old;
		sigemptyset(&mask);
		sigaddset(&mask, SIGINT);
		sigaddset(&mask, SIGTERM);
		sigaddset(&mask, SIGALRM);
		sigprocmask(SIG_BLOCK, &mask, &old);
		while (!stopping)
			sigsuspend(&old);
		sigprocmask(SIG_SETMASK, &old, NULL);
	} else {
		stream();
	}
	setting(instance, "tracing_on", "0");
	alarm(0);
	uint64_t lost = finish(meta);
	const char *text = json_object_to_json_string(meta);
	if (piping) {
		frame('E', 0, text, strlen(text));
	} else {
		write_all(manifest, text, strlen(text));
		if (close(manifest))
			err(1, "close manifest");
	}
	fprintf(stderr, "loss=%llu\n", (unsigned long long)lost);
	free(page);
	free(watermark);
	free(cpus);
	return strict && lost ? 2 : 0;
}
