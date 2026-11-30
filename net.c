#include <netdb.h>
#include <sys/socket.h>
#include "common.h"
#include "net.h"

static int endpoint(const char *host, const char *port, bool server)
{
	struct addrinfo hints = {.ai_socktype = SOCK_STREAM,
				 .ai_flags = AI_NUMERICSERV},
			*list;
	int ret = getaddrinfo(host, port, &hints, &list);
	if (ret)
		errx(1, "%s: %s", host, gai_strerror(ret));
	int fd = -1;
	for (struct addrinfo *ai = list; ai; ai = ai->ai_next) {
		fd = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
		if (fd < 0)
			continue;
		if (server) {
			int yes = 1;
			setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
			ret = bind(fd, ai->ai_addr, ai->ai_addrlen);
			if (!ret)
				ret = listen(fd, 1);
		} else
			ret = connect(fd, ai->ai_addr, ai->ai_addrlen);
		if (!ret)
			break;
		close(fd);
		fd = -1;
	}
	freeaddrinfo(list);
	if (fd < 0)
		err(1, "%s:%s", host, port);
	return fd;
}

void connect_output(const char *host, const char *port)
{
	int fd = endpoint(host, port, false);
	if (dup2(fd, STDOUT_FILENO) < 0)
		err(1, "redirect stream");
	if (fd != STDOUT_FILENO)
		close(fd);
}

static void copy_stream(int fd, int out)
{
	unsigned char buf[65536];
	for (;;) {
		ssize_t n = read(fd, buf, sizeof(buf));
		if (n < 0 && errno == EINTR)
			continue;
		if (n < 0)
			err(1, "read network stream");
		if (!n)
			return;
		write_all(out, buf, n);
	}
}

/* Linux splice needs one pipe endpoint for each transfer. */
static void splice_stream(int fd, int out)
{
	int p[2];
	if (pipe(p))
		err(1, "pipe");
	for (;;) {
		ssize_t n = splice(fd, NULL, p[1], NULL, 65536, 0);
		if (n < 0 && errno == EINTR)
			continue;
		if (n < 0 && (errno == EINVAL || errno == ENOSYS)) {
			copy_stream(fd, out);
			break;
		}
		if (n < 0)
			err(1, "splice socket");
		if (!n)
			break;
		while (n > 0) {
			ssize_t done = splice(p[0], NULL, out, NULL, n, 0);
			if (done < 0 && errno == EINTR)
				continue;
			if (done < 0 && (errno == EINVAL || errno == ENOSYS)) {
				close(p[1]);
				copy_stream(p[0], out);
				close(p[0]);
				copy_stream(fd, out);
				return;
			}
			if (done <= 0)
				err(1, "splice output");
			n -= done;
		}
	}
	close(p[0]);
	close(p[1]);
}

void receive_capture(const char *host, const char *port, const char *output, bool copy)
{
	int sock = endpoint(host, port, true);
	fprintf(stderr, "listening on %s:%s\n", host, port);
	int fd = accept(sock, NULL, NULL);
	if (fd < 0)
		err(1, "accept");
	close(sock);
	int out = !strcmp(output, "-")
			  ? STDOUT_FILENO
			  : open(output, O_CREAT | O_EXCL | O_WRONLY, 0666);
	if (out < 0)
		err(1, "%s", output);
	if (copy)
		copy_stream(fd, out);
	else
		splice_stream(fd, out);
	close(fd);
	if (close(out))
		err(1, "close network capture");
}
