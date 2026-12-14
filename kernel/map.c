// SPDX-License-Identifier: GPL-2.0
#ifdef RS_MAP_TEST
#include "map_user.h"
#else
#define pr_fmt(fmt) "RoSwap: " fmt
#include <linux/errno.h>
#include <linux/kernel.h>
#include <linux/list.h>
#include <linux/mm.h>
#include <linux/percpu.h>
#include <linux/percpu_counter.h>
#include <linux/random.h>
#include <linux/rcupdate.h>
#include <linux/slab.h>
#include <linux/smp.h>
#include <linux/spinlock.h>
#include <linux/xarray.h>

#endif

#include "map.h"

#define RS_PAGE_SHIFT		12
#define RS_PAGE_SIZE		(1u << RS_PAGE_SHIFT)
#define RS_EXTENT_SHIFT		20
#define RS_EXTENT_PAGES		(1u << (RS_EXTENT_SHIFT - RS_PAGE_SHIFT))
#define RS_LOC_NONE		0xffffffffu
#define RS_CPU_RESERVE		8
#define RS_EXT_LOCKS		4096
#define RS_DISCARD_STACK	64

struct rs_chunk_key {
	struct rcu_head rcu;
	u32 epoch;
	u32 gen;
	u32 rkey;
	u64 base;
};

struct rs_node {
	u16 id;
	u32 weight;
	u32 rtt_us;
	u32 health;
	atomic_t free_ext;
	spinlock_t lock;
	struct list_head free_chunks;
	struct xarray by_local;
};

struct rs_chunk {
	u16 node_id;
	u32 local_gid;
	u32 global_gid;
	u32 nr_ext;
	atomic_t free_ext;
	unsigned long *bm;
	bool retired;
	struct rs_chunk_key __rcu *key;
	struct list_head free_link;
	struct rs_node *node;
};

struct rs_extent {
	u32 loc0;
	u32 loc1;
	atomic_t used;
	/* Written under the extent lock. Set means a page may be short. */
	u8 short_hint;
};

struct rs_reserve {
	spinlock_t lock;
	u32 loc[RS_CPU_RESERVE];
	u8 n;
};

struct rs_map {
	u64 nr_slots;
	u32 nr_extents;
	struct percpu_counter used_slots;
	struct percpu_counter degraded_slots;
	struct percpu_counter lost_slots;
	spinlock_t prot_lock;
	u8 prot;
	u8 frozen;
	u8 importing;
	u8 resizing;
#ifdef RS_MAP_TEST
	unsigned long long dirty;
#else
	atomic64_t dirty;
#endif
	int binding;
	bool counters;
	u8 *sstate;
	struct rs_extent *extents;
	struct xarray chunks;
	struct xarray nodes;
};

#define RS_S_SHORT		0x80

static void rs_map_touch(struct rs_map *m)
{
	if (!m)
		return;
#ifdef RS_MAP_TEST
	__atomic_add_fetch(&m->dirty, 1, __ATOMIC_RELAXED);
#else
	atomic64_inc(&m->dirty);
#endif
}

void rs_hb_step(u32 state, u32 misses, u64 prev_tick, u64 tick, u64 expect_boot,
		u64 boot, bool completed, u32 miss_limit, struct rs_hb_view *out)
{
	if (!out)
		return;
	if (!miss_limit)
		miss_limit = RS_HB_MISS_LIMIT;
	out->boot_changed = false;
	out->tick = prev_tick;
	out->state = state;
	out->misses = misses;
	if (!completed) {
		out->misses = misses + 1;
		if (out->misses >= miss_limit)
			out->state = RS_NODE_SUSPECT;
		return;
	}
	if (expect_boot && boot != expect_boot) {
		out->boot_changed = true;
		out->state = RS_NODE_SUSPECT;
		out->misses = 0;
		out->tick = tick;
		return;
	}
	if (prev_tick) {
		if (tick == prev_tick) {
			out->misses = misses + 1;
			if (out->misses >= miss_limit)
				out->state = RS_NODE_SUSPECT;
			return;
		}
		/* A small forward delta across u64 wrap is a live counter.
		 * Anything else below prev_tick is a reboot, not a stall.
		 */
		if (tick < prev_tick &&
		    !(prev_tick > ~RS_HB_TICK_JUMP && tick <= RS_HB_TICK_JUMP)) {
			out->boot_changed = true;
			out->state = RS_NODE_SUSPECT;
			out->misses = 0;
			out->tick = tick;
			return;
		}
	}
	out->state = RS_NODE_UP;
	out->misses = 0;
	out->tick = tick;
}

u32 rs_copy_note(u32 word, u32 which, bool success)
{
	u32 arrived;

	if (which >= RS_NR_COPIES)
		return word;
	arrived = 1u << which;
	if (word & arrived)
		return word;
	word |= arrived;
	if (success)
		word |= arrived << 4;
	return word;
}

bool rs_copy_settled(u32 word, u8 sent_mask)
{
	sent_mask &= (u8)((1u << RS_NR_COPIES) - 1);
	return ((u8)word & sent_mask) == sent_mask;
}

u8 rs_copy_ok(u32 word)
{
	return (u8)((word >> 4) & ((1u << RS_NR_COPIES) - 1));
}

u32 rs_copy_mark_sent(u32 word, u32 which)
{
	if (which >= RS_NR_COPIES)
		return word;
	return word | (1u << (which + RS_COPY_SENT_SHIFT));
}

u8 rs_copy_sent_mask(u32 word)
{
	return (u8)((word >> RS_COPY_SENT_SHIFT) & ((1u << RS_NR_COPIES) - 1));
}

bool rs_hedge_should_post(u32 word, u32 which, bool overdue)
{
	u8 sent;

	if (!overdue || which >= RS_NR_COPIES || (word & RS_COPY_FINISH))
		return false;
	sent = rs_copy_sent_mask(word);
	if (!sent || (sent & (1u << which)) || (word & sent) == sent)
		return false;
	return true;
}

int rs_copy_flush_which(u32 word)
{
	u8 sent = rs_copy_sent_mask(word);
	u8 pending = sent & (u8)~(word & ((1u << RS_NR_COPIES) - 1));
	u32 i;

	if (!rs_copy_ok(word) || !pending)
		return -1;
	for (i = 0; i < RS_NR_COPIES; i++) {
		if (pending & (1u << i))
			return (int)i;
	}
	return -1;
}

bool rs_copy_claim_finish(u32 word, u32 *out)
{
	u8 sent = rs_copy_sent_mask(word);

	if (!out || !sent || (word & RS_COPY_FINISH))
		return false;
	if ((word & sent) != sent)
		return false;
	*out = word | RS_COPY_FINISH;
	return true;
}

int rs_read_arrive(u32 word, u32 which, bool success, u32 *out)
{
	u32 next;
	u8 old_ok;
	u8 sent;

	if (!out)
		return RS_ACT_WAIT;
	if (which >= RS_NR_COPIES || (word & RS_COPY_FINISH)) {
		*out = word;
		return RS_ACT_WAIT;
	}
	old_ok = rs_copy_ok(word);
	next = rs_copy_note(word, which, success);
	if (next == word) {
		*out = word;
		return RS_ACT_WAIT;
	}
	if (success && !old_ok) {
		*out = next | RS_COPY_FINISH;
		return RS_ACT_PUBLISH;
	}
	sent = rs_copy_sent_mask(next);
	if (sent && !rs_copy_ok(next) && rs_copy_settled(next, sent)) {
		*out = next | RS_COPY_FINISH;
		return RS_ACT_FAIL;
	}
	*out = next;
	return RS_ACT_WAIT;
}

static struct rs_map *rs_map;
static spinlock_t rs_ext_locks[RS_EXT_LOCKS];
static bool rs_ext_locks_ready;
static bool rs_reserve_ready;

#ifdef RS_MAP_TEST
#define RS_TEST_CPUS		4

static struct rs_reserve rs_reserves[RS_TEST_CPUS];
static __thread int rs_test_cpu;
static u32 (*rs_random_fn)(void);

void rs_map_set_random(u32 (*fn)(void))
{
	rs_random_fn = fn;
}

void rs_map_test_set_cpu(int cpu)
{
	if (cpu >= 0 && cpu < RS_TEST_CPUS)
		rs_test_cpu = cpu;
}

static struct rs_reserve *rs_reserve_pin(void)
{
	return &rs_reserves[rs_test_cpu];
}

static void rs_reserve_unpin(void)
{
}

static int rs_reserve_me(void)
{
	return rs_test_cpu;
}

static int rs_reserve_nr(void)
{
	return RS_TEST_CPUS;
}

static struct rs_reserve *rs_reserve_at(int i)
{
	return &rs_reserves[i];
}

static u32 rs_random(void)
{
	if (rs_random_fn)
		return rs_random_fn();
	return (u32)rand();
}
#else
static DEFINE_PER_CPU(struct rs_reserve, rs_reserve);

static void rs_reserve_unpin(void)
{
	put_cpu();
}

static int rs_reserve_me(void)
{
	return smp_processor_id();
}

static int rs_reserve_nr(void)
{
	return nr_cpu_ids;
}

static struct rs_reserve *rs_reserve_at(int cpu)
{
	return per_cpu_ptr(&rs_reserve, cpu);
}

static u32 rs_random(void)
{
	return get_random_u32();
}
#endif

static struct rs_reserve *rs_reserve_pin_cpu(void)
{
#ifdef RS_MAP_TEST
	return rs_reserve_pin();
#else
	get_cpu();
	return this_cpu_ptr(&rs_reserve);
#endif
}

static void rs_locks_once(void)
{
	int i;

	if (!rs_ext_locks_ready) {
		for (i = 0; i < RS_EXT_LOCKS; i++)
			spin_lock_init(&rs_ext_locks[i]);
		rs_ext_locks_ready = true;
	}
	if (rs_reserve_ready)
		return;
#ifdef RS_MAP_TEST
	for (i = 0; i < RS_TEST_CPUS; i++)
		spin_lock_init(&rs_reserves[i].lock);
#else
	for_each_possible_cpu(i)
		spin_lock_init(&per_cpu(rs_reserve, i).lock);
#endif
	rs_reserve_ready = true;
}

static void rs_reserve_reset(void)
{
	int i;

	rs_locks_once();
#ifdef RS_MAP_TEST
	for (i = 0; i < RS_TEST_CPUS; i++)
		rs_reserves[i].n = 0;
	rs_test_cpu = 0;
#else
	for_each_possible_cpu(i)
		per_cpu(rs_reserve, i).n = 0;
#endif
}

/* Caller holds rcu_read_lock(); locs of retired chunks are not capacity. */
static u32 rs_reserve_held(struct rs_map *m)
{
	unsigned long flags;
	u32 n = 0;
	int i, j;

	for (i = 0; i < rs_reserve_nr(); i++) {
		struct rs_reserve *r = rs_reserve_at(i);

		spin_lock_irqsave(&r->lock, flags);
		for (j = 0; j < r->n; j++) {
			struct rs_chunk *c;

			c = xa_load(&m->chunks, r->loc[j] >> RS_EXT_IDX_BITS);
			if (c && !c->retired)
				n++;
		}
		spin_unlock_irqrestore(&r->lock, flags);
	}
	return n;
}

static bool rs_bit(const unsigned long *bm, u32 i)
{
	return (bm[i / BITS_PER_LONG] >> (i % BITS_PER_LONG)) & 1UL;
}

static void rs_bit_set(unsigned long *bm, u32 i)
{
	bm[i / BITS_PER_LONG] |= 1UL << (i % BITS_PER_LONG);
}

static void rs_bit_clear(unsigned long *bm, u32 i)
{
	bm[i / BITS_PER_LONG] &= ~(1UL << (i % BITS_PER_LONG));
}

static u32 rs_score(const struct rs_node *n)
{
	u32 rtt = n->rtt_us ? n->rtt_us : 1;
	u32 free_ext = (u32)atomic_read(&n->free_ext);

	return free_ext * n->weight / rtt;
}

static bool rs_node_open(const struct rs_node *n, u16 exclude, bool use_exclude,
			 bool allow_suspect)
{
	u32 health;

	if (atomic_read(&n->free_ext) <= 0)
		return false;
	if (use_exclude && n->id == exclude)
		return false;
	health = READ_ONCE(n->health);
	if (health == RS_NODE_DEAD)
		return false;
	if (health == RS_NODE_SUSPECT && !allow_suspect)
		return false;
	return true;
}

static struct rs_node *rs_node_nth(struct rs_map *m, u16 exclude, bool use_exclude,
				   bool allow_suspect, u32 nth)
{
	struct rs_node *n;
	unsigned long idx = 0;
	u32 seen = 0;

	n = xa_find(&m->nodes, &idx, ULONG_MAX, XA_PRESENT);
	while (n) {
		if (rs_node_open(n, exclude, use_exclude, allow_suspect)) {
			if (seen == nth)
				return n;
			seen++;
		}
		n = xa_find_after(&m->nodes, &idx, ULONG_MAX, XA_PRESENT);
	}
	return NULL;
}

static struct rs_node *rs_pick_node_kind(struct rs_map *m, u16 exclude,
					 bool use_exclude, bool allow_suspect)
{
	struct rs_node *a_node, *b_node;
	u32 nr = 0;
	u32 a, b;
	unsigned long idx = 0;
	struct rs_node *n;

	rcu_read_lock();
	n = xa_find(&m->nodes, &idx, ULONG_MAX, XA_PRESENT);
	while (n) {
		if (rs_node_open(n, exclude, use_exclude, allow_suspect))
			nr++;
		n = xa_find_after(&m->nodes, &idx, ULONG_MAX, XA_PRESENT);
	}
	if (!nr) {
		rcu_read_unlock();
		return NULL;
	}
	if (nr == 1) {
		a_node = rs_node_nth(m, exclude, use_exclude, allow_suspect, 0);
		rcu_read_unlock();
		return a_node;
	}
	a = rs_random() % nr;
	b = rs_random() % nr;
	a_node = rs_node_nth(m, exclude, use_exclude, allow_suspect, a);
	b_node = rs_node_nth(m, exclude, use_exclude, allow_suspect, b);
	rcu_read_unlock();
	if (!a_node)
		return b_node;
	if (!b_node)
		return a_node;
	if (use_exclude)
		return rs_score(b_node) > rs_score(a_node) ? b_node : a_node;
	return rs_score(a_node) >= rs_score(b_node) ? a_node : b_node;
}

static int rs_claim(struct rs_node *node, u32 *loc)
{
	struct rs_chunk *c;
	unsigned long flags;
	int ret = -ENOSPC;

	spin_lock_irqsave(&node->lock, flags);
	list_for_each_entry(c, &node->free_chunks, free_link) {
		u32 ext;

		if (c->retired)
			continue;

		for (ext = 0; ext < c->nr_ext; ext++) {
			if (!(ext % BITS_PER_LONG) &&
			    c->bm[ext / BITS_PER_LONG] == ~0UL) {
				ext += BITS_PER_LONG - 1;
				continue;
			}
			if (rs_bit(c->bm, ext))
				continue;
			rs_bit_set(c->bm, ext);
			if (atomic_dec_return(&c->free_ext) == 0)
				list_del(&c->free_link);
			atomic_dec(&node->free_ext);
			*loc = (c->global_gid << RS_EXT_IDX_BITS) | ext;
			ret = 0;
			goto out;
		}
	}
out:
	spin_unlock_irqrestore(&node->lock, flags);
	return ret;
}

static u16 rs_loc_node(struct rs_map *m, u32 loc)
{
	struct rs_chunk *c;
	u16 id;

	rcu_read_lock();
	c = xa_load(&m->chunks, loc >> RS_EXT_IDX_BITS);
	id = c ? c->node_id : (u16)RS_MAX_NODES;
	rcu_read_unlock();
	return id;
}

static u32 rs_loc_health(struct rs_map *m, u32 loc)
{
	struct rs_chunk *c;
	u32 health = RS_NODE_DEAD;

	if (loc == RS_LOC_NONE)
		return RS_NODE_DEAD;
	rcu_read_lock();
	c = xa_load(&m->chunks, loc >> RS_EXT_IDX_BITS);
	if (c && c->node)
		health = READ_ONCE(c->node->health);
	rcu_read_unlock();
	return health;
}

static void rs_release_bitmap(struct rs_map *m, u32 loc)
{
	struct rs_chunk *c;
	struct rs_node *node;
	unsigned long flags;
	u32 gid = loc >> RS_EXT_IDX_BITS;
	u32 ext = loc & (RS_MAX_EXT_PER_CHUNK - 1);
	int was;

	rcu_read_lock();
	c = xa_load(&m->chunks, gid);
	rcu_read_unlock();
	if (!c || ext >= c->nr_ext)
		return;
	node = c->node;
	spin_lock_irqsave(&node->lock, flags);
	if (rs_bit(c->bm, ext)) {
		rs_bit_clear(c->bm, ext);
		was = atomic_read(&c->free_ext);
		atomic_inc(&c->free_ext);
		if (!was)
			list_add_tail(&c->free_link, &node->free_chunks);
		atomic_inc(&node->free_ext);
	}
	spin_unlock_irqrestore(&node->lock, flags);
}

static void rs_release_loc(struct rs_map *m, u32 loc)
{
	struct rs_reserve *r = rs_reserve_pin_cpu();
	unsigned long flags;

	spin_lock_irqsave(&r->lock, flags);
	if (r->n < RS_CPU_RESERVE) {
		r->loc[r->n++] = loc;
		spin_unlock_irqrestore(&r->lock, flags);
		rs_reserve_unpin();
		return;
	}
	spin_unlock_irqrestore(&r->lock, flags);
	rs_reserve_unpin();
	rs_release_bitmap(m, loc);
}

static int rs_steal_loc(struct rs_map *m, u16 exclude, u32 *loc, bool up_only)
{
	int me = rs_reserve_me();
	int i;

	for (i = 0; i < rs_reserve_nr(); i++) {
		struct rs_reserve *other;
		unsigned long flags;
		u32 stolen;
		u8 j;

		if (i == me)
			continue;
		other = rs_reserve_at(i);
		if (!spin_trylock_irqsave(&other->lock, flags))
			continue;
		stolen = RS_LOC_NONE;
		for (j = 0; j < other->n; j++) {
			if (up_only) {
				if (rs_loc_health(m, other->loc[j]) != RS_NODE_UP)
					continue;
			} else if (rs_loc_health(m, other->loc[j]) == RS_NODE_DEAD) {
				continue;
			}
			if (exclude != RS_MAX_NODES &&
			    rs_loc_node(m, other->loc[j]) == exclude)
				continue;
			stolen = other->loc[j];
			other->loc[j] = other->loc[--other->n];
			break;
		}
		spin_unlock_irqrestore(&other->lock, flags);
		if (stolen != RS_LOC_NONE) {
			*loc = stolen;
			return 0;
		}
	}
	return -ENOSPC;
}

static int rs_pop_loc(struct rs_map *m, u32 *loc)
{
	struct rs_reserve *r = rs_reserve_pin_cpu();
	unsigned long flags;
	u32 tmp[RS_CPU_RESERVE];
	u32 extra[RS_CPU_RESERVE];
	int n = 0, extra_n = 0, i;
	int ret = -ENOSPC;

	spin_lock_irqsave(&r->lock, flags);
	i = (int)r->n;
	while (i-- > 0) {
		u32 st = rs_loc_health(m, r->loc[i]);
		u32 dropped;

		if (st == RS_NODE_DEAD) {
			dropped = r->loc[i];
			r->loc[i] = r->loc[--r->n];
			spin_unlock_irqrestore(&r->lock, flags);
			rs_release_bitmap(m, dropped);
			spin_lock_irqsave(&r->lock, flags);
			i = (int)r->n;
			continue;
		}
		if (st != RS_NODE_UP)
			continue;
		*loc = r->loc[i];
		r->loc[i] = r->loc[--r->n];
		spin_unlock_irqrestore(&r->lock, flags);
		rs_reserve_unpin();
		return 0;
	}
	spin_unlock_irqrestore(&r->lock, flags);

	/* Fill from healthy nodes only. A SUSPECT node is a second pass,
	 * so the LIFO pop cannot hand it out while a healthy extent remains.
	 */
	for (i = 0; i < 2 && !n; i++) {
		int slot;

		for (slot = 0; slot < RS_CPU_RESERVE; slot++) {
			struct rs_node *node = rs_pick_node_kind(m, 0, false, i == 1);
			u32 one;

			if (!node || rs_claim(node, &one))
				break;
			tmp[n++] = one;
		}
	}
	if (!n) {
		ret = rs_steal_loc(m, RS_MAX_NODES, loc, false);
		if (!ret) {
			rs_reserve_unpin();
			return 0;
		}
		spin_lock_irqsave(&r->lock, flags);
		for (i = 0; i < (int)r->n; i++) {
			if (rs_loc_health(m, r->loc[i]) == RS_NODE_DEAD)
				continue;
			*loc = r->loc[i];
			r->loc[i] = r->loc[--r->n];
			spin_unlock_irqrestore(&r->lock, flags);
			rs_reserve_unpin();
			return 0;
		}
		spin_unlock_irqrestore(&r->lock, flags);
		rs_reserve_unpin();
		return ret;
	}
	spin_lock_irqsave(&r->lock, flags);
	for (i = 0; i < n; i++) {
		if (r->n < RS_CPU_RESERVE)
			r->loc[r->n++] = tmp[i];
		else
			extra[extra_n++] = tmp[i];
	}
	if (r->n) {
		*loc = r->loc[--r->n];
		ret = 0;
	}
	spin_unlock_irqrestore(&r->lock, flags);
	rs_reserve_unpin();
	for (i = 0; i < extra_n; i++)
		rs_release_bitmap(m, extra[i]);
	return ret;
}

static int rs_claim_other(struct rs_map *m, u16 exclude, u32 *loc)
{
	struct rs_node *node = rs_pick_node_kind(m, exclude, true, false);

	if (!node)
		return -ENOSPC;
	return rs_claim(node, loc);
}

static int rs_take_other(struct rs_map *m, u16 exclude, u32 *loc)
{
	struct rs_reserve *r = rs_reserve_pin_cpu();
	unsigned long flags;
	u8 i;
	int ret;

	spin_lock_irqsave(&r->lock, flags);
	for (i = 0; i < r->n; i++) {
		if (rs_loc_node(m, r->loc[i]) == exclude)
			continue;
		if (rs_loc_health(m, r->loc[i]) != RS_NODE_UP)
			continue;
		*loc = r->loc[i];
		r->loc[i] = r->loc[--r->n];
		spin_unlock_irqrestore(&r->lock, flags);
		rs_reserve_unpin();
		return 0;
	}
	spin_unlock_irqrestore(&r->lock, flags);
	ret = rs_claim_other(m, exclude, loc);
	if (ret)
		ret = rs_steal_loc(m, exclude, loc, true);
	rs_reserve_unpin();
	return ret;
}

static int rs_take_live(struct rs_map *m, u32 *loc, u16 exclude, bool second)
{
	int tries;

	for (tries = 0; tries < 16; tries++) {
		int ret = second ? rs_take_other(m, exclude, loc) :
				   rs_pop_loc(m, loc);

		if (ret)
			return ret;
		if (rs_loc_health(m, *loc) != RS_NODE_DEAD)
			return 0;
		rs_release_bitmap(m, *loc);
	}
	return -ENOSPC;
}

static int rs_bind_extent(struct rs_map *m, struct rs_extent *ext, u8 prot)
{
	u32 loc;
	u16 node;
	int ret;

	if (READ_ONCE(ext->loc0) == RS_LOC_NONE) {
		ret = rs_take_live(m, &loc, 0, false);
		if (ret)
			return ret;
		if (cmpxchg(&ext->loc0, RS_LOC_NONE, loc) != RS_LOC_NONE)
			rs_release_loc(m, loc);
	}
	if (prot != RS_PROT_REPLICA2 || READ_ONCE(ext->loc1) != RS_LOC_NONE)
		return 0;
	node = rs_loc_node(m, READ_ONCE(ext->loc0));
	if (rs_take_live(m, &loc, node, true))
		return 0;
	if (cmpxchg(&ext->loc1, RS_LOC_NONE, loc) != RS_LOC_NONE)
		rs_release_loc(m, loc);
	return 0;
}

static int rs_slot(struct rs_map *m, u64 off, u32 len, u32 *slot)
{
	u64 end, idx;

	if (!len || (off & (RS_PAGE_SIZE - 1)) || (len & (RS_PAGE_SIZE - 1)))
		return -EINVAL;
	idx = off >> RS_PAGE_SHIFT;
	if (idx > U32_MAX)
		return -EINVAL;
	end = off + (u64)len;
	if (end < off || end > m->nr_slots * RS_PAGE_SIZE)
		return -EINVAL;
	*slot = (u32)idx;
	return 0;
}

static int rs_fill(struct rs_map *m, u32 loc, u32 slot, struct rs_remote *out)
{
	u32 gid = loc >> RS_EXT_IDX_BITS;
	u32 ext = loc & (RS_MAX_EXT_PER_CHUNK - 1);
	u32 pg = slot & (RS_EXTENT_PAGES - 1);
	struct rs_chunk *c;
	struct rs_chunk_key *key;
	u64 base;
	u32 rkey, gen;
	u16 node_id;

	rcu_read_lock();
	c = xa_load(&m->chunks, gid);
	if (!c || ext >= c->nr_ext) {
		rcu_read_unlock();
		return -EIO;
	}
	key = rcu_dereference(c->key);
	if (!key) {
		rcu_read_unlock();
		return -EIO;
	}
	node_id = c->node_id;
	gen = key->gen;
	rkey = key->rkey;
	base = key->base;
	rcu_read_unlock();
	out->node_id = node_id;
	out->gid = gid;
	out->gen = gen;
	out->rkey = rkey;
	out->addr = base + ((u64)ext << RS_EXTENT_SHIFT) + ((u64)pg << RS_PAGE_SHIFT);
	return 0;
}

static u8 rs_bound_mask(const struct rs_extent *ext)
{
	u8 bound = 0;

	if (READ_ONCE(ext->loc0) != RS_LOC_NONE)
		bound |= RS_S_C0;
	if (READ_ONCE(ext->loc1) != RS_LOC_NONE)
		bound |= RS_S_C1;
	return bound;
}

static u8 rs_wanted_mask(const struct rs_map *m, u8 bound)
{
	if (READ_ONCE(m->prot) == RS_PROT_REPLICA2)
		return RS_S_C0 | RS_S_C1;
	return bound & RS_S_C0;
}

static int rs_emit_copies(struct rs_map *m, struct rs_extent *ext, u32 slot,
			  u8 bits, struct rs_copies *out)
{
	u32 locs[RS_NR_COPIES];
	u32 i;
	u8 mask = 0;

	locs[0] = READ_ONCE(ext->loc0);
	locs[1] = READ_ONCE(ext->loc1);
	memset(out, 0, sizeof(*out));
	for (i = 0; i < RS_NR_COPIES; i++) {
		if (!(bits & (1u << i)) || locs[i] == RS_LOC_NONE)
			continue;
		if (rs_fill(m, locs[i], slot, &out->r[i]))
			return -EIO;
		mask |= (u8)(1u << i);
	}
	out->mask = mask;
	return 0;
}

static void rs_unbind_extent(struct rs_map *m, struct rs_extent *ext)
{
	u32 loc0 = READ_ONCE(ext->loc0);
	u32 loc1 = READ_ONCE(ext->loc1);

	WRITE_ONCE(ext->loc0, RS_LOC_NONE);
	WRITE_ONCE(ext->loc1, RS_LOC_NONE);
	if (loc0 != RS_LOC_NONE)
		rs_release_loc(m, loc0);
	if (loc1 != RS_LOC_NONE)
		rs_release_loc(m, loc1);
}

/* Undo a successful rs_activate_locked; @prev is the state it replaced. */
static void rs_deactivate_locked(struct rs_map *m, u32 slot, u8 prev)
{
	struct rs_extent *ext = &m->extents[slot >> (RS_EXTENT_SHIFT - RS_PAGE_SHIFT)];

	WRITE_ONCE(m->sstate[slot], prev);
	if (prev & RS_S_USED)
		return;
	percpu_counter_dec(&m->used_slots);
	if (atomic_dec_return(&ext->used) == 0)
		rs_unbind_extent(m, ext);
}

static int rs_activate_locked(struct rs_map *m, u32 slot, struct rs_copies *out,
			      u8 *prev)
{
	u32 ext_i = slot >> (RS_EXTENT_SHIFT - RS_PAGE_SHIFT);
	struct rs_extent *ext = &m->extents[ext_i];
	unsigned long flags;
	u8 state, neu, prot;
	int ret;

	if (READ_ONCE(m->importing) || READ_ONCE(m->resizing))
		return -EBUSY;
	state = READ_ONCE(m->sstate[slot]);
	for (;;) {
		if (state & RS_S_BUSY)
			return -EBUSY;
		/* LOST stays until finish_write so it can settle the counter. */
		neu = (state & (RS_S_C0 | RS_S_C1 | RS_S_SHORT | RS_S_USED |
				RS_S_LOST)) | RS_S_USED | RS_S_BUSY;
		if (cmpxchg(&m->sstate[slot], state, neu) == state)
			break;
		state = READ_ONCE(m->sstate[slot]);
	}
	if (!(state & RS_S_USED)) {
		spin_lock_irqsave(&m->prot_lock, flags);
		m->binding++;
		prot = m->prot;
		spin_unlock_irqrestore(&m->prot_lock, flags);
		ret = rs_bind_extent(m, ext, prot);
		if (ret) {
			spin_lock_irqsave(&m->prot_lock, flags);
			m->binding--;
			spin_unlock_irqrestore(&m->prot_lock, flags);
			WRITE_ONCE(m->sstate[slot], state);
			return ret;
		}
		percpu_counter_inc(&m->used_slots);
		atomic_inc(&ext->used);
		spin_lock_irqsave(&m->prot_lock, flags);
		m->binding--;
		m->frozen = 1;
		spin_unlock_irqrestore(&m->prot_lock, flags);
	}
	*prev = state;
	if (!out)
		return 0;
	ret = rs_emit_copies(m, ext, slot, rs_bound_mask(ext), out);
	if (ret)
		rs_deactivate_locked(m, slot, state);
	return ret;
}

/* A range stays inside one extent and is at most RS_MAX_SEGS pages. */
static int rs_range(struct rs_map *m, u64 off, u32 len, u32 *slot, u32 *n)
{
	int ret;

	if (len > RS_MAX_SEGS * RS_PAGE_SIZE)
		return -EINVAL;
	ret = rs_slot(m, off, len, slot);
	if (ret)
		return ret;
	*n = len >> RS_PAGE_SHIFT;
	if ((*slot >> (RS_EXTENT_SHIFT - RS_PAGE_SHIFT)) !=
	    ((*slot + *n - 1) >> (RS_EXTENT_SHIFT - RS_PAGE_SHIFT)))
		return -EINVAL;
	return 0;
}

static int rs_capacity_ok(u32 capacity_mb)
{
	u64 slots;

	if (!capacity_mb || capacity_mb > RS_MAX_CAPACITY_MB)
		return -EINVAL;
	slots = (u64)capacity_mb << (RS_EXTENT_SHIFT - RS_PAGE_SHIFT);
	if (slots > SIZE_MAX)
		return -EINVAL;
	return 0;
}

int rs_map_init(u32 capacity_mb)
{
	struct rs_map *m;
	u32 i;
	int ret;

	if (rs_map)
		return -EBUSY;
	ret = rs_capacity_ok(capacity_mb);
	if (ret)
		return ret;
	m = kzalloc(sizeof(*m), GFP_KERNEL);
	if (!m)
		return -ENOMEM;
	m->nr_extents = capacity_mb;
	m->nr_slots = (u64)capacity_mb << (RS_EXTENT_SHIFT - RS_PAGE_SHIFT);
	m->sstate = kvzalloc((size_t)m->nr_slots, GFP_KERNEL);
	m->extents = kvcalloc(m->nr_extents, sizeof(*m->extents), GFP_KERNEL);
	if (!m->sstate || !m->extents) {
		kvfree(m->sstate);
		kvfree(m->extents);
		kfree(m);
		return -ENOMEM;
	}
	for (i = 0; i < m->nr_extents; i++) {
		m->extents[i].loc0 = RS_LOC_NONE;
		m->extents[i].loc1 = RS_LOC_NONE;
		atomic_set(&m->extents[i].used, 0);
	}
	if (percpu_counter_init(&m->used_slots, 0, GFP_KERNEL)) {
		kvfree(m->sstate);
		kvfree(m->extents);
		kfree(m);
		return -ENOMEM;
	}
	if (percpu_counter_init(&m->degraded_slots, 0, GFP_KERNEL)) {
		percpu_counter_destroy(&m->used_slots);
		kvfree(m->sstate);
		kvfree(m->extents);
		kfree(m);
		return -ENOMEM;
	}
	if (percpu_counter_init(&m->lost_slots, 0, GFP_KERNEL)) {
		percpu_counter_destroy(&m->degraded_slots);
		percpu_counter_destroy(&m->used_slots);
		kvfree(m->sstate);
		kvfree(m->extents);
		kfree(m);
		return -ENOMEM;
	}
	m->counters = true;
	spin_lock_init(&m->prot_lock);
#ifdef RS_MAP_TEST
	xa_init(&m->chunks);
#else
	xa_init_flags(&m->chunks, XA_FLAGS_ALLOC);
#endif
	xa_init(&m->nodes);
	rs_reserve_reset();
	rs_map = m;
	return 0;
}

static void rs_chunk_free(struct rs_chunk *c)
{
	if (!c)
		return;
	kfree(c->bm);
	/* Exit and node removal already waited for readers. */
	kfree(rcu_dereference_protected(c->key, true));
	kfree(c);
}

void rs_map_exit(void)
{
	struct rs_map *m = rs_map;
	unsigned long idx;

	if (!m)
		return;
	idx = 0;
	for (;;) {
		struct rs_chunk *c = xa_find(&m->chunks, &idx, ULONG_MAX, XA_PRESENT);
		unsigned long cur;

		if (!c)
			break;
		cur = idx;
		if (idx < ULONG_MAX)
			idx++;
		xa_erase(&m->chunks, cur);
		rs_chunk_free(c);
		if (cur == ULONG_MAX)
			break;
	}
	idx = 0;
	for (;;) {
		struct rs_node *node = xa_find(&m->nodes, &idx, ULONG_MAX, XA_PRESENT);
		unsigned long cur;

		if (!node)
			break;
		cur = idx;
		if (idx < ULONG_MAX)
			idx++;
		xa_erase(&m->nodes, cur);
		xa_destroy(&node->by_local);
		kfree(node);
		if (cur == ULONG_MAX)
			break;
	}
	xa_destroy(&m->chunks);
	xa_destroy(&m->nodes);
	percpu_counter_destroy(&m->used_slots);
	percpu_counter_destroy(&m->degraded_slots);
	percpu_counter_destroy(&m->lost_slots);
	kvfree(m->sstate);
	kvfree(m->extents);
	kfree(m);
	rs_map = NULL;
	rs_reserve_reset();
#ifdef RS_MAP_TEST
	rs_test_reap_deferred();
#else
	rcu_barrier();
#endif
}

int rs_map_node_add(u16 node_id)
{
	struct rs_map *m = rs_map;
	struct rs_node *node, *old;
	unsigned long idx = 0;
	u32 nr = 0;

	if (!m)
		return -ENODEV;
	if (xa_load(&m->nodes, node_id))
		return 0;
	while (xa_find(&m->nodes, &idx, ULONG_MAX, XA_PRESENT)) {
		nr++;
		if (idx == ULONG_MAX)
			break;
		idx++;
	}
	if (nr >= RS_MAX_NODES)
		return -ENOSPC;
	node = kzalloc(sizeof(*node), GFP_KERNEL);
	if (!node)
		return -ENOMEM;
	node->id = node_id;
	node->weight = 1;
	node->rtt_us = 1;
	atomic_set(&node->free_ext, 0);
	spin_lock_init(&node->lock);
	INIT_LIST_HEAD(&node->free_chunks);
	xa_init(&node->by_local);
	if (xa_insert(&m->nodes, node_id, node, GFP_KERNEL)) {
		old = xa_load(&m->nodes, node_id);
		xa_destroy(&node->by_local);
		kfree(node);
		return old ? 0 : -ENOMEM;
	}
	return 0;
}

static unsigned long *rs_bitmap(u32 nr_ext)
{
	size_t bytes = ((nr_ext + BITS_PER_LONG - 1) / BITS_PER_LONG) *
		       sizeof(unsigned long);

	return kzalloc(bytes, GFP_KERNEL);
}

static int rs_chunk_same(struct rs_chunk *c, u32 epoch, u64 raddr, u32 rkey,
			 u32 chunk_mb)
{
	struct rs_chunk_key *key = READ_ONCE(c->key);

	if (!key)
		return 0;
	return c->nr_ext == chunk_mb && key->epoch == epoch && key->base == raddr &&
	       key->rkey == rkey;
}

int rs_map_chunk_add(u16 node_id, u32 local_gid, u32 epoch, u64 raddr, u32 rkey,
		     u32 chunk_mb)
{
	struct rs_map *m = rs_map;
	struct rs_node *node;
	struct rs_chunk *c, *existing;
	struct rs_chunk_key *key;
	unsigned long flags;
	u32 global = 0;
	int ret;

	if (!m)
		return -ENODEV;
	if (!chunk_mb || chunk_mb > RS_MAX_EXT_PER_CHUNK)
		return -EINVAL;
	rcu_read_lock();
	node = xa_load(&m->nodes, node_id);
	existing = node ? xa_load(&node->by_local, local_gid) : NULL;
	if (existing) {
		ret = rs_chunk_same(existing, epoch, raddr, rkey, chunk_mb) ? 0 : -EEXIST;
		rcu_read_unlock();
		return ret;
	}
	rcu_read_unlock();
	if (!node)
		return -ENOENT;
	c = kzalloc(sizeof(*c), GFP_KERNEL);
	key = kzalloc(sizeof(*key), GFP_KERNEL);
	if (!c || !key) {
		kfree(key);
		kfree(c);
		return -ENOMEM;
	}
	c->bm = rs_bitmap(chunk_mb);
	if (!c->bm) {
		kfree(key);
		kfree(c);
		return -ENOMEM;
	}
	c->node_id = node_id;
	c->local_gid = local_gid;
	c->nr_ext = chunk_mb;
	c->node = node;
	atomic_set(&c->free_ext, 0);
	INIT_LIST_HEAD(&c->free_link);
	key->epoch = epoch;
	key->gen = 1;
	key->rkey = rkey;
	key->base = raddr;
	rcu_assign_pointer(c->key, key);
	ret = xa_alloc(&m->chunks, &global, c,
		       XA_LIMIT(0, RS_MAX_GLOBAL_CHUNKS - 1), GFP_KERNEL);
	if (ret) {
		rs_chunk_free(c);
		return ret;
	}
	c->global_gid = global;
	ret = xa_insert(&node->by_local, local_gid, c, GFP_KERNEL);
	if (ret) {
		existing = xa_load(&node->by_local, local_gid);
		xa_erase(&m->chunks, global);
		if (existing && rs_chunk_same(existing, epoch, raddr, rkey, chunk_mb))
			ret = 0;
		else if (existing)
			ret = -EEXIST;
		rs_chunk_free(c);
		return ret;
	}
	spin_lock_irqsave(&node->lock, flags);
	atomic_set(&c->free_ext, (int)chunk_mb);
	list_add_tail(&c->free_link, &node->free_chunks);
	atomic_add((int)chunk_mb, &node->free_ext);
	spin_unlock_irqrestore(&node->lock, flags);
	return 0;
}

int rs_map_chunk_update(u16 node_id, u32 local_gid, u32 epoch, u64 raddr, u32 rkey)
{
	struct rs_map *m = rs_map;
	struct rs_node *node;
	struct rs_chunk *c;
	struct rs_chunk_key *old, *neu;
	u32 gen;

	if (!m)
		return -ENODEV;
	rcu_read_lock();
	node = xa_load(&m->nodes, node_id);
	c = node ? xa_load(&node->by_local, local_gid) : NULL;
	old = c ? rcu_dereference(c->key) : NULL;
	if (!old) {
		rcu_read_unlock();
		return -ENOENT;
	}
	if (old->rkey == rkey && old->base == raddr && old->epoch == epoch) {
		rcu_read_unlock();
		return 0;
	}
	gen = old->gen + 1;
	if (!gen)
		gen = 1;
	rcu_read_unlock();
	neu = kmalloc(sizeof(*neu), GFP_KERNEL);
	if (!neu)
		return -ENOMEM;
	neu->epoch = epoch;
	neu->gen = gen;
	neu->rkey = rkey;
	neu->base = raddr;
	rcu_read_lock();
	old = rcu_dereference(c->key);
	if (!old || old->gen + 1 == gen || (old->gen == 0xffffffffu && gen == 1)) {
		if (old && old->rkey == rkey && old->base == raddr && old->epoch == epoch) {
			rcu_read_unlock();
			kfree(neu);
			return 0;
		}
		rcu_assign_pointer(c->key, neu);
		rcu_read_unlock();
		if (old)
			kfree_rcu(old, rcu);
		return 1;
	}
	rcu_read_unlock();
	kfree(neu);
	return rs_map_chunk_update(node_id, local_gid, epoch, raddr, rkey);
}

int rs_map_chunk_find(u16 node_id, u32 local_gid, u32 *global_gid)
{
	struct rs_map *m = rs_map;
	struct rs_node *node;
	struct rs_chunk *c;

	if (!m || !global_gid)
		return -EINVAL;
	rcu_read_lock();
	node = xa_load(&m->nodes, node_id);
	c = node ? xa_load(&node->by_local, local_gid) : NULL;
	if (!c) {
		rcu_read_unlock();
		return -ENOENT;
	}
	*global_gid = c->global_gid;
	rcu_read_unlock();
	return 0;
}

int rs_map_set_protection(u32 mode)
{
	struct rs_map *m = rs_map;
	unsigned long flags;
	int ret = 0;

	if (mode != RS_PROT_SINGLE && mode != RS_PROT_REPLICA2)
		return -EINVAL;
	if (!m)
		return -ENODEV;
	spin_lock_irqsave(&m->prot_lock, flags);
	if (m->frozen || m->binding || percpu_counter_sum(&m->used_slots))
		ret = -EBUSY;
	else
		m->prot = (u8)mode;
	spin_unlock_irqrestore(&m->prot_lock, flags);
	return ret;
}

u32 rs_map_protection(void)
{
	struct rs_map *m = rs_map;

	return m ? READ_ONCE(m->prot) : RS_PROT_SINGLE;
}

int rs_map_prepare_write_range(u64 off, u32 len, struct rs_copies *out)
{
	struct rs_map *m = rs_map;
	u8 prev[RS_MAX_SEGS];
	unsigned long flags;
	u32 slot, ext_i, n, i;
	int ret;

	if (!m || !out)
		return -EINVAL;
	ret = rs_range(m, off, len, &slot, &n);
	if (ret)
		return ret;
	ext_i = slot >> (RS_EXTENT_SHIFT - RS_PAGE_SHIFT);
	spin_lock_irqsave(&rs_ext_locks[ext_i & (RS_EXT_LOCKS - 1)], flags);
	for (i = 0; i < n; i++) {
		ret = rs_activate_locked(m, slot + i, i ? NULL : out, &prev[i]);
		if (ret)
			break;
	}
	if (ret) {
		while (i--)
			rs_deactivate_locked(m, slot + i, prev[i]);
	}
	spin_unlock_irqrestore(&rs_ext_locks[ext_i & (RS_EXT_LOCKS - 1)], flags);
	return ret;
}

int rs_map_prepare_write(u64 off, u32 len, struct rs_copies *out)
{
	if (len != RS_PAGE_SIZE)
		return -EINVAL;
	return rs_map_prepare_write_range(off, len, out);
}

static void rs_unbusy(struct rs_map *m, u32 slot)
{
	u8 state;

	do {
		state = READ_ONCE(m->sstate[slot]);
		if (!(state & RS_S_BUSY))
			return;
	} while (cmpxchg(&m->sstate[slot], state, (u8)(state & ~RS_S_BUSY)) != state);
}

/*
 * Locks every written page of the range. @zero_bm marks pages that read as
 * zero and are not locked; @valid gets each locked page's copy bits. @out
 * describes the first page for every copy any locked page holds.
 */
int rs_map_lookup_read_range(u64 off, u32 len, struct rs_copies *out,
			     u32 *zero_bm, u8 *valid)
{
	struct rs_map *m = rs_map;
	u32 slot, n, i, zero = 0;
	u8 state, any = 0;
	int ret;

	if (!m || !out || !zero_bm || !valid)
		return -EINVAL;
	ret = rs_range(m, off, len, &slot, &n);
	if (ret)
		return ret;
	for (i = 0; i < n; i++) {
		valid[i] = 0;
		do {
			state = READ_ONCE(m->sstate[slot + i]);
			if (!(state & RS_S_USED) || (state & RS_S_ZERO)) {
				zero |= 1u << i;
				break;
			}
			if (state & RS_S_BUSY) {
				ret = -EBUSY;
				goto undo;
			}
			if (state & RS_S_LOST) {
				ret = -EIO;
				goto undo;
			}
		} while (cmpxchg(&m->sstate[slot + i], state,
				 (u8)(state | RS_S_BUSY)) != state);
		if (zero & (1u << i))
			continue;
		valid[i] = state & (RS_S_C0 | RS_S_C1);
		any |= valid[i];
	}
	*zero_bm = zero;
	if (zero == (u32)((1ull << n) - 1))
		return RS_MAP_ZERO;
	ret = rs_emit_copies(m, &m->extents[slot >> (RS_EXTENT_SHIFT - RS_PAGE_SHIFT)],
			     slot, any, out);
	for (i = 0; !ret && i < n; i++) {
		valid[i] &= out->mask;
		if (!(zero & (1u << i)) && !valid[i])
			ret = -EIO;
	}
	i = n;
	if (!ret)
		return 0;
undo:
	while (i--) {
		if (!(zero & (1u << i)))
			rs_unbusy(m, slot + i);
	}
	return ret;
}

int rs_map_lookup_read(u64 off, u32 len, struct rs_copies *out)
{
	u32 zero;
	u8 valid;

	if (len != RS_PAGE_SIZE)
		return -EINVAL;
	return rs_map_lookup_read_range(off, len, out, &zero, &valid);
}

static void rs_account_discard(struct rs_map *m, struct rs_extent *ext, u8 state)
{
	if ((state & RS_S_LOST) && percpu_counter_sum(&m->lost_slots) > 0)
		percpu_counter_dec(&m->lost_slots);
	else if ((state & RS_S_SHORT) && percpu_counter_sum(&m->degraded_slots) > 0)
		percpu_counter_dec(&m->degraded_slots);
	if (percpu_counter_sum(&m->used_slots) > 0)
		percpu_counter_dec(&m->used_slots);
	if (atomic_dec_return(&ext->used) == 0)
		rs_unbind_extent(m, ext);
}

int rs_map_discard(u64 off, u32 len)
{
	struct rs_map *m = rs_map;
	unsigned long flags;
	u8 saved[RS_DISCARD_STACK];
	u32 slot, n;
	int ret;

	if (!m)
		return -EINVAL;
	ret = rs_slot(m, off, len, &slot);
	if (ret)
		return ret;
	n = len >> RS_PAGE_SHIFT;
	while (n) {
		u32 ext_i = slot >> (RS_EXTENT_SHIFT - RS_PAGE_SHIFT);
		u32 room = RS_EXTENT_PAGES - (slot & (RS_EXTENT_PAGES - 1));
		u32 chunk = n < room ? n : room;
		u32 base = slot;
		u32 i = 0;
		int lock = ext_i & (RS_EXT_LOCKS - 1);

		spin_lock_irqsave(&rs_ext_locks[lock], flags);
		for (i = 0; i < chunk; i++) {
			if (READ_ONCE(m->sstate[base + i]) & RS_S_BUSY) {
				spin_unlock_irqrestore(&rs_ext_locks[lock], flags);
				return -EBUSY;
			}
		}
		for (i = 0; i < chunk; ) {
			u32 win = chunk - i;
			u32 j;

			if (win > RS_DISCARD_STACK)
				win = RS_DISCARD_STACK;
			for (j = 0; j < win; j++)
				saved[j] = READ_ONCE(m->sstate[base + i + j]);
			for (j = 0; j < win; j++) {
				if (cmpxchg(&m->sstate[base + i + j], saved[j],
					    (u8)RS_S_ZERO) == saved[j])
					continue;
				while (j--)
					cmpxchg(&m->sstate[base + i + j],
						(u8)RS_S_ZERO, saved[j]);
				spin_unlock_irqrestore(&rs_ext_locks[lock], flags);
				return -EBUSY;
			}
			for (j = 0; j < win; j++) {
				if (!(saved[j] & RS_S_USED))
					continue;
				rs_account_discard(m, &m->extents[ext_i], saved[j]);
			}
			i += win;
		}
		spin_unlock_irqrestore(&rs_ext_locks[lock], flags);
		slot += chunk;
		n -= chunk;
	}
	rs_map_touch(m);
	return 0;
}

void rs_map_finish(u64 off)
{
	struct rs_map *m = rs_map;
	u32 slot;
	u8 state;

	if (!m || (off & (RS_PAGE_SIZE - 1)))
		return;
	if ((off >> RS_PAGE_SHIFT) >= m->nr_slots)
		return;
	slot = (u32)(off >> RS_PAGE_SHIFT);
	do {
		state = READ_ONCE(m->sstate[slot]);
		if (!(state & RS_S_BUSY))
			return;
	} while (cmpxchg(&m->sstate[slot], state, (u8)(state & ~RS_S_BUSY)) != state);
}

void rs_map_finish_write(u64 off, u8 ok_mask)
{
	struct rs_map *m = rs_map;
	struct rs_extent *ext;
	unsigned long flags;
	u32 slot, ext_i;
	u8 state, neu, bound, wanted, valid;
	bool short_old, short_new, lost_old, lost_new;

	if (!m || (off & (RS_PAGE_SIZE - 1)))
		return;
	if ((off >> RS_PAGE_SHIFT) >= m->nr_slots)
		return;
	slot = (u32)(off >> RS_PAGE_SHIFT);
	ext_i = slot >> (RS_EXTENT_SHIFT - RS_PAGE_SHIFT);
	spin_lock_irqsave(&rs_ext_locks[ext_i & (RS_EXT_LOCKS - 1)], flags);
	do {
		state = READ_ONCE(m->sstate[slot]);
		short_old = state & RS_S_SHORT;
		lost_old = state & RS_S_LOST;
		short_new = false;
		lost_new = false;
		if (!(state & RS_S_USED)) {
			neu = state & (u8)~RS_S_BUSY;
		} else {
			ext = &m->extents[ext_i];
			bound = rs_bound_mask(ext);
			wanted = rs_wanted_mask(m, bound);
			/* A completion that lands after DEAD must not put the
			 * dead copy back, and must not clear RS_S_LOST.
			 */
			valid = ok_mask & bound & (RS_S_C0 | RS_S_C1);
			if (lost_old && !valid) {
				lost_new = true;
				neu = RS_S_USED | RS_S_LOST;
			} else {
				short_new = valid != wanted;
				neu = RS_S_USED | valid | (short_new ? RS_S_SHORT : 0);
			}
		}
	} while (cmpxchg(&m->sstate[slot], state, neu) != state);
	if (state & RS_S_USED) {
		if (short_new && !short_old)
			percpu_counter_inc(&m->degraded_slots);
		else if (!short_new && short_old &&
			 percpu_counter_sum(&m->degraded_slots) > 0)
			percpu_counter_dec(&m->degraded_slots);
		if (lost_new && !lost_old)
			percpu_counter_inc(&m->lost_slots);
		else if (!lost_new && lost_old &&
			 percpu_counter_sum(&m->lost_slots) > 0)
			percpu_counter_dec(&m->lost_slots);
	}
	if (short_new)
		WRITE_ONCE(m->extents[ext_i].short_hint, 1);
	spin_unlock_irqrestore(&rs_ext_locks[ext_i & (RS_EXT_LOCKS - 1)], flags);
	if (state & RS_S_USED)
		rs_map_touch(m);
}

void rs_map_finish_write_range(u64 off, u32 len, u8 ok_mask)
{
	u32 i;

	for (i = 0; i < len; i += RS_PAGE_SIZE)
		rs_map_finish_write(off + i, ok_mask);
}

/* Unlock the pages a range lookup or prepare locked; @zero_bm pages were not. */
void rs_map_finish_range(u64 off, u32 len, u32 zero_bm)
{
	u32 i;

	for (i = 0; i < len >> RS_PAGE_SHIFT; i++) {
		if (!(zero_bm & (1u << i)))
			rs_map_finish(off + ((u64)i << RS_PAGE_SHIFT));
	}
}

static u32 *rs_ext_loc(struct rs_extent *ext, u8 which)
{
	return which ? &ext->loc1 : &ext->loc0;
}

/* Caller holds the extent lock. */
static int rs_rebuild_try(struct rs_map *m, struct rs_extent *ext, u32 slot,
			  u8 state, struct rs_rebuild_job *job)
{
	u8 valid = state & (RS_S_C0 | RS_S_C1);
	u8 missing = (u8)((RS_S_C0 | RS_S_C1) & ~valid);
	u32 src_loc, dst_loc, loc;
	u8 src, dst;

	if (!valid || !missing || (state & RS_S_BUSY))
		return -EAGAIN;
	src = (valid & RS_S_C0) ? 0 : 1;
	dst = (missing & RS_S_C0) ? 0 : 1;
	src_loc = READ_ONCE(*rs_ext_loc(ext, src));
	if (src_loc == RS_LOC_NONE || rs_loc_health(m, src_loc) != RS_NODE_UP)
		return -EAGAIN;
	dst_loc = READ_ONCE(*rs_ext_loc(ext, dst));
	if (dst_loc == RS_LOC_NONE) {
		if (rs_take_live(m, &loc, rs_loc_node(m, src_loc), true))
			return -ENOSPC;
		if (cmpxchg(rs_ext_loc(ext, dst), RS_LOC_NONE, loc) != RS_LOC_NONE)
			rs_release_loc(m, loc);
		dst_loc = READ_ONCE(*rs_ext_loc(ext, dst));
	}
	if (rs_loc_node(m, dst_loc) == rs_loc_node(m, src_loc) ||
	    rs_loc_health(m, dst_loc) != RS_NODE_UP)
		return -EAGAIN;
	if (cmpxchg(&m->sstate[slot], state, (u8)(state | RS_S_BUSY)) != state)
		return -EAGAIN;
	memset(job, 0, sizeof(*job));
	if (rs_fill(m, src_loc, slot, &job->copies.r[src]) ||
	    rs_fill(m, dst_loc, slot, &job->copies.r[dst])) {
		WRITE_ONCE(m->sstate[slot], state);
		return -EAGAIN;
	}
	job->copies.mask = (u8)((1u << src) | (1u << dst));
	job->off = (u64)slot << RS_PAGE_SHIFT;
	job->src = src;
	job->dst = dst;
	job->dst_loc = dst_loc;
	return 0;
}

/* Caller holds the extent lock. Setters of short_hint hold it too, so
 * clearing it before the scan cannot lose a page that turns short.
 */
static int rs_rebuild_pick(struct rs_map *m, u32 ext_i, struct rs_rebuild_job *job)
{
	struct rs_extent *ext = &m->extents[ext_i];
	u32 base = ext_i << (RS_EXTENT_SHIFT - RS_PAGE_SHIFT);
	u32 pg, others = 0;
	int ret = -ENOENT;

	WRITE_ONCE(ext->short_hint, 0);
	for (pg = 0; pg < RS_EXTENT_PAGES; pg++) {
		u8 state = READ_ONCE(m->sstate[base + pg]);
		int r;

		if ((state & (RS_S_USED | RS_S_SHORT | RS_S_LOST)) !=
		    (RS_S_USED | RS_S_SHORT))
			continue;
		if (ret != -ENOENT) {
			others++;
			continue;
		}
		r = rs_rebuild_try(m, ext, base + pg, state, job);
		if (r == 0) {
			ret = 0;
			continue;
		}
		others++;
		if (r == -ENOSPC)
			ret = -ENOSPC;
	}
	if (others)
		WRITE_ONCE(ext->short_hint, 1);
	return ret;
}

int rs_map_rebuild_next(u32 *cursor, struct rs_rebuild_job *job)
{
	struct rs_map *m = rs_map;
	unsigned long flags;
	u32 ext_i;
	int ret;

	if (!m || !cursor || !job)
		return -EINVAL;
	if (READ_ONCE(m->prot) != RS_PROT_REPLICA2) {
		*cursor = 0;
		return -ENOENT;
	}
	for (ext_i = *cursor; ext_i < m->nr_extents; ext_i++) {
		if (!READ_ONCE(m->extents[ext_i].short_hint))
			continue;
		spin_lock_irqsave(&rs_ext_locks[ext_i & (RS_EXT_LOCKS - 1)], flags);
		ret = rs_rebuild_pick(m, ext_i, job);
		spin_unlock_irqrestore(&rs_ext_locks[ext_i & (RS_EXT_LOCKS - 1)], flags);
		if (ret == 0 || ret == -ENOSPC) {
			*cursor = ext_i;
			return ret;
		}
	}
	*cursor = 0;
	return -ENOENT;
}

void rs_map_rebuild_done(const struct rs_rebuild_job *job, bool ok)
{
	struct rs_map *m = rs_map;
	struct rs_extent *ext;
	unsigned long flags;
	u32 slot, ext_i;
	u8 state, neu, bound, valid;
	bool short_old, short_new;

	if (!m || !job || job->dst >= RS_NR_COPIES ||
	    (job->off >> RS_PAGE_SHIFT) >= m->nr_slots)
		return;
	slot = (u32)(job->off >> RS_PAGE_SHIFT);
	ext_i = slot >> (RS_EXTENT_SHIFT - RS_PAGE_SHIFT);
	ext = &m->extents[ext_i];
	spin_lock_irqsave(&rs_ext_locks[ext_i & (RS_EXT_LOCKS - 1)], flags);
	do {
		state = READ_ONCE(m->sstate[slot]);
		if (!(state & RS_S_BUSY))
			goto out;
		short_old = state & RS_S_SHORT;
		short_new = short_old;
		neu = state & (u8)~RS_S_BUSY;
		/* A dead source turned the page LOST and a dead target dropped
		 * the loc; neither may be undone by this copy.
		 */
		if (ok && (state & RS_S_USED) && !(state & RS_S_LOST) &&
		    (state & (RS_S_C0 | RS_S_C1)) &&
		    READ_ONCE(*rs_ext_loc(ext, job->dst)) == job->dst_loc) {
			bound = rs_bound_mask(ext);
			valid = (u8)((state | (1u << job->dst)) & bound &
				     (RS_S_C0 | RS_S_C1));
			short_new = valid != rs_wanted_mask(m, bound);
			neu = RS_S_USED | valid | (short_new ? RS_S_SHORT : 0);
		}
	} while (cmpxchg(&m->sstate[slot], state, neu) != state);
	if (short_old && !short_new && percpu_counter_sum(&m->degraded_slots) > 0)
		percpu_counter_dec(&m->degraded_slots);
	if (short_new)
		WRITE_ONCE(ext->short_hint, 1);
out:
	spin_unlock_irqrestore(&rs_ext_locks[ext_i & (RS_EXT_LOCKS - 1)], flags);
}

u32 rs_map_chunk_gen(u32 gid)
{
	struct rs_map *m = rs_map;
	struct rs_chunk *c;
	struct rs_chunk_key *key;
	u32 gen = 0;

	if (!m)
		return 0;
	rcu_read_lock();
	c = xa_load(&m->chunks, gid);
	key = c ? rcu_dereference(c->key) : NULL;
	if (key)
		gen = key->gen;
	rcu_read_unlock();
	return gen;
}

int rs_map_chunk_node(u32 gid, u16 *node_id)
{
	struct rs_map *m = rs_map;
	struct rs_chunk *c;

	if (!m || !node_id)
		return -EINVAL;
	rcu_read_lock();
	c = xa_load(&m->chunks, gid);
	if (!c) {
		rcu_read_unlock();
		return -ENOENT;
	}
	*node_id = c->node_id;
	rcu_read_unlock();
	return 0;
}

static struct rs_node *rs_node_get(struct rs_map *m, u16 node_id)
{
	struct rs_node *node;

	if (!m)
		return NULL;
	rcu_read_lock();
	node = xa_load(&m->nodes, node_id);
	rcu_read_unlock();
	return node;
}

static int rs_health_set(struct rs_node *node, u32 want)
{
	u32 old;

	do {
		old = READ_ONCE(node->health);
		if (old == want)
			return 0;
		if (old == RS_NODE_DEAD)
			return -EBUSY;
	} while (cmpxchg(&node->health, old, want) != old);
	return 1;
}

int rs_map_node_set_state(u16 node_id, u32 state)
{
	struct rs_node *node;

	if (state != RS_NODE_UP && state != RS_NODE_SUSPECT)
		return -EINVAL;
	node = rs_node_get(rs_map, node_id);
	if (!node)
		return -ENOENT;
	return rs_health_set(node, state);
}

u32 rs_map_node_state(u16 node_id)
{
	struct rs_node *node = rs_node_get(rs_map, node_id);

	return node ? READ_ONCE(node->health) : RS_NODE_DEAD;
}

int rs_map_node_list(struct rs_node_info *out, u32 cap)
{
	struct rs_map *m = rs_map;
	unsigned long idx = 0;
	u32 n = 0;

	if (!m)
		return -ENODEV;
	rcu_read_lock();
	for (;;) {
		struct rs_node *node = xa_find(&m->nodes, &idx, ULONG_MAX, XA_PRESENT);

		if (!node)
			break;
		if (out && n < cap) {
			out[n].id = node->id;
			out[n].state = (u8)READ_ONCE(node->health);
			out[n].pad = 0;
		}
		n++;
		if (idx == ULONG_MAX)
			break;
		idx++;
	}
	rcu_read_unlock();
	return (int)n;
}

static void rs_kill_slot(struct rs_map *m, u32 slot, u8 drop, u8 bound,
			  int *deg, int *lost)
{
	u8 state, neu, keep;

	do {
		u8 copies;

		state = READ_ONCE(m->sstate[slot]);
		if (!(state & RS_S_USED) || (state & RS_S_LOST))
			return;
		copies = state & (RS_S_C0 | RS_S_C1);
		/* A first write still in flight has no copy bit. Leave it
		 * for finish_write when another loc survives.
		 */
		if (!copies) {
			if (bound & (u8)~drop)
				return;
			keep = 0;
			neu = (u8)(RS_S_USED | (state & RS_S_BUSY) | RS_S_LOST);
		} else {
			keep = (u8)(copies & (u8)~drop);
			if (keep == copies)
				return;
			if (keep)
				neu = (u8)(RS_S_USED | (state & RS_S_BUSY) | keep |
					   RS_S_SHORT);
			else
				neu = (u8)(RS_S_USED | (state & RS_S_BUSY) | RS_S_LOST);
		}
	} while (cmpxchg(&m->sstate[slot], state, neu) != state);
	if (keep) {
		if (!(state & RS_S_SHORT))
			(*deg)++;
	} else {
		if (state & RS_S_SHORT)
			(*deg)--;
		(*lost)++;
	}
}

static void rs_apply_delta(struct percpu_counter *ctr, int delta)
{
	if (!delta)
		return;
	if (delta > 0) {
		percpu_counter_add(ctr, delta);
		return;
	}
	if (percpu_counter_sum(ctr) >= (int64_t)-delta)
		percpu_counter_add(ctr, delta);
}

int rs_map_node_kill(u16 node_id, u32 *lost_new)
{
	struct rs_map *m = rs_map;
	struct rs_node *node;
	u32 ext_i, old, lost_total = 0;

	if (lost_new)
		*lost_new = 0;
	if (!m)
		return -ENODEV;
	node = rs_node_get(m, node_id);
	if (!node)
		return -ENOENT;
	do {
		old = READ_ONCE(node->health);
		if (old == RS_NODE_DEAD)
			return 0;
	} while (cmpxchg(&node->health, old, (u32)RS_NODE_DEAD) != old);
	for (ext_i = 0; ext_i < m->nr_extents; ext_i++) {
		struct rs_extent *ext = &m->extents[ext_i];
		unsigned long flags;
		u32 locs[RS_NR_COPIES];
		u32 base = ext_i << (RS_EXTENT_SHIFT - RS_PAGE_SHIFT);
		u8 drop = 0;
		int deg = 0, lost = 0;
		u32 i;

		spin_lock_irqsave(&rs_ext_locks[ext_i & (RS_EXT_LOCKS - 1)], flags);
		locs[0] = READ_ONCE(ext->loc0);
		locs[1] = READ_ONCE(ext->loc1);
		for (i = 0; i < RS_NR_COPIES; i++) {
			if (locs[i] == RS_LOC_NONE)
				continue;
			if (rs_loc_node(m, locs[i]) != node_id)
				continue;
			drop |= (u8)(1u << i);
		}
		if (drop) {
			u32 pg;
			u8 bound = 0;

			if (locs[0] != RS_LOC_NONE)
				bound |= RS_S_C0;
			if (locs[1] != RS_LOC_NONE)
				bound |= RS_S_C1;
			for (pg = 0; pg < RS_EXTENT_PAGES; pg++)
				rs_kill_slot(m, base + pg, drop, bound, &deg, &lost);
			WRITE_ONCE(ext->short_hint, 1);
			if (drop & RS_S_C0) {
				WRITE_ONCE(ext->loc0, RS_LOC_NONE);
				rs_release_loc(m, locs[0]);
			}
			if (drop & RS_S_C1) {
				WRITE_ONCE(ext->loc1, RS_LOC_NONE);
				rs_release_loc(m, locs[1]);
			}
			rs_apply_delta(&m->degraded_slots, deg);
			rs_apply_delta(&m->lost_slots, lost);
			lost_total += (u32)lost;
		}
		spin_unlock_irqrestore(&rs_ext_locks[ext_i & (RS_EXT_LOCKS - 1)], flags);
	}
	if (lost_new)
		*lost_new = lost_total;
	rs_map_touch(m);
	return 0;
}

int rs_map_chunk_retire(u16 node_id, u32 local_gid)
{
	struct rs_map *m = rs_map;
	struct rs_node *node;
	struct rs_chunk *c;
	unsigned long flags;
	int free_ext;

	if (!m)
		return -ENODEV;
	rcu_read_lock();
	node = xa_load(&m->nodes, node_id);
	c = node ? xa_load(&node->by_local, local_gid) : NULL;
	rcu_read_unlock();
	if (!c)
		return -ENOENT;
	spin_lock_irqsave(&node->lock, flags);
	if (!c->retired) {
		free_ext = atomic_read(&c->free_ext);
		if (free_ext > 0 && !list_empty(&c->free_link))
			list_del_init(&c->free_link);
		atomic_set(&c->free_ext, 0);
		if (free_ext > 0)
			atomic_add(-free_ext, &node->free_ext);
		c->retired = true;
	}
	spin_unlock_irqrestore(&node->lock, flags);
	return 0;
}

static void rs_reserve_drop_node(struct rs_map *m, u16 node_id)
{
	int cpu;

	for (cpu = 0; cpu < rs_reserve_nr(); cpu++) {
		struct rs_reserve *r = rs_reserve_at(cpu);
		unsigned long flags;
		u8 i;

		spin_lock_irqsave(&r->lock, flags);
		for (i = 0; i < r->n; ) {
			if (rs_loc_node(m, r->loc[i]) != node_id) {
				i++;
				continue;
			}
			r->loc[i] = r->loc[--r->n];
		}
		spin_unlock_irqrestore(&r->lock, flags);
	}
}

int rs_map_node_del(u16 node_id)
{
	struct rs_map *m = rs_map;
	struct rs_node *node;
	unsigned long idx;
	u32 ext_i;

	if (!m)
		return -ENODEV;
	node = rs_node_get(m, node_id);
	if (!node)
		return -ENOENT;
	if (READ_ONCE(node->health) != RS_NODE_DEAD)
		return -EBUSY;
	for (ext_i = 0; ext_i < m->nr_extents; ext_i++) {
		struct rs_extent *ext = &m->extents[ext_i];

		if (rs_loc_node(m, READ_ONCE(ext->loc0)) == node_id ||
		    rs_loc_node(m, READ_ONCE(ext->loc1)) == node_id)
			return -EBUSY;
	}
	rs_reserve_drop_node(m, node_id);
	idx = 0;
	for (;;) {
		struct rs_chunk *c = xa_find(&node->by_local, &idx, ULONG_MAX, XA_PRESENT);
		unsigned long cur;

		if (!c)
			break;
		cur = idx;
		if (idx < ULONG_MAX)
			idx++;
		xa_erase(&node->by_local, cur);
		xa_erase(&m->chunks, c->global_gid);
#ifndef RS_MAP_TEST
		synchronize_rcu();
#endif
		rs_chunk_free(c);
		if (cur == ULONG_MAX)
			break;
	}
	xa_erase(&m->nodes, node_id);
	xa_destroy(&node->by_local);
	kfree(node);
	return 0;
}

static int rs_pin_ext(struct rs_map *m, u16 node_id, u32 local_gid, u16 ext, u32 *loc)
{
	struct rs_node *node;
	struct rs_chunk *c;
	unsigned long flags;

	rcu_read_lock();
	node = xa_load(&m->nodes, node_id);
	c = node ? xa_load(&node->by_local, local_gid) : NULL;
	rcu_read_unlock();
	if (!c || c->retired)
		return -ENOENT;
	if (ext >= c->nr_ext)
		return -EINVAL;
	spin_lock_irqsave(&node->lock, flags);
	if (!rs_bit(c->bm, ext)) {
		int was = atomic_dec_return(&c->free_ext);

		rs_bit_set(c->bm, ext);
		if (was == 0 && !list_empty(&c->free_link))
			list_del_init(&c->free_link);
		atomic_dec(&node->free_ext);
	}
	spin_unlock_irqrestore(&node->lock, flags);
	*loc = (c->global_gid << RS_EXT_IDX_BITS) | ext;
	return 0;
}

static int rs_loc_id(struct rs_map *m, u32 loc, u16 *node, u32 *local, u16 *ext)
{
	struct rs_chunk *c;
	u32 gid, idx;

	if (loc == RS_LOC_NONE) {
		*node = RS_MAP_NODE_NONE;
		*local = 0;
		*ext = 0;
		return 0;
	}
	gid = loc >> RS_EXT_IDX_BITS;
	idx = loc & (RS_MAX_EXT_PER_CHUNK - 1);
	rcu_read_lock();
	c = xa_load(&m->chunks, gid);
	if (!c || idx >= c->nr_ext) {
		rcu_read_unlock();
		return -EIO;
	}
	*node = c->node_id;
	*local = c->local_gid;
	*ext = (u16)idx;
	rcu_read_unlock();
	return 0;
}

u64 rs_map_epoch(void)
{
	struct rs_map *m = rs_map;

	if (!m)
		return 0;
#ifdef RS_MAP_TEST
	return __atomic_load_n(&m->dirty, __ATOMIC_RELAXED);
#else
	return atomic64_read(&m->dirty);
#endif
}

int rs_map_export(u32 cursor, struct rs_map_rec *out, u32 cap, u32 *n, u32 *next)
{
	struct rs_map *m = rs_map;
	u32 i, filled = 0;

	if (!m || !out || !n || !next)
		return -EINVAL;
	if (cursor > m->nr_extents)
		return -EINVAL;
	for (i = cursor; i < m->nr_extents; i++) {
		struct rs_extent *ext = &m->extents[i];
		struct rs_map_rec *rec;
		unsigned long flags;
		u32 page;
		int ret;

		if (filled == cap)
			break;
		if (atomic_read(&ext->used) <= 0)
			continue;
		rec = &out[filled];
		memset(rec, 0, sizeof(*rec));
		spin_lock_irqsave(&rs_ext_locks[i & (RS_EXT_LOCKS - 1)], flags);
		if (atomic_read(&ext->used) <= 0) {
			spin_unlock_irqrestore(&rs_ext_locks[i & (RS_EXT_LOCKS - 1)], flags);
			continue;
		}
		rec->index = i;
		ret = rs_loc_id(m, READ_ONCE(ext->loc0), &rec->node0, &rec->local0,
				&rec->ext0);
		if (!ret)
			ret = rs_loc_id(m, READ_ONCE(ext->loc1), &rec->node1,
					&rec->local1, &rec->ext1);
		if (!ret) {
			for (page = 0; page < RS_EXTENT_PAGES; page++)
				rec->state[page] = READ_ONCE(m->sstate[(u64)i * RS_EXTENT_PAGES + page]) &
						   (u8)~RS_S_BUSY;
		}
		spin_unlock_irqrestore(&rs_ext_locks[i & (RS_EXT_LOCKS - 1)], flags);
		if (ret)
			return ret;
		filled++;
	}
	*n = filled;
	*next = i;
	return 0;
}

int rs_map_import_begin(void)
{
	struct rs_map *m = rs_map;

	if (!m)
		return -ENODEV;
	if (!READ_ONCE(m->importing) && percpu_counter_sum(&m->used_slots))
		return -EBUSY;
	WRITE_ONCE(m->importing, 1);
	return 0;
}

void rs_map_import_finish(void)
{
	struct rs_map *m = rs_map;

	if (m)
		WRITE_ONCE(m->importing, 0);
}

int rs_map_import(const struct rs_map_rec *rec)
{
	struct rs_map *m = rs_map;
	struct rs_extent *ext;
	u32 loc0 = RS_LOC_NONE, loc1 = RS_LOC_NONE;
	u32 page, nused = 0, ndeg = 0, nlost = 0;
	int ret;

	if (!m || !rec || !READ_ONCE(m->importing))
		return -EINVAL;
	if (rec->index >= m->nr_extents || rec->node0 == RS_MAP_NODE_NONE)
		return -EINVAL;
	ret = rs_pin_ext(m, rec->node0, rec->local0, rec->ext0, &loc0);
	if (ret)
		return ret;
	if (rec->node1 != RS_MAP_NODE_NONE) {
		ret = rs_pin_ext(m, rec->node1, rec->local1, rec->ext1, &loc1);
		if (ret)
			return ret;
	}
	ext = &m->extents[rec->index];
	if (READ_ONCE(ext->loc0) != RS_LOC_NONE) {
		if (READ_ONCE(ext->loc0) == loc0 && READ_ONCE(ext->loc1) == loc1)
			return 0;
		return -EBUSY;
	}
	for (page = 0; page < RS_EXTENT_PAGES; page++) {
		u8 state = rec->state[page] & (u8)~RS_S_BUSY;
		u32 slot = rec->index * RS_EXTENT_PAGES + page;

		WRITE_ONCE(m->sstate[slot], state);
		if (!(state & RS_S_USED))
			continue;
		nused++;
		if (state & RS_S_SHORT)
			ndeg++;
		if (state & RS_S_LOST)
			nlost++;
	}
	WRITE_ONCE(ext->loc0, loc0);
	WRITE_ONCE(ext->loc1, loc1);
	atomic_set(&ext->used, (int)nused);
	if (ndeg)
		WRITE_ONCE(ext->short_hint, 1);
	percpu_counter_add(&m->used_slots, nused);
	percpu_counter_add(&m->degraded_slots, ndeg);
	percpu_counter_add(&m->lost_slots, nlost);
	rs_map_touch(m);
	return 0;
}

int rs_map_grow(u32 capacity_mb)
{
	struct rs_map *m = rs_map;
	struct rs_extent *ext;
	u8 *slots;
	u64 nr_slots;
	u32 i;
	int ret;

	if (!m)
		return -ENODEV;
	ret = rs_capacity_ok(capacity_mb);
	if (ret)
		return ret;
	if (capacity_mb < m->nr_extents)
		return -EINVAL;
	if (capacity_mb == m->nr_extents)
		return 0;
	WRITE_ONCE(m->resizing, 1);
	if (percpu_counter_sum(&m->used_slots) || READ_ONCE(m->binding) ||
	    READ_ONCE(m->importing)) {
		WRITE_ONCE(m->resizing, 0);
		return -EBUSY;
	}
	nr_slots = (u64)capacity_mb << (RS_EXTENT_SHIFT - RS_PAGE_SHIFT);
	slots = kvzalloc((size_t)nr_slots, GFP_KERNEL);
	ext = kvcalloc(capacity_mb, sizeof(*ext), GFP_KERNEL);
	if (!slots || !ext) {
		kvfree(slots);
		kvfree(ext);
		WRITE_ONCE(m->resizing, 0);
		return -ENOMEM;
	}
	memcpy(slots, m->sstate, (size_t)m->nr_slots);
	memcpy(ext, m->extents, (size_t)m->nr_extents * sizeof(*ext));
	for (i = m->nr_extents; i < capacity_mb; i++) {
		ext[i].loc0 = RS_LOC_NONE;
		ext[i].loc1 = RS_LOC_NONE;
		atomic_set(&ext[i].used, 0);
	}
	kvfree(m->sstate);
	kvfree(m->extents);
	m->sstate = slots;
	m->extents = ext;
	m->nr_slots = nr_slots;
	m->nr_extents = capacity_mb;
	WRITE_ONCE(m->resizing, 0);
	rs_map_touch(m);
	return 0;
}

static_assert(RS_EXTENT_PAGES == RS_MAP_REC_PAGES, "extent page count");
static_assert(sizeof(struct rs_map_rec) == 276, "map record size");

void rs_map_stats(struct rs_map_stats *out)
{
	struct rs_map *m = rs_map;
	unsigned long idx = 0;
	u32 chunks = 0, nodes = 0, free_ext = 0, remote = 0;

	memset(out, 0, sizeof(*out));
	if (!m)
		return;
	rcu_read_lock();
	for (;;) {
		struct rs_chunk *c = xa_find(&m->chunks, &idx, ULONG_MAX, XA_PRESENT);

		if (!c)
			break;
		chunks++;
		free_ext += (u32)atomic_read(&c->free_ext);
		if (!c->retired)
			remote += c->nr_ext;
		if (idx == ULONG_MAX)
			break;
		idx++;
	}
	idx = 0;
	for (;;) {
		struct rs_node *node = xa_find(&m->nodes, &idx, ULONG_MAX, XA_PRESENT);

		if (!node)
			break;
		nodes++;
		if (idx == ULONG_MAX)
			break;
		idx++;
	}
	free_ext += rs_reserve_held(m);
	rcu_read_unlock();
	out->nr_slots = m->nr_slots > U32_MAX ? U32_MAX : (u32)m->nr_slots;
	out->used_slots = (u32)percpu_counter_sum(&m->used_slots);
	out->nr_chunks = chunks;
	out->nr_nodes = nodes;
	out->free_extents = free_ext;
	out->remote_extents = remote;
	out->bound_extents = remote > free_ext ? remote - free_ext : 0;
	out->degraded_slots = (u32)percpu_counter_sum(&m->degraded_slots);
	out->lost_slots = (u32)percpu_counter_sum(&m->lost_slots);
}

#ifdef RS_MAP_TEST
void rs_map_test_set_gen(u32 global_gid, u32 gen)
{
	struct rs_chunk *c;
	struct rs_chunk_key *key;

	if (!rs_map)
		return;
	c = xa_load(&rs_map->chunks, global_gid);
	key = c ? rcu_dereference(c->key) : NULL;
	if (key)
		key->gen = gen;
}
#endif
