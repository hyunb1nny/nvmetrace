/* Exercise the real reader with two synthetic per-CPU buffers. */
#include "../capture.h"

int main(int argc, char **argv)
{
	if (argc != 5)
		errx(1, "usage: capture_fixture INSTANCE META PREFIX MODE");
	json_object *meta = json_object_from_file(argv[2]);
	if (!meta)
		errx(1, "read metadata");
	install_handlers();
	int ret =
		capture(argv[1], meta, argv[3], 1, !strcmp(argv[4], "snapshot"), true);
	json_object_put(meta);
	return ret;
}
