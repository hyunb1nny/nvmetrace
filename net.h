#ifndef NVMTRACE_NET_H
#define NVMTRACE_NET_H
void connect_output(const char *host, const char *port);
void receive_capture(const char *host, const char *port, const char *output, bool copy);
#endif
