CFLAGS ?= -O2 -Wall -Wextra -Werror
all: nvmcmddrain
nvmcmddrain: drain.c
	$(CC) $(CFLAGS) -o $@ $<
