// SPDX-License-Identifier: GPL-2.0
#define _GNU_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <linux/aio_abi.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#define PAGE 4096
#define MAX_THREADS 256
#define MAX_DEPTH 256

#ifndef O_DIRECT
#define O_DIRECT 0
#endif

struct worker {
	pthread_t tid;
	int fd;
	int idx;
	size_t n;
	uint64_t *lat;
	uint64_t pos;
	uint64_t rng;
	int failed;
};

static off_t pages;
static int threads = 1;
static int depth = 1;
static int seq;
static int do_write;

static uint64_t nsec(void)
{
	struct timespec ts;

	if (clock_gettime(CLOCK_MONOTONIC, &ts))
		return 0;
	return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static int cmp_u64(const void *a, const void *b)
{
	uint64_t x = *(const uint64_t *)a;
	uint64_t y = *(const uint64_t *)b;

	if (x < y)
		return -1;
	if (x > y)
		return 1;
	return 0;
}

static uint64_t percentile(const uint64_t *samples, size_t n, unsigned numer,
			   unsigned denom)
{
	size_t idx = (n - 1) * numer / denom;

	return samples[idx];
}

static off_t next_off(struct worker *w)
{
	uint64_t page;

	if (seq) {
		page = w->pos++ % (uint64_t)pages;
	} else {
		w->rng ^= w->rng << 13;
		w->rng ^= w->rng >> 7;
		w->rng ^= w->rng << 17;
		page = w->rng % (uint64_t)pages;
	}
	return (off_t)(page * PAGE);
}

static void fill(void *buf, off_t off)
{
	uint64_t *p = buf;
	size_t i;

	for (i = 0; i < PAGE / sizeof(*p); i++)
		p[i] = (uint64_t)off ^ i;
}

static void run_sync(struct worker *w, void *buf)
{
	size_t i;

	for (i = 0; i < w->n; i++) {
		off_t off = next_off(w);
		uint64_t t0;
		ssize_t r;

		if (do_write)
			fill(buf, off);
		t0 = nsec();
		r = do_write ? pwrite(w->fd, buf, PAGE, off) : pread(w->fd, buf, PAGE, off);
		if (r != PAGE) {
			perror(do_write ? "pwrite" : "pread");
			w->failed = 1;
			return;
		}
		w->lat[i] = nsec() - t0;
	}
}

static void prep(struct worker *w, struct iocb *cb, char *buf, int slot)
{
	off_t off = next_off(w);

	memset(cb, 0, sizeof(*cb));
	if (do_write)
		fill(buf, off);
	cb->aio_data = (uint64_t)slot;
	cb->aio_lio_opcode = do_write ? IOCB_CMD_PWRITE : IOCB_CMD_PREAD;
	cb->aio_fildes = (uint32_t)w->fd;
	cb->aio_buf = (uint64_t)(uintptr_t)buf;
	cb->aio_nbytes = PAGE;
	cb->aio_offset = off;
}

static void run_aio(struct worker *w, char *bufs)
{
	struct iocb cbs[MAX_DEPTH], *ptrs[MAX_DEPTH];
	struct io_event ev[MAX_DEPTH];
	uint64_t start[MAX_DEPTH];
	aio_context_t ctx = 0;
	size_t issued = 0, done = 0;
	int q = depth, i;

	if ((size_t)q > w->n)
		q = (int)w->n;
	if (syscall(SYS_io_setup, q, &ctx)) {
		perror("io_setup");
		w->failed = 1;
		return;
	}
	for (i = 0; i < q; i++) {
		prep(w, &cbs[i], bufs + (size_t)i * PAGE, i);
		ptrs[i] = &cbs[i];
		start[i] = nsec();
	}
	if (syscall(SYS_io_submit, ctx, q, ptrs) != q) {
		perror("io_submit");
		w->failed = 1;
		goto out;
	}
	issued = (size_t)q;
	while (done < w->n) {
		long got = syscall(SYS_io_getevents, ctx, 1, q, ev, NULL);

		if (got < 0) {
			if (errno == EINTR)
				continue;
			perror("io_getevents");
			w->failed = 1;
			goto out;
		}
		for (i = 0; i < got; i++) {
			int slot = (int)ev[i].data;
			struct iocb *cb = &cbs[slot];

			if (ev[i].res != PAGE) {
				fprintf(stderr, "aio %s: %lld\n", do_write ? "write" : "read",
					(long long)ev[i].res);
				w->failed = 1;
				goto out;
			}
			w->lat[done++] = nsec() - start[slot];
			if (issued == w->n)
				continue;
			prep(w, cb, bufs + (size_t)slot * PAGE, slot);
			start[slot] = nsec();
			if (syscall(SYS_io_submit, ctx, 1, &cb) != 1) {
				perror("io_submit");
				w->failed = 1;
				goto out;
			}
			issued++;
		}
	}
out:
	syscall(SYS_io_destroy, ctx);
}

static void *work(void *arg)
{
	struct worker *w = arg;
	void *bufs = NULL;

	if (posix_memalign(&bufs, PAGE, (size_t)depth * PAGE)) {
		w->failed = 1;
		return NULL;
	}
	if (depth == 1)
		run_sync(w, bufs);
	else
		run_aio(w, bufs);
	free(bufs);
	return NULL;
}

static void usage(const char *prog)
{
	fprintf(stderr,
		"usage: %s [-t threads] [-q depth] [-S] [-w] <file> [samples]\n"
		"\n"
		"4KiB O_DIRECT IO latency. samples is the total over all threads, default 10000.\n"
		"\n"
		"  -t    worker threads, default 1\n"
		"  -q    IOs in flight per thread through Linux AIO, default 1 (plain pread)\n"
		"  -S    sequential offsets, each thread starting at its own slice\n"
		"  -w    write instead of read; this overwrites the file\n",
		prog);
}

int main(int argc, char **argv)
{
	struct worker *ws = NULL;
	size_t samples = 10000, total = 0;
	uint64_t *lat = NULL, t0, elapsed;
	off_t bytes;
	int fd, opt, rc = 1, t;

	while ((opt = getopt(argc, argv, "t:q:Swh")) != -1) {
		switch (opt) {
		case 't':
			threads = atoi(optarg);
			break;
		case 'q':
			depth = atoi(optarg);
			break;
		case 'S':
			seq = 1;
			break;
		case 'w':
			do_write = 1;
			break;
		default:
			usage(argv[0]);
			return 2;
		}
	}
	if (threads < 1 || threads > MAX_THREADS || depth < 1 || depth > MAX_DEPTH ||
	    argc - optind < 1 || argc - optind > 2) {
		usage(argv[0]);
		return 2;
	}
	if (argc - optind == 2) {
		samples = strtoul(argv[optind + 1], NULL, 10);
		if (samples < 1)
			return 2;
	}
	if (samples < (size_t)threads)
		threads = (int)samples;
	fd = open(argv[optind], (do_write ? O_RDWR : O_RDONLY) | O_DIRECT);
	if (fd < 0) {
		perror(argv[optind]);
		return 1;
	}
	bytes = lseek(fd, 0, SEEK_END);
	if (bytes < PAGE) {
		fprintf(stderr, "%s is smaller than 4KiB\n", argv[optind]);
		goto out;
	}
	pages = bytes / PAGE;
	ws = calloc((size_t)threads, sizeof(*ws));
	lat = calloc(samples, sizeof(*lat));
	if (!ws || !lat)
		goto out;
	for (t = 0; t < threads; t++) {
		struct worker *w = &ws[t];

		w->fd = fd;
		w->idx = t;
		w->n = samples / (size_t)threads + ((size_t)t < samples % (size_t)threads);
		w->lat = lat + total;
		w->pos = (uint64_t)pages / (uint64_t)threads * (uint64_t)t;
		w->rng = 0x9e3779b97f4a7c15ull * (uint64_t)(t + 1);
		total += w->n;
	}
	t0 = nsec();
	for (t = 0; t < threads; t++) {
		if (pthread_create(&ws[t].tid, NULL, work, &ws[t])) {
			perror("pthread_create");
			threads = t;
			ws[0].failed = 1;
			break;
		}
	}
	for (t = 0; t < threads; t++)
		pthread_join(ws[t].tid, NULL);
	elapsed = nsec() - t0;
	for (t = 0; t < threads; t++)
		if (ws[t].failed)
			goto out;
	qsort(lat, samples, sizeof(*lat), cmp_u64);
	printf("samples %zu p50 %llu p95 %llu p99 %llu p999 %llu iops %llu\n", samples,
	       (unsigned long long)percentile(lat, samples, 50, 100),
	       (unsigned long long)percentile(lat, samples, 95, 100),
	       (unsigned long long)percentile(lat, samples, 99, 100),
	       (unsigned long long)percentile(lat, samples, 999, 1000),
	       (unsigned long long)(elapsed ? samples * 1000000000ull / elapsed : 0));
	rc = 0;
out:
	free(lat);
	free(ws);
	close(fd);
	return rc;
}
