#include <linux/nvme_ioctl.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include "capture.h"

#define ROOT "/sys/kernel/tracing"

static char instance[] = ROOT "/instances/nvmetrace-XXXXXX";
static size_t page_size;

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

static json_object *configure(int ctrl, int nsid, int kb, int count, int actions)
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
	for (size_t i = 0; i < ARRAY_SIZE(events); i++) {
		if (!(actions & (1 << i)))
			continue;
		pathf(path, "%s/events/nvme/%s/format", instance, events[i]);
		add_text(formats, names[i], path);
		pathf(name, "events/nvme/%s/filter", events[i]);
		snprintf(value, sizeof(value), "ctrl_id == %d && qid > 0", ctrl);
		setting(instance, name, value);
		pathf(name, "events/nvme/%s/enable", events[i]);
		setting(instance, name, "1");
	}
	snprintf(value, sizeof(value), "nvme%d", ctrl);
	json_object_object_add(meta, "controller", json_object_new_string(value));
	json_object_object_add(meta, "version", json_object_new_int(1));
	json_object_object_add(meta, "nsid", json_object_new_int(nsid));
	json_object_object_add(
		meta, "endian",
		json_object_new_string(
			__BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__ ? "little" : "big"));
	json_object_object_add(meta, "page", json_object_new_int64(page_size));
	json_object_object_add(meta, "formats", formats);
	add_text(meta, "header", ROOT "/events/header_page");
	return meta;
}

static void usage(FILE *fp)
{
	fputs("Usage: nvmetrace [options] -d DEVICE\n"
	      "  -d, --dev DEVICE            PCIe NVMe generic namespace (e.g. "
	      "/dev/ng0n1)\n"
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
	const char *device = NULL, *prefix = "trace", *directory = NULL;
	char path[PATH_MAX];
	bool snapshot = false, check = false, strict = false;
	int ctrl, nsid, seconds = 0, kb = 512, count = 4, actions = 0, opt;

	while ((opt = getopt_long(argc, argv, "d:w:o:D:a:b:n:h", opts, NULL)) != -1) {
		switch (opt) {
		case 'd':
			device = optarg;
			break;
		case 'D':
			directory = optarg;
			break;
		case 'o':
			prefix = optarg;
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
			if (!strcmp(optarg, "setup"))
				actions |= 1;
			else if (!strcmp(optarg, "complete"))
				actions |= 2;
			else
				errx(1, "unknown action %s", optarg);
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
		case 'h':
			usage(stdout);
			return 0;
		default:
			usage(stderr);
			return 1;
		}
	}
	if (!device && optind + 1 == argc)
		device = argv[optind++];
	if (directory && *prefix != '/' && strcmp(prefix, "-")) {
		pathf(path, "%s/%s", directory, prefix);
		prefix = path;
	}
	if (!device || optind != argc || (unsigned int)kb > MAX_FRAME / 1024) {
		usage(stderr);
		return 1;
	}
	nsid = namespace_id(device, &ctrl);
	install_handlers();
	if (!mkdtemp(instance))
		err(1, "%s", instance);
	atexit(cleanup);
	json_object *meta = configure(ctrl, nsid, kb, count, actions ? actions : 3);
	if (check) {
		printf("nvme%d nsid=%d page=%zu compatible\n", ctrl, nsid, page_size);
		return 0;
	}
	int ret = capture(instance, meta, prefix, seconds, snapshot, strict);
	json_object_put(meta);
	return ret;
}
