#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

/* One stopped tracefs CPU buffer. Each read returns a raw sub-buffer. */
int main(int argc, char **argv)
{
    if (argc != 4) return 2;
    size_t size = strtoul(argv[3], NULL, 10);
    char *page = malloc(size);
    int fd = open(argv[1], O_RDONLY | O_NONBLOCK);
    if (!page || fd < 0) { perror("raw buffer"); return 1; }
    FILE *out = fopen(argv[2], "wbx");
    if (!out) { perror("capture file"); return 1; }
    for (;;) {
        ssize_t n = read(fd, page, size);
        if (!n || (n < 0 && errno == EAGAIN)) break;
        if (n < 0 && errno == EINTR) continue;
        if (n != (ssize_t)size || fwrite(page, size, 1, out) != 1) {
            fputs("short raw page or output error\n", stderr);
            return 1;
        }
    }
    return fclose(out) != 0;
}
