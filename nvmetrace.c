#include <glob.h>
#include <time.h>
#include <linux/nvme_ioctl.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include "capture.h"
#include "net.h"

static const char *root = "/sys/kernel/tracing";

struct target {
	int ctrl, nsid, lba_bytes, maj, min;
};
static struct target *targets;
static size_t nr_targets;

static char instance[PATH_MAX];
static size_t page_size;
static bool record_names, no_admin;

static void cleanup(void)
{
	char path[PATH_MAX];
	int fd;

	pathf(path, "%s/tracing_on", instance);
	fd = open(path, O_WRONLY);
	if (fd >= 0) {
		if (write(fd, "0", 1) < 0)
			warn("disable tracing");
		close(fd);
	}
	if (rmdir(instance))
		warn("remove %s", instance);
}

static void add_text(json_object *obj, const char *key, const char *path)
{
	char *text = contents(path);

	json_object_object_add(obj, key, json_object_new_string(text));
	free(text);
}

static int namespace_id(const char *device, int *ctrl)
{
	char path[PATH_MAX], sysfs[PATH_MAX], tail;
	struct stat st;
	unsigned int ns;
	int fd = open(device, O_RDONLY), id;

	if (fd < 0 || fstat(fd, &st))
		err(1, "%s", device);
	if (!S_ISCHR(st.st_mode))
		errx(1, "generic NVMe namespace required");
	pathf(path, "/sys/dev/char/%u:%u", major(st.st_rdev), minor(st.st_rdev));
	if (!realpath(path, sysfs))
		err(1, "%s", path);
	char *base = strrchr(sysfs, '/');
	if (!base || sscanf(base + 1, "ng%dn%u%c", ctrl, &ns, &tail) != 2)
		errx(1, "generic NVMe namespace required");
	pathf(path, "/sys/class/nvme/nvme%d/transport", *ctrl);
	char *transport = contents(path);
	if (strcmp(transport, "pcie\n"))
		errx(1, "PCIe namespace required");
	free(transport);
	id = ioctl(fd, NVME_IOCTL_ID);
	if (id < 0)
		err(1, "NVME_IOCTL_ID");
	close(fd);
	return id;
}

/* Match the namespace by NSID under its controller, not by a disk-name suffix. */
static void block_geometry(struct target *t)
{
	char path[PATH_MAX];
	glob_t dirs;
	pathf(path, "/sys/class/nvme/nvme%d/nvme*n*/nsid", t->ctrl);
	if (glob(path, 0, NULL, &dirs))
		return;
	for (size_t i = 0; i < dirs.gl_pathc; i++) {
		char *dir = dirs.gl_pathv[i];
		int nsid = 0, size = 0, maj = 0, min = 0;
		FILE *fp = fopen(dir, "r");
		if (!fp)
			continue;
		int ok = fscanf(fp, "%d", &nsid);
		fclose(fp);
		if (ok != 1 || nsid != t->nsid)
			continue;
		*strrchr(dir, '/') = 0;
		pathf(path, "%s/queue/logical_block_size", dir);
		fp = fopen(path, "r");
		if (!fp)
			continue;
		ok = fscanf(fp, "%d", &size);
		fclose(fp);
		if (ok != 1 || size < 512 || (size & (size - 1)))
			continue;
		t->lba_bytes = size;
		pathf(path, "%s/dev", dir);
		fp = fopen(path, "r");
		if (fp) {
			if (fscanf(fp, "%d:%d", &maj, &min) == 2) {
				t->maj = maj;
				t->min = min;
			}
			fclose(fp);
		}
		break;
	}
	globfree(&dirs);
}

static void add_device(const char *device)
{
	struct target t = {.maj = -1};
	t.nsid = namespace_id(device, &t.ctrl);
	for (size_t i = 0; i < nr_targets; i++)
		if (targets[i].ctrl == t.ctrl && targets[i].nsid == t.nsid)
			return;
	block_geometry(&t);
	targets = reallocarray(targets, nr_targets + 1, sizeof(*targets));
	if (!targets)
		err(1, "target list");
	targets[nr_targets++] = t;
}

static void load_devices(const char *file)
{
	FILE *fp = fopen(file, "r");
	char path[PATH_MAX];
	if (!fp)
		err(1, "%s", file);
	while (fscanf(fp, "%4095s", path) == 1)
		add_device(path);
	if (ferror(fp))
		err(1, "%s", file);
	fclose(fp);
}

static char *controller_filter(void)
{
	char *filter = NULL;
	size_t length = 0;
	FILE *fp = open_memstream(&filter, &length);
	if (!fp)
		err(1, "filter");
	fputs(no_admin ? "qid > 0 && (" : "(", fp);
	for (size_t i = 0; i < nr_targets; i++) {
		size_t j = 0;
		while (j < i && targets[j].ctrl != targets[i].ctrl)
			j++;
		if (j == i)
			fprintf(fp, "%sctrl_id == %d", i ? " || " : "",
				targets[i].ctrl);
	}
	fputs(")", fp);
	if (fclose(fp))
		err(1, "filter");
	return filter;
}

/* saved_cmdlines is a bounded, best-effort kernel cache of task names. */
static void add_task_names(json_object *meta)
{
	char path[PATH_MAX], *line = NULL;
	size_t cap = 0;
	pathf(path, "%s/saved_cmdlines", root);
	FILE *fp = fopen(path, "r");
	if (!fp)
		return;
	json_object *names = json_object_new_object();
	while (getline(&line, &cap, fp) > 0) {
		char *sep = strchr(line, ' ');
		if (!sep || sep == line)
			continue;
		*sep++ = 0;
		sep[strcspn(sep, "\n")] = 0;
		if (*sep)
			json_object_object_add(names, line,
					       json_object_new_string(sep));
	}
	free(line);
	fclose(fp);
	json_object_object_add(meta, "task_names", names);
}

static json_object *configure(int kb, int count, int actions, int version)
{
	static const char *events[] = {"nvme_setup_cmd", "nvme_complete_rq"};
	static const char *names[] = {"setup", "complete"};
	char path[PATH_MAX], name[PATH_MAX], value[80];
	json_object *meta = json_object_new_object(),
		    *formats = json_object_new_object();

	setting(instance, "tracing_on", "0");
	setting(instance, "trace_clock", "mono");
	pathf(path, "%s/buffer_subbuf_size_kb", instance);
	if (!access(path, F_OK)) {
		snprintf(value, sizeof(value), "%d", kb);
		setting(instance, "buffer_subbuf_size_kb", value);
		char *actual = contents(path);
		page_size = strtoul(actual, NULL, 10) * 1024;
		free(actual);
	} else {
		page_size = sysconf(_SC_PAGESIZE);
	}
	if (page_size != (size_t)kb * 1024)
		errx(1, "unsupported sub-buffer size; kernel uses %zu KiB",
		     page_size / 1024);
	snprintf(value, sizeof(value), "%lld", (long long)kb * count);
	setting(instance, "buffer_size_kb", value);
	char *filter = controller_filter();
	for (size_t i = 0; i < ARRAY_SIZE(events); i++) {
		if (!(actions & (1 << i)))
			continue;
		pathf(path, "%s/events/nvme/%s/format", instance, events[i]);
		add_text(formats, names[i], path);
		pathf(name, "events/nvme/%s/filter", events[i]);
		setting(instance, name, filter);
		pathf(name, "events/nvme/%s/enable", events[i]);
		setting(instance, name, "1");
	}
	free(filter);
	{
		json_object *list = json_object_new_array();
		for (size_t i = 0; i < nr_targets; i++) {
			json_object *t = json_object_new_object();
			json_object_object_add(t, "ctrl",
					       json_object_new_int(targets[i].ctrl));
			json_object_object_add(t, "nsid",
					       json_object_new_int(targets[i].nsid));
			if (targets[i].lba_bytes)
				json_object_object_add(
					t, "lba_bytes",
					json_object_new_int(targets[i].lba_bytes));
			if (targets[i].maj >= 0) {
				json_object_object_add(
					t, "major",
					json_object_new_int(targets[i].maj));
				json_object_object_add(
					t, "minor",
					json_object_new_int(targets[i].min));
			}
			json_object_array_add(list, t);
		}
		json_object_object_add(meta, "targets", list);
	}
	snprintf(value, sizeof(value), "nvme%d", targets[0].ctrl);
	json_object_object_add(meta, "controller", json_object_new_string(value));
	json_object_object_add(meta, "version", json_object_new_int(version));
	json_object_object_add(meta, "nsid", json_object_new_int(targets[0].nsid));
	json_object_object_add(
		meta, "endian",
		json_object_new_string(
			__BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__ ? "little" : "big"));
	json_object_object_add(meta, "page", json_object_new_int64(page_size));
	json_object_object_add(meta, "formats", formats);
	pathf(path, "%s/events/header_page", root);
	add_text(meta, "header", path);
	struct timespec mono, wall;
	if (clock_gettime(CLOCK_MONOTONIC, &mono) ||
	    clock_gettime(CLOCK_REALTIME, &wall))
		err(1, "clock anchor");
	int64_t offset = (int64_t)(wall.tv_sec - mono.tv_sec) * 1000000000 +
			 wall.tv_nsec - mono.tv_nsec;
	json_object_object_add(meta, "wall_offset_ns", json_object_new_int64(offset));
	if (record_names)
		add_task_names(meta);
	add_text(meta, "boot_id", "/proc/sys/kernel/random/boot_id");
	json_object_object_add(meta, "clock", json_object_new_string("mono"));
	return meta;
}

static void usage(FILE *fp)
{
	fputs("Usage: nvmetrace [options] -d DEVICE\n"
	      "  -d, --dev DEVICE            PCIe NVMe generic namespace (e.g. "
	      "/dev/ng0n1)\n"
	      "  -l, --listen                Receive one NVMe stream into -o FILE or "
	      "stdout (-)\n"
	      "  -H, --host HOST             Send stream to HOST; listener bind "
	      "address (default loopback)\n"
	      "  -p, --port PORT             TCP port (default 8462); -h HOST also "
	      "selects host\n"
	      "  -s, --no-sendfile           Receiver uses read/write instead of "
	      "splice\n"
	      "  -I, --input-devs FILE       Whitespace-separated devices; -d and "
	      "positional devices repeat\n"
	      "  -r, --relay DIR             tracefs root or debugfs mount\n"
	      "  -A, --set-mask HEX          NVMe bits: 1 setup, 2 complete, 3 both\n"
	      "      --no-admin              Exclude controller admin queue (QID 0)\n"
	      "      --task-names            Save tracefs task-name cache at capture "
	      "start\n"
	      "      --trace-version 1|2     Native metadata version (multi-device "
	      "requires 2)\n"
	      "  -V, --version               Print tool version\n"
	      "  -a, --act-mask ACTION       setup or complete; repeatable (default: "
	      "both)\n"
	      "  -w, --stopwatch SECONDS     Stop after SECONDS (default: until "
	      "interrupted)\n"
	      "  -b, --buffer-size KIB       Sub-buffer size in KiB (default: 512)\n"
	      "  -n, --num-sub-buffers N     Sub-buffers per CPU (default: 4)\n"
	      "  -o, --output PREFIX         Per-CPU files (default: trace); - streams "
	      "to stdout\n"
	      "  -D, --output-dir DIR        Prepend DIR to relative output prefixes\n"
	      "      --snapshot              Drain CPU buffers only after capture "
	      "stops\n"
	      "      --backend NAME          Capture backend (tracefs)\n"
	      "      --check                 Check device and tracefs configuration, "
	      "then exit\n"
	      "      --strict                Exit 2 when the kernel reports loss\n"
	      "  -h, --help                  Show this help\n\n"
	      "Example: nvmetrace -d /dev/ng0n1 -w 10 -o - | nvmeparse -i -\n",
	      fp);
}

int main(int argc, char **argv)
{
	static const struct option opts[] = {{"dev", 1, NULL, 'd'},
					     {"input-devs", 1, NULL, 'I'},
					     {"relay", 1, NULL, 'r'},
					     {"task-names", 0, NULL, 257},
					     {"no-admin", 0, NULL, 258},
					     {"trace-version", 1, NULL, 256},
					     {"version", 0, NULL, 'V'},
					     {"set-mask", 1, NULL, 'A'},
					     {"listen", 0, NULL, 'l'},
					     {"host", 1, NULL, 'H'},
					     {"port", 1, NULL, 'p'},
					     {"no-sendfile", 0, NULL, 's'},
					     {"act-mask", 1, NULL, 'a'},
					     {"output", 1, NULL, 'o'},
					     {"output-dir", 1, NULL, 'D'},
					     {"stopwatch", 1, NULL, 'w'},
					     {"buffer-size", 1, NULL, 'b'},
					     {"num-sub-buffers", 1, NULL, 'n'},
					     {"backend", 1, NULL, 'B'},
					     {"snapshot", 0, NULL, 'S'},
					     {"check", 0, NULL, 'C'},
					     {"strict", 0, NULL, 'T'},
					     {"help", 0, NULL, 'h'},
					     {0}};
	const char *prefix = "trace", *directory = NULL;
	char output_prefix[PATH_MAX];
	bool listen_mode = false, copy = false, explicit_output = false;
	const char *host = NULL, *port = "8462";
	bool snapshot = false, check = false, strict = false;
	int version = 0;
	int seconds = 0, kb = 512, count = 4, actions = 0, opt;

	while ((opt = getopt_long(argc, argv, "d:I:r:w:o:D:a:A:b:n:h::H:p:lsvV", opts,
				  NULL)) != -1) {
		switch (opt) {
		case 'd':
			add_device(optarg);
			break;
		case 258:
			no_admin = true;
			break;
		case 257:
			record_names = true;
			break;
		case 256:
			version = number(optarg, 1);
			if (version > 2)
				errx(1, "NVMe metadata versions: 1 or 2");
			break;
		case 'I':
			load_devices(optarg);
			break;
		case 'r':
			root = optarg;
			break;
		case 'v':
		case 'V':
			puts("nvmetrace " TOOL_VERSION);
			return 0;
		case 'D':
			directory = optarg;
			break;
		case 'o':
			prefix = optarg;
			explicit_output = true;
			break;
		case 'w':
			seconds = number(optarg, 1);
			break;
		case 'b':
			kb = number(optarg, 1);
			break;
		case 'n':
			count = number(optarg, 1);
			break;
		case 'a':
			actions |= action_mask(optarg, false);
			break;
		case 'A':
			actions = action_mask(optarg, true);
			break;
		case 'B':
			if (strcmp(optarg, "tracefs"))
				errx(1, "unknown backend");
			break;
		case 'S':
			snapshot = true;
			break;
		case 'C':
			check = true;
			break;
		case 'T':
			strict = true;
			break;
		case 'l':
			listen_mode = true;
			break;
		case 's':
			copy = true;
			break;
		case 'p':
			if (number(optarg, 1) > 65535)
				errx(1, "invalid TCP port");
			port = optarg;
			break;
		case 'H':
			host = optarg;
			break;
		case 'h':
			if (optarg) {
				host = optarg;
				break;
			}
			if (!strcmp(argv[optind - 1], "-h") && optind < argc &&
			    argv[optind][0] != '-') {
				host = argv[optind++];
				break;
			}
			usage(stdout);
			return 0;
		default:
			usage(stderr);
			return 1;
		}
	}
	while (optind < argc)
		add_device(argv[optind++]);
	if (directory && *prefix != '/' && strcmp(prefix, "-")) {
		pathf(output_prefix, "%s/%s", directory, prefix);
		prefix = output_prefix;
	}
	if (listen_mode) {
		if (nr_targets || check || snapshot)
			errx(1, "listener takes no capture device");
		receive_capture(host ? host : "127.0.0.1", port, prefix, copy);
		return 0;
	}
	if (host && explicit_output && strcmp(prefix, "-"))
		errx(1, "sender streams to host; select -o FILE on receiver");
	if (copy && !host)
		errx(1, "--no-sendfile is a network option");
	if (!version)
		version = nr_targets > 1 ? 2 : 1;
	if (version == 1 && nr_targets > 1)
		errx(1, "multi-device capture requires version 2");
	if (!nr_targets || (unsigned int)kb > MAX_FRAME / 1024) {
		usage(stderr);
		return 1;
	}
	char instances_path[PATH_MAX];
	pathf(instances_path, "%s/tracing/instances", root);
	char trace_root[PATH_MAX];
	if (!access(instances_path, F_OK)) {
		pathf(trace_root, "%s/tracing", root);
		root = trace_root;
	}
	pathf(instance, "%s/instances/nvmetrace-XXXXXX", root);
	install_handlers();
	if (!mkdtemp(instance))
		err(1, "%s", instance);
	atexit(cleanup);
	json_object *meta = configure(kb, count, actions ? actions : ACT_ALL, version);
	if (check) {
		for (size_t i = 0; i < nr_targets; i++)
			printf("nvme%d nsid=%d page=%zu compatible\n", targets[i].ctrl,
			       targets[i].nsid, page_size);
		json_object_put(meta);
		free(targets);
		return 0;
	}
	if (host) {
		connect_output(host, port);
		prefix = "-";
	}
	int ret = capture(instance, meta, prefix, seconds, snapshot, strict);
	json_object_put(meta);
	free(targets);
	return ret;
}
