// SPDX-License-Identifier: GPL-2.0
/*
 * TCP transport. One kernel socket per QP, with sk_set_memalloc() so a
 * reclaim-time send can allocate a skb. The provider thread moves the
 * pages; replicas, hedge reads, rebuild and the control plane stay in core.
 */
#define pr_fmt(fmt) "RoSwap: " fmt

#include <linux/highmem.h>
#include <linux/kthread.h>
#include <linux/module.h>
#include <linux/net.h>
#include <linux/rcupdate.h>
#include <linux/refcount.h>
#include <linux/sched/mm.h>
#include <linux/tcp.h>
#include <linux/version.h>
#include <net/sock.h>
#include <net/tcp.h>

#include "roswap.h"
#include "xport.h"

#define RS_TCP_MAGIC	0x52535450u
#define RS_TCP_VERSION	1
#define RS_TCP_READ	1
#define RS_TCP_WRITE	2
#define RS_TCP_HB	3
#define RS_TCP_Q	32

struct rs_tcp_hdr {
	__le32 magic;
	__le32 len;
	__le64 addr;
	__le32 rkey;
	__le16 version;
	u8 op;
	u8 status;
};
static_assert(sizeof(struct rs_tcp_hdr) == 24);

struct rs_tcp_slot {
	struct rs_xio io;
};

struct rs_tcp_conn {
	refcount_t ref;
	struct socket *sock;
	struct task_struct *task;
	struct page *scratch_pg;
	u8 *scratch;
	spinlock_t lock;
	wait_queue_head_t wq;
	struct rs_tcp_slot slot[RS_TCP_Q];
	u16 head;
	u16 tail;
	u16 count;
	bool data;
	bool dead;
};

static void *rs_kmap_page(struct page *page)
{
#if LINUX_VERSION_CODE >= KERNEL_VERSION(5, 11, 0)
	return kmap_local_page(page);
#else
	return kmap_atomic(page);
#endif
}

static void rs_kunmap_page(void *addr)
{
#if LINUX_VERSION_CODE >= KERNEL_VERSION(5, 11, 0)
	kunmap_local(addr);
#else
	kunmap_atomic(addr);
#endif
}

static void rs_tcp_free(struct rs_tcp_conn *c)
{
	if (!c)
		return;
	if (c->sock) {
		sock_release(c->sock);
		c->sock = NULL;
	}
	if (c->scratch_pg) {
		__free_pages(c->scratch_pg, get_order(RS_MAX_SEGS * PAGE_SIZE));
		c->scratch_pg = NULL;
	}
	kfree(c);
}

static void rs_tcp_put(struct rs_tcp_conn *c)
{
	if (c && refcount_dec_and_test(&c->ref))
		rs_tcp_free(c);
}

static struct rs_tcp_conn *rs_tcp_get(void __rcu **slot)
{
	struct rs_tcp_conn *c;

	if (!slot)
		return NULL;
	rcu_read_lock();
	c = rcu_dereference(*slot);
	if (c && !refcount_inc_not_zero(&c->ref))
		c = NULL;
	rcu_read_unlock();
	return c;
}

static int rs_tcp_send(struct socket *sock, const void *buf, size_t len)
{
	while (len) {
		struct kvec iov = {
			.iov_base = (void *)buf,
			.iov_len = len,
		};
		struct msghdr msg = { .msg_flags = MSG_NOSIGNAL };
		int n = kernel_sendmsg(sock, &msg, &iov, 1, len);

		if (n == -EINTR)
			continue;
		if (n <= 0)
			return n ? n : -ECONNRESET;
		buf = (const u8 *)buf + n;
		len -= n;
	}
	return 0;
}

static int rs_tcp_recv(struct socket *sock, void *buf, size_t len)
{
	while (len) {
		struct kvec iov = {
			.iov_base = buf,
			.iov_len = len,
		};
		struct msghdr msg = {};
		int n = kernel_recvmsg(sock, &msg, &iov, 1, len, MSG_WAITALL);

		if (n == -EINTR)
			continue;
		if (n <= 0)
			return n ? n : -ECONNRESET;
		buf = (u8 *)buf + n;
		len -= n;
	}
	return 0;
}

static void rs_tcp_load(const struct rs_xio *io, u8 *dst)
{
	u32 i, off = 0;

	for (i = 0; i < io->npages && off < io->bytes; i++) {
		u32 n = min_t(u32, PAGE_SIZE, io->bytes - off);
		void *src = rs_kmap_page(io->page[i]);

		memcpy(dst + off, src, n);
		rs_kunmap_page(src);
		off += n;
	}
}

static void rs_tcp_store(const struct rs_xio *io, const u8 *src)
{
	u32 i, off = 0;

	for (i = 0; i < io->npages && off < io->bytes; i++) {
		u32 n = min_t(u32, PAGE_SIZE, io->bytes - off);

		if (!(io->omit & (1u << i))) {
			void *dst = rs_kmap_page(io->page[i]);

			memcpy(dst, src + off, n);
			rs_kunmap_page(dst);
		}
		off += n;
	}
}

/* Returns 0 and writes *status. A negative errno means the stream is dead. */
static int rs_tcp_exchange(struct rs_tcp_conn *c, struct rs_xio *io, u8 *status)
{
	struct rs_tcp_hdr hdr = {
		.magic = cpu_to_le32(RS_TCP_MAGIC),
		.len = cpu_to_le32(io->bytes),
		.addr = cpu_to_le64(io->remote),
		.rkey = cpu_to_le32(io->rkey),
		.version = cpu_to_le16(RS_TCP_VERSION),
		.op = io->read ? RS_TCP_READ : RS_TCP_WRITE,
		.status = RS_XIO_OK,
	};
	int ret;

	*status = RS_XIO_IO;
	if (!io->bytes || io->bytes > RS_MAX_SEGS * PAGE_SIZE || !c->scratch)
		return -EINVAL;
	if (!io->read)
		rs_tcp_load(io, c->scratch);
	ret = rs_tcp_send(c->sock, &hdr, sizeof(hdr));
	if (ret)
		return ret;
	if (!io->read) {
		ret = rs_tcp_send(c->sock, c->scratch, io->bytes);
		if (ret)
			return ret;
	}
	ret = rs_tcp_recv(c->sock, &hdr, sizeof(hdr));
	if (ret)
		return ret;
	if (le32_to_cpu(hdr.magic) != RS_TCP_MAGIC ||
	    le16_to_cpu(hdr.version) != RS_TCP_VERSION)
		return -EPROTO;
	*status = hdr.status;
	if (hdr.status != RS_XIO_OK)
		return 0;
	if (!io->read)
		return 0;
	if (le32_to_cpu(hdr.len) != io->bytes)
		return -EPROTO;
	ret = rs_tcp_recv(c->sock, c->scratch, io->bytes);
	if (ret)
		return ret;
	rs_tcp_store(io, c->scratch);
	*status = RS_XIO_OK;
	return 0;
}

static void rs_tcp_drain(struct rs_tcp_conn *c)
{
	for (;;) {
		struct rs_xio io;

		spin_lock(&c->lock);
		if (!c->count) {
			spin_unlock(&c->lock);
			return;
		}
		io = c->slot[c->head].io;
		c->head = (c->head + 1) % RS_TCP_Q;
		c->count--;
		spin_unlock(&c->lock);
		rs_xport_done(&io, RS_XIO_IO);
	}
}

static int rs_tcp_thread(void *arg)
{
	struct rs_tcp_conn *c = arg;
	unsigned int noreclaim = memalloc_noreclaim_save();

	while (!kthread_should_stop()) {
		struct rs_xio io;
		u8 status = RS_XIO_IO;
		int ret;

		spin_lock(&c->lock);
		if (!c->count) {
			bool stop = READ_ONCE(c->dead) || kthread_should_stop();

			spin_unlock(&c->lock);
			if (stop)
				break;
			wait_event(c->wq, ({
				bool ready;

				spin_lock(&c->lock);
				ready = c->count || READ_ONCE(c->dead);
				spin_unlock(&c->lock);
				ready || kthread_should_stop();
			}));
			continue;
		}
		io = c->slot[c->head].io;
		c->head = (c->head + 1) % RS_TCP_Q;
		c->count--;
		if (READ_ONCE(c->dead)) {
			spin_unlock(&c->lock);
			rs_xport_done(&io, RS_XIO_IO);
			continue;
		}
		spin_unlock(&c->lock);
		ret = rs_tcp_exchange(c, &io, &status);
		if (ret) {
			spin_lock(&c->lock);
			WRITE_ONCE(c->dead, true);
			spin_unlock(&c->lock);
			status = RS_XIO_IO;
			pr_err_ratelimited("tcp copy failed: %d\n", ret);
		}
		rs_xport_done(&io, status);
		if (ret)
			break;
	}
	rs_tcp_drain(c);
	memalloc_noreclaim_restore(noreclaim);
	rs_tcp_put(c);
	return 0;
}

static int rs_tcp_handshake(struct rs_tcp_conn *c, u16 node_id, u32 epoch,
			    u32 chunk_mb, u16 cpu, u8 purpose)
{
	struct rs_conn_pdata pdata = {
		.magic = cpu_to_be32(RS_CONN_MAGIC),
		.version = cpu_to_be16(RS_CONN_VERSION),
		.purpose = purpose,
		.cpu = cpu_to_be16(cpu),
		.node_id = cpu_to_be16(node_id),
		.node_epoch = cpu_to_be32(epoch),
		.rsvd2 = { cpu_to_be32(chunk_mb), 0 },
	};
	__le32 status = cpu_to_le32(1);
	int ret;

	ret = rs_tcp_send(c->sock, &pdata, sizeof(pdata));
	if (ret)
		return ret;
	ret = rs_tcp_recv(c->sock, &status, sizeof(status));
	if (ret)
		return ret;
	if (le32_to_cpu(status) != 0)
		return -ECONNREFUSED;
	return 0;
}

int rs_tcp_open(const struct sockaddr_in *dst, u16 node_id, u32 epoch,
		u32 chunk_mb, u16 cpu, u8 purpose, struct rs_link *link,
		void __rcu **slot)
{
	struct rs_tcp_conn *c;
	struct socket *sock;
	int ret;

	(void)link;
	if (!dst || !slot || rcu_access_pointer(*slot))
		return -EINVAL;
	ret = sock_create_kern(&init_net, AF_INET, SOCK_STREAM, IPPROTO_TCP, &sock);
	if (ret)
		return ret;
	sock->sk->sk_sndtimeo = 10 * HZ;
#if LINUX_VERSION_CODE >= KERNEL_VERSION(7, 4, 0)
	ret = kernel_connect(sock, (struct sockaddr_unsized *)dst, sizeof(*dst), 0);
#else
	ret = kernel_connect(sock, (struct sockaddr *)dst, sizeof(*dst), 0);
#endif
	if (ret)
		goto err_sock;
	sock->sk->sk_sndtimeo = 30 * HZ;
	sock->sk->sk_rcvtimeo = 30 * HZ;
	sk_set_memalloc(sock->sk);
	tcp_sock_set_nodelay(sock->sk);

	c = kzalloc(sizeof(*c), GFP_KERNEL);
	if (!c) {
		ret = -ENOMEM;
		goto err_sock;
	}
	refcount_set(&c->ref, 1);
	c->sock = sock;
	c->data = purpose != RS_QP_HB;
	spin_lock_init(&c->lock);
	init_waitqueue_head(&c->wq);
	ret = rs_tcp_handshake(c, node_id, epoch, chunk_mb, cpu, purpose);
	if (ret)
		goto err_conn;
	if (c->data) {
		c->scratch_pg = alloc_pages(GFP_KERNEL,
					    get_order(RS_MAX_SEGS * PAGE_SIZE));
		if (!c->scratch_pg) {
			ret = -ENOMEM;
			goto err_conn;
		}
		c->scratch = page_address(c->scratch_pg);
		if (!c->scratch) {
			ret = -ENOMEM;
			goto err_conn;
		}
		refcount_inc(&c->ref);
		c->task = kthread_create(rs_tcp_thread, c, "roswap-tcp");
		if (IS_ERR(c->task)) {
			ret = PTR_ERR(c->task);
			c->task = NULL;
			refcount_dec(&c->ref);
			goto err_conn;
		}
		wake_up_process(c->task);
	}
	rcu_assign_pointer(*slot, c);
	return 0;

err_conn:
	rs_tcp_free(c);
	return ret;
err_sock:
	sock_release(sock);
	return ret;
}

void rs_tcp_detach(void __rcu **slot)
{
	struct rs_tcp_conn *c;

	if (!slot)
		return;
	c = rcu_dereference_protected(*slot, true);
	if (!c)
		return;
	rcu_assign_pointer(*slot, NULL);
	synchronize_rcu();
	spin_lock(&c->lock);
	WRITE_ONCE(c->dead, true);
	spin_unlock(&c->lock);
	if (c->sock)
		kernel_sock_shutdown(c->sock, SHUT_RDWR);
	wake_up(&c->wq);
	if (c->task) {
		kthread_stop(c->task);
		c->task = NULL;
	}
	rs_tcp_put(c);
}

int rs_tcp_submit(void __rcu **slot, const struct rs_xio *io)
{
	struct rs_tcp_conn *c;
	int ret = 0;

	if (!io)
		return -EINVAL;
	c = rs_tcp_get(slot);
	if (!c)
		return -ENODEV;
	spin_lock(&c->lock);
	if (READ_ONCE(c->dead) || !c->data)
		ret = -ENODEV;
	else if (c->count >= RS_TCP_Q)
		ret = -EAGAIN;
	else {
		c->slot[c->tail].io = *io;
		c->tail = (c->tail + 1) % RS_TCP_Q;
		c->count++;
	}
	spin_unlock(&c->lock);
	if (!ret)
		wake_up(&c->wq);
	rs_tcp_put(c);
	return ret;
}

int rs_tcp_heartbeat(void __rcu **slot, u64 addr, u32 rkey, void *buf, u32 len)
{
	struct rs_tcp_conn *c;
	struct rs_tcp_hdr hdr = {
		.magic = cpu_to_le32(RS_TCP_MAGIC),
		.len = cpu_to_le32(len),
		.addr = cpu_to_le64(addr),
		.rkey = cpu_to_le32(rkey),
		.version = cpu_to_le16(RS_TCP_VERSION),
		.op = RS_TCP_HB,
	};
	int ret;

	if (!buf || !len || len > PAGE_SIZE)
		return -EINVAL;
	c = rs_tcp_get(slot);
	if (!c)
		return -ENODEV;
	if (READ_ONCE(c->dead) || c->data) {
		rs_tcp_put(c);
		return -ENODEV;
	}
	ret = rs_tcp_send(c->sock, &hdr, sizeof(hdr));
	if (!ret)
		ret = rs_tcp_recv(c->sock, &hdr, sizeof(hdr));
	if (!ret && (le32_to_cpu(hdr.magic) != RS_TCP_MAGIC ||
		     hdr.status != RS_XIO_OK || le32_to_cpu(hdr.len) != len))
		ret = -EIO;
	if (!ret)
		ret = rs_tcp_recv(c->sock, buf, len);
	rs_tcp_put(c);
	return ret;
}
