CC ?= cc
CPPFLAGS += -D_GNU_SOURCE
CFLAGS ?= -O2 -g -Wall -Wextra -Werror
LDLIBS += -ljson-c

all: nvmetrace nvmeparse

nvmetrace: nvmetrace.o capture.o common.o
nvmeparse: nvmeparse.o common.o
tests/capture_fixture: tests/capture_fixture.o capture.o common.o
nvmetrace.o tests/capture_fixture.o capture.o: capture.h
nvmetrace.o nvmeparse.o common.o capture.o tests/capture_fixture.o: common.h

check: all tests/capture_fixture
	python3 test_roundtrip.py

clean:
	$(RM) nvmetrace nvmeparse *.o tests/*.o tests/capture_fixture

.PHONY: all check clean
