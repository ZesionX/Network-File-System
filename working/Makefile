CC = gcc
CFLAGS = -Wall -Wextra -O2 -pthread
COMMON = common.h

all: s c ss

s: ser.c try.c lru.c $(COMMON)
	$(CC) $(CFLAGS) ser.c -o s

c: cli.c $(COMMON)
	$(CC) $(CFLAGS) cli.c -o c

ss: ss.c fileops.c $(COMMON)
	$(CC) $(CFLAGS) ss.c -o ss

clean:
	rm -f s c ss

.PHONY: all clean
