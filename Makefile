CFLAGS ?= -O2 -Wall -Wextra -Werror
all: nvmedrain
nvmedrain: drain.c
	$(CC) $(CFLAGS) -o $@ $<
