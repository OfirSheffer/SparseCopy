CC = gcc
CFLAGS = -std=c17 -Wall -Wextra -Werror -pedantic

.PHONY: all clean
all: sparse_copy

sparse_copy: sparse_copy.c
	$(CC) $(CFLAGS) $< -o $@

clean:
	rm -f sparse_copy
