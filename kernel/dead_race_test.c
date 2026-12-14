// SPDX-License-Identifier: GPL-2.0
#define _GNU_SOURCE
#include "map.c"

#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <unistd.h>

static int failures;

static void expect(int cond, const char *what)
{
	if (cond)
		return;
	fprintf(stderr, "FAIL %s\n", what);
	failures++;
}

static void on_alarm(int sig)
{
	(void)sig;
	fprintf(stderr, "FAIL dead race timed out\n");
	_exit(2);
}

struct io_job {
	u32 base;
	u32 n;
	int cpu;
	int fail;
};

static void *io_thread(void *arg)
{
	struct io_job *job = arg;
	u32 i;

	rs_map_test_set_cpu(job->cpu);
	for (i = 0; i < job->n; i++) {
		struct rs_copies remote;
		u64 off = ((u64)job->base + i) << 12;

		if (rs_map_prepare_write(off, 4096, &remote)) {
			job->fail++;
			continue;
		}
		rs_map_finish_write(off, 0x3);
	}
	return NULL;
}

static void *flip_thread(void *arg)
{
	u32 i;

	(void)arg;
	for (i = 0; i < 200; i++) {
		rs_map_node_set_state(2, (i & 1) ? RS_NODE_SUSPECT : RS_NODE_UP);
		usleep(100);
	}
	rs_map_node_kill(2, NULL);
	return NULL;
}

static void check_dead_invariant(u16 dead, u32 slots)
{
	struct rs_map_stats st;
	u32 lost = 0, degraded = 0, slot;

	rs_map_stats(&st);
	for (slot = 0; slot < slots; slot++) {
		struct rs_copies remote;
		u64 off = (u64)slot << 12;
		int ret = rs_map_lookup_read(off, 4096, &remote);
		u32 c;

		if (ret == RS_MAP_ZERO)
			continue;
		if (ret == -EIO) {
			lost++;
			continue;
		}
		if (ret)
			continue;
		for (c = 0; c < RS_NR_COPIES; c++) {
			if (!(remote.mask & (1u << c)))
				continue;
			if (remote.r[c].node_id == dead)
				expect(0, "a dead node is still readable");
		}
		if (remote.mask && remote.mask != 0x3)
			degraded++;
		rs_map_finish(off);
	}
	expect(st.lost_slots == lost, "lost counter matches the scan");
	expect(st.degraded_slots == degraded, "degraded counter matches the scan");
}

static void test_kill_versus_commit(void)
{
	struct io_job jobs[2] = {
		{ .base = 0, .n = 32, .cpu = 0 },
		{ .base = 32, .n = 32, .cpu = 1 },
	};
	pthread_t io[2];
	struct rs_copies remote;
	int i;

	expect(rs_map_init(1) == 0, "init");
	expect(rs_map_set_protection(RS_PROT_REPLICA2) == 0, "replica2");
	expect(rs_map_node_add(1) == 0 && rs_map_node_add(2) == 0, "nodes");
	expect(rs_map_chunk_add(1, 0, 1, 0x100000000ULL, 1, 8) == 0, "node 1");
	expect(rs_map_chunk_add(2, 0, 1, 0x200000000ULL, 2, 8) == 0, "node 2");
	alarm(30);
	for (i = 0; i < 2; i++)
		expect(pthread_create(&io[i], NULL, io_thread, &jobs[i]) == 0, "io");
	usleep(1000);
	expect(rs_map_node_kill(2, NULL) == 0, "kill during commit");
	for (i = 0; i < 2; i++)
		expect(pthread_join(io[i], NULL) == 0, "join io");
	alarm(0);
	check_dead_invariant(2, 64);
	if (rs_map_prepare_write(200ull << 12, 4096, &remote) == 0) {
		u32 c;

		for (c = 0; c < RS_NR_COPIES; c++) {
			if (remote.mask & (1u << c))
				expect(remote.r[c].node_id != 2, "new io skips the dead node");
		}
		rs_map_finish_write(200ull << 12, remote.mask);
	}
	rs_map_exit();
}

static int range_stop;

static void *range_writer(void *arg)
{
	struct io_job *job = arg;
	u32 i;

	rs_map_test_set_cpu(job->cpu);
	for (i = 0; i < job->n; i++) {
		static const u8 ok[] = { 0x3, 0x1, 0x2 };
		struct rs_copies remote;
		u64 off = ((u64)job->base + (i % 4) * RS_MAX_SEGS) << 12;
		int ret = rs_map_prepare_write_range(off, RS_MAX_SEGS << 12, &remote);

		if (ret == -EBUSY)
			continue;
		if (ret) {
			job->fail++;
			continue;
		}
		rs_map_finish_write_range(off, RS_MAX_SEGS << 12,
					  (ok[i % 3] & remote.mask) ?: remote.mask);
	}
	return NULL;
}

static void *range_reader(void *arg)
{
	struct io_job *job = arg;

	rs_map_test_set_cpu(job->cpu);
	while (!__atomic_load_n(&range_stop, __ATOMIC_ACQUIRE)) {
		u32 r;

		for (r = 0; r < 8; r++) {
			struct rs_copies remote;
			u8 valid[RS_MAX_SEGS] = {};
			u32 zero = 0, p;
			u64 off = (u64)r * RS_MAX_SEGS << 12;
			int ret = rs_map_lookup_read_range(off, RS_MAX_SEGS << 12, &remote,
							   &zero, valid);

			if (ret)
				continue;
			for (p = 0; p < RS_MAX_SEGS; p++) {
				if (zero & (1u << p))
					continue;
				if (!(valid[p] & remote.mask))
					job->fail++;
			}
			rs_map_finish_range(off, RS_MAX_SEGS << 12, zero);
		}
	}
	return NULL;
}

/* Range commits with one-sided copies race a kill and range lookups. */
static void test_range_kill(void)
{
	struct io_job jobs[3] = {
		{ .base = 0, .n = 400, .cpu = 0 },
		{ .base = 4 * RS_MAX_SEGS, .n = 400, .cpu = 1 },
		{ .cpu = 0 },
	};
	pthread_t io[3];
	int i;

	expect(rs_map_init(1) == 0, "init");
	expect(rs_map_set_protection(RS_PROT_REPLICA2) == 0, "replica2");
	expect(rs_map_node_add(1) == 0 && rs_map_node_add(2) == 0, "nodes");
	expect(rs_map_chunk_add(1, 0, 1, 0x100000000ULL, 1, 8) == 0, "node 1");
	expect(rs_map_chunk_add(2, 0, 1, 0x200000000ULL, 2, 8) == 0, "node 2");
	range_stop = 0;
	alarm(30);
	expect(pthread_create(&io[2], NULL, range_reader, &jobs[2]) == 0, "reader");
	for (i = 0; i < 2; i++)
		expect(pthread_create(&io[i], NULL, range_writer, &jobs[i]) == 0, "writer");
	usleep(500);
	expect(rs_map_node_kill(2, NULL) == 0, "kill during range commit");
	for (i = 0; i < 2; i++)
		expect(pthread_join(io[i], NULL) == 0, "join writer");
	__atomic_store_n(&range_stop, 1, __ATOMIC_RELEASE);
	expect(pthread_join(io[2], NULL) == 0, "join reader");
	alarm(0);
	expect(!jobs[0].fail && !jobs[1].fail, "range writes placed");
	expect(!jobs[2].fail, "range lookups name a valid copy for every page");
	check_dead_invariant(2, 8 * RS_MAX_SEGS);
	rs_map_exit();
}

static void *update_thread(void *arg)
{
	u32 i;

	(void)arg;
	for (i = 0; i < 50; i++) {
		rs_map_chunk_update(2, 0, 1 + (i & 1), 0x200000000ULL + ((u64)i << 12),
				    20 + i);
		usleep(50);
	}
	rs_map_node_kill(2, NULL);
	return NULL;
}

static void test_update_versus_kill(void)
{
	struct io_job jobs[2] = {
		{ .base = 0, .n = 32, .cpu = 0 },
		{ .base = 32, .n = 32, .cpu = 1 },
	};
	pthread_t io[2], update;
	int i;

	expect(rs_map_init(1) == 0, "init");
	expect(rs_map_set_protection(RS_PROT_REPLICA2) == 0, "replica2");
	expect(rs_map_node_add(1) == 0 && rs_map_node_add(2) == 0, "nodes");
	expect(rs_map_chunk_add(1, 0, 1, 0x100000000ULL, 1, 8) == 0, "node 1");
	expect(rs_map_chunk_add(2, 0, 1, 0x200000000ULL, 2, 8) == 0, "node 2");
	alarm(30);
	for (i = 0; i < 2; i++)
		expect(pthread_create(&io[i], NULL, io_thread, &jobs[i]) == 0, "io");
	expect(pthread_create(&update, NULL, update_thread, NULL) == 0, "update");
	for (i = 0; i < 2; i++)
		expect(pthread_join(io[i], NULL) == 0, "join io");
	expect(pthread_join(update, NULL) == 0, "join update");
	alarm(0);
	expect(rs_map_node_state(2) == RS_NODE_DEAD, "update ended dead");
	check_dead_invariant(2, 64);
	rs_map_exit();
}

static void test_flip_versus_place(void)
{
	struct io_job job = { .base = 0, .n = 16, .cpu = 0 };
	pthread_t io, flip;
	struct rs_copies remote;

	expect(rs_map_init(1) == 0, "init");
	expect(rs_map_set_protection(RS_PROT_REPLICA2) == 0, "replica2");
	expect(rs_map_node_add(1) == 0 && rs_map_node_add(2) == 0, "nodes");
	expect(rs_map_chunk_add(1, 0, 1, 0x100000000ULL, 1, 4) == 0, "node 1");
	expect(rs_map_chunk_add(2, 0, 1, 0x200000000ULL, 2, 4) == 0, "node 2");
	alarm(30);
	expect(pthread_create(&io, NULL, io_thread, &job) == 0, "io");
	expect(pthread_create(&flip, NULL, flip_thread, NULL) == 0, "flip");
	expect(pthread_join(io, NULL) == 0, "join io");
	expect(pthread_join(flip, NULL) == 0, "join flip");
	alarm(0);
	expect(rs_map_node_state(2) == RS_NODE_DEAD, "flip ended dead");
	check_dead_invariant(2, 64);
	if (rs_map_prepare_write(100ull << 12, 4096, &remote) == 0) {
		u32 c;

		for (c = 0; c < RS_NR_COPIES; c++) {
			if (remote.mask & (1u << c))
				expect(remote.r[c].node_id != 2, "placement skipped dead");
		}
		rs_map_finish_write(100ull << 12, remote.mask);
	}
	rs_map_exit();
}

static int rebuild_stop;

static void *rebuild_thread(void *arg)
{
	struct rs_rebuild_job job;
	u32 cursor = 0, n = 0;

	(void)arg;
	while (!__atomic_load_n(&rebuild_stop, __ATOMIC_RELAXED)) {
		if (rs_map_rebuild_next(&cursor, &job)) {
			usleep(10);
			continue;
		}
		/* Every fourth copy fails, as a dropped target QP would. */
		rs_map_rebuild_done(&job, (++n & 3) != 0);
	}
	return NULL;
}

static void *short_writer(void *arg)
{
	struct io_job *job = arg;
	u32 i, round;

	rs_map_test_set_cpu(job->cpu);
	for (round = 0; round < 40; round++) {
		for (i = 0; i < job->n; i++) {
			struct rs_copies remote;
			u64 off = ((u64)job->base + i) << 12;
			int ret = rs_map_prepare_write(off, 4096, &remote);

			if (ret == -EBUSY)
				continue;
			if (ret) {
				job->fail++;
				continue;
			}
			rs_map_finish_write(off, ((round + i) & 1) ? remote.mask : 0x1);
		}
		if ((round & 7) == 7)
			rs_map_discard((u64)job->base << 12, 4096);
	}
	return NULL;
}

static void test_rebuild_versus_io(void)
{
	struct io_job jobs[2] = {
		{ .base = 0, .n = 32, .cpu = 0 },
		{ .base = 32, .n = 32, .cpu = 1 },
	};
	pthread_t io[2], rebuild;
	struct rs_rebuild_job job;
	struct rs_map_stats st;
	u32 cursor = 0, spins = 0;
	int i;

	expect(rs_map_init(1) == 0, "init");
	expect(rs_map_set_protection(RS_PROT_REPLICA2) == 0, "replica2");
	expect(rs_map_node_add(1) == 0 && rs_map_node_add(2) == 0 && rs_map_node_add(3) == 0,
	       "nodes");
	expect(rs_map_chunk_add(1, 0, 1, 0x100000000ULL, 1, 8) == 0, "node 1");
	expect(rs_map_chunk_add(2, 0, 1, 0x200000000ULL, 2, 8) == 0, "node 2");
	expect(rs_map_chunk_add(3, 0, 1, 0x300000000ULL, 3, 8) == 0, "node 3");
	alarm(30);
	__atomic_store_n(&rebuild_stop, 0, __ATOMIC_RELAXED);
	expect(pthread_create(&rebuild, NULL, rebuild_thread, NULL) == 0, "rebuild");
	for (i = 0; i < 2; i++)
		expect(pthread_create(&io[i], NULL, short_writer, &jobs[i]) == 0, "io");
	usleep(2000);
	expect(rs_map_node_kill(2, NULL) == 0, "kill during rebuild");
	for (i = 0; i < 2; i++)
		expect(pthread_join(io[i], NULL) == 0, "join io");
	__atomic_store_n(&rebuild_stop, 1, __ATOMIC_RELAXED);
	expect(pthread_join(rebuild, NULL) == 0, "join rebuild");
	expect(jobs[0].fail == 0 && jobs[1].fail == 0, "writes kept placing");
	check_dead_invariant(2, 64);
	while (spins++ < 10000) {
		int ret = rs_map_rebuild_next(&cursor, &job);

		if (ret == 0) {
			rs_map_rebuild_done(&job, true);
			continue;
		}
		rs_map_stats(&st);
		if (ret == -ENOENT && st.degraded_slots == 0)
			break;
	}
	alarm(0);
	rs_map_stats(&st);
	expect(st.degraded_slots == 0, "two live nodes rebuild every short page");
	check_dead_invariant(2, 64);
	rs_map_exit();
}

int main(void)
{
	if (signal(SIGALRM, on_alarm) == SIG_ERR)
		return 2;
	test_kill_versus_commit();
	test_flip_versus_place();
	test_update_versus_kill();
	test_rebuild_versus_io();
	test_range_kill();
	if (failures) {
		fprintf(stderr, "%d failures\n", failures);
		return 1;
	}
	printf("dead race ok\n");
	return 0;
}
