// SPDX-License-Identifier: GPL-2.0
#define _GNU_SOURCE

#include <ctype.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define PAGE 4096
#define SUB_BITS 3
#define NR_BUCKETS (64 << SUB_BITS)

enum mode { MODE_RANDOM, MODE_SEQ, MODE_FORKSCAN };

static uint64_t hist[NR_BUCKETS];
static uint64_t touches;
static uint64_t lat_max;
static volatile uint64_t sink;

static uint64_t nsec(void)
{
	struct timespec ts;

	if (clock_gettime(CLOCK_MONOTONIC, &ts))
		return 0;
	return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static unsigned int bucket_of(uint64_t ns)
{
	unsigned int msb;

	if (ns < (1u << SUB_BITS))
		return (unsigned int)ns;
	msb = 63 - (unsigned int)__builtin_clzll(ns);
	return ((msb - SUB_BITS + 1) << SUB_BITS) |
	       (unsigned int)((ns >> (msb - SUB_BITS)) & ((1u << SUB_BITS) - 1));
}

static uint64_t bucket_top(unsigned int b)
{
	unsigned int hi = b >> SUB_BITS, lo = b & ((1u << SUB_BITS) - 1);

	if (!hi)
		return lo;
	return ((uint64_t)((1u << SUB_BITS) | lo) << (hi - 1)) +
	       ((1ull << (hi - 1)) - 1);
}

static void record(uint64_t ns)
{
	hist[bucket_of(ns)]++;
	touches++;
	if (ns > lat_max)
		lat_max = ns;
}

static uint64_t pct(unsigned int permille)
{
	uint64_t want = (touches * permille + 999) / 1000, seen = 0;
	unsigned int b;

	if (!touches)
		return 0;
	for (b = 0; b < NR_BUCKETS; b++) {
		seen += hist[b];
		if (seen >= want)
			return bucket_top(b) < lat_max ? bucket_top(b) : lat_max;
	}
	return lat_max;
}

static int parse_size(const char *s, size_t *out)
{
	char *end;
	unsigned long long v = strtoull(s, &end, 10);
	unsigned long long mul = 1ull << 20;

	if (end == s)
		return -1;
	switch (tolower((unsigned char)*end)) {
	case 'k':
		mul = 1ull << 10;
		end++;
		break;
	case 'm':
		end++;
		break;
	case 'g':
		mul = 1ull << 30;
		end++;
		break;
	default:
		break;
	}
	if (*end || !v)
		return -1;
	*out = (size_t)(v * mul);
	return 0;
}

static uint64_t vmstat(const char *key)
{
	char name[64];
	unsigned long long v;
	uint64_t out = 0;
	FILE *f = fopen("/proc/vmstat", "r");

	if (!f)
		return 0;
	while (fscanf(f, "%63s %llu", name, &v) == 2) {
		if (!strcmp(name, key)) {
			out = v;
			break;
		}
	}
	fclose(f);
	return out;
}

static long long read_ll(const char *path)
{
	long long v = -1;
	FILE *f = fopen(path, "r");

	if (!f)
		return -1;
	if (fscanf(f, "%lld", &v) != 1)
		v = -1;
	fclose(f);
	return v;
}

static char cg_dir[600];
static int cg_v1;
static long long sampled_peak = -1;

static void find_cgroup(void)
{
	char line[512];
	FILE *f = fopen("/proc/self/cgroup", "r");

	if (!f)
		return;
	while (!cg_dir[0] && fgets(line, sizeof(line), f)) {
		char *ctrl = strchr(line, ':'), *cg;

		if (!ctrl)
			continue;
		cg = strchr(ctrl + 1, ':');
		if (!cg)
			continue;
		*cg++ = 0;
		cg[strcspn(cg, "\n")] = 0;
		if (!strcmp(ctrl + 1, "")) {
			snprintf(cg_dir, sizeof(cg_dir), "/sys/fs/cgroup%s", cg);
		} else if (strstr(ctrl + 1, "memory")) {
			snprintf(cg_dir, sizeof(cg_dir), "/sys/fs/cgroup/memory%s", cg);
			cg_v1 = 1;
		}
	}
	fclose(f);
}

static long long cg_read(const char *name)
{
	char path[700];

	if (!cg_dir[0])
		return -1;
	snprintf(path, sizeof(path), "%s/%s", cg_dir, name);
	return read_ll(path);
}

/* Before memory.peak (v2, 5.19) the peak is the highest memory.current sampled. */
static void sample_peak(void)
{
	long long cur = cg_read(cg_v1 ? "memory.usage_in_bytes" : "memory.current");

	if (cur > sampled_peak)
		sampled_peak = cur;
}

static long long cgroup_peak(void)
{
	long long v = cg_read(cg_v1 ? "memory.max_usage_in_bytes" : "memory.peak");

	return v >= 0 ? v : sampled_peak;
}

static uint64_t xorshift(uint64_t *s)
{
	*s ^= *s << 13;
	*s ^= *s >> 7;
	*s ^= *s << 17;
	return *s;
}

static void touch(char *mem, size_t page)
{
	uint64_t t0 = nsec();

	sink += *(volatile uint64_t *)(mem + page * PAGE);
	record(nsec() - t0);
}

static uint64_t child_scan(char *mem, size_t pages)
{
	uint64_t t0 = nsec(), sum = 0;
	size_t i;

	for (i = 0; i < pages; i++)
		sum += *(volatile uint64_t *)(mem + i * PAGE);
	sink = sum;
	return nsec() - t0;
}

static void usage(const char *prog)
{
	fprintf(stderr,
		"usage: %s [-m size] [-h hot] [-M random|seq|forkscan] [-d seconds]\n"
		"\n"
		"Fill anonymous memory, then time every page touch. Run it in a memcg whose\n"
		"memory.max is below -m so the touches fault pages back in from swap.\n"
		"\n"
		"  -m    total memory, default 256 MiB. Examples: 512, 512k, 2g\n"
		"  -h    hot set at the start of the region, default all of it\n"
		"  -M    random: random pages of the hot set; seq: sweep all pages in order;\n"
		"        forkscan: the parent reads the hot set at random while a forked\n"
		"        child reads every page once in order\n"
		"  -d    seconds to run, default 10; forkscan also waits for the child\n",
		prog);
}

int main(int argc, char **argv)
{
	size_t bytes = 256ull << 20, hot = 0, pages, hot_pages, i;
	uint64_t in0, out0, deadline, rng = 0x2545f4914f6cdd1dull;
	uint64_t scan_ns = 0, next_sample;
	long long peak;
	enum mode mode = MODE_RANDOM;
	int seconds = 10, opt, scan_pipe[2] = { -1, -1 };
	pid_t child = -1;
	char *mem;

	while ((opt = getopt(argc, argv, "m:h:M:d:")) != -1) {
		switch (opt) {
		case 'm':
			if (parse_size(optarg, &bytes))
				goto bad;
			break;
		case 'h':
			if (parse_size(optarg, &hot))
				goto bad;
			break;
		case 'M':
			if (!strcmp(optarg, "random"))
				mode = MODE_RANDOM;
			else if (!strcmp(optarg, "seq"))
				mode = MODE_SEQ;
			else if (!strcmp(optarg, "forkscan"))
				mode = MODE_FORKSCAN;
			else
				goto bad;
			break;
		case 'd':
			seconds = atoi(optarg);
			if (seconds < 1)
				goto bad;
			break;
		default:
			goto bad;
		}
	}
	if (optind != argc)
		goto bad;
	pages = bytes / PAGE;
	if (!hot || hot > bytes)
		hot = bytes;
	hot_pages = hot / PAGE;
	if (!pages || !hot_pages)
		goto bad;

	mem = mmap(NULL, pages * PAGE, PROT_READ | PROT_WRITE,
		   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (mem == MAP_FAILED) {
		perror("mmap");
		return 1;
	}
	madvise(mem, pages * PAGE, MADV_NOHUGEPAGE);
	find_cgroup();
	for (i = 0; i < pages; i++) {
		*(uint64_t *)(mem + i * PAGE) = i + 1;
		if (!(i & 4095))
			sample_peak();
	}

	in0 = vmstat("pswpin");
	out0 = vmstat("pswpout");
	if (mode == MODE_FORKSCAN) {
		if (pipe(scan_pipe)) {
			perror("pipe");
			return 1;
		}
		child = fork();
		if (child < 0) {
			perror("fork");
			return 1;
		}
		if (!child) {
			uint64_t ns;

			close(scan_pipe[0]);
			ns = child_scan(mem, pages);
			if (write(scan_pipe[1], &ns, sizeof(ns)) != sizeof(ns))
				_exit(1);
			_exit(0);
		}
		close(scan_pipe[1]);
	}

	deadline = nsec() + (uint64_t)seconds * 1000000000ull;
	next_sample = 0;
	i = 0;
	for (;;) {
		uint64_t now;
		int b;

		for (b = 0; b < 256; b++) {
			if (mode == MODE_SEQ)
				touch(mem, i++ % pages);
			else
				touch(mem, xorshift(&rng) % hot_pages);
		}
		now = nsec();
		if (now >= next_sample) {
			sample_peak();
			next_sample = now + 100000000ull;
		}
		if (now < deadline)
			continue;
		if (child > 0) {
			int status;
			pid_t r = waitpid(child, &status, WNOHANG);

			if (r == 0)
				continue;
			if (r != child || !WIFEXITED(status) || WEXITSTATUS(status) ||
			    read(scan_pipe[0], &scan_ns, sizeof(scan_ns)) != sizeof(scan_ns)) {
				fprintf(stderr, "scan child failed\n");
				return 1;
			}
			close(scan_pipe[0]);
		}
		break;
	}

	printf("mode %s touches %llu p50 %llu p95 %llu p99 %llu p999 %llu max %llu",
	       mode == MODE_SEQ ? "seq" : mode == MODE_RANDOM ? "random" : "forkscan",
	       (unsigned long long)touches, (unsigned long long)pct(500),
	       (unsigned long long)pct(950), (unsigned long long)pct(990),
	       (unsigned long long)pct(999), (unsigned long long)lat_max);
	if (mode == MODE_FORKSCAN)
		printf(" scan_ms %llu", (unsigned long long)(scan_ns / 1000000));
	peak = cgroup_peak();
	printf(" peak_kb %lld pswpin %llu pswpout %llu\n", peak < 0 ? -1 : peak / 1024,
	       (unsigned long long)(vmstat("pswpin") - in0),
	       (unsigned long long)(vmstat("pswpout") - out0));
	return 0;
bad:
	usage(argv[0]);
	return 2;
}
