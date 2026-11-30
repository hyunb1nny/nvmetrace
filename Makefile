CC ?= cc
CPPFLAGS += -D_GNU_SOURCE
CFLAGS ?= -O2 -g -Wall -Wextra -Werror
LDLIBS += -ljson-c

all: nvmetrace nvmeparse

nvmetrace: nvmetrace.o capture.o net.o common.o
nvmetrace.o net.o: net.h
net.o: common.h
nvmeparse: nvmeparse.o output.o stats.o common.o
nvmeparse.o output.o: output.h
output.o stats.o: common.h
stats.o nvmeparse.o: stats.h
tests/capture_fixture: tests/capture_fixture.o capture.o common.o
nvmetrace.o tests/capture_fixture.o capture.o: capture.h
nvmetrace.o nvmeparse.o common.o capture.o tests/capture_fixture.o: common.h

tests/trace_cli: nvmetrace.o capture.o net.o common.o tests/trace_cli_stubs.o
	$(CC) $(LDFLAGS) -o $@ $^ $(LDLIBS) -Wl,--wrap=realpath,--wrap=contents,--wrap=ioctl,--wrap=mkdtemp

tests/trace_cli_stubs.o: common.h

check: all tests/capture_fixture tests/trace_cli
	python3 test_roundtrip.py

clean:
	$(RM) nvmetrace nvmeparse *.o tests/*.o tests/capture_fixture tests/trace_cli

.PHONY: all check clean
