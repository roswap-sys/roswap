CFLAGS ?= -O2 -Wall -Wextra

PROGS := blkcheck memhold latread swapbench

all: $(PROGS)

blkcheck: blkcheck.c
	$(CC) $(CFLAGS) -pthread -o $@ blkcheck.c

latread: latread.c
	$(CC) $(CFLAGS) -pthread -o $@ latread.c

clean:
	rm -f $(PROGS)

.PHONY: all clean
