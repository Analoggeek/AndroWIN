# Standalone build for kvmcheck. Intentionally independent of the top-level
# Makefile so it builds even when the VMM itself does not.
CC      ?= gcc
CFLAGS  ?= -O2 -g -std=c11 -D_GNU_SOURCE -Wall -Wextra -Werror

kvmcheck: main.c
	$(CC) $(CFLAGS) -o $@ $<

.PHONY: clean run
run: kvmcheck
	./kvmcheck; echo "exit=$$?"

clean:
	rm -f kvmcheck
