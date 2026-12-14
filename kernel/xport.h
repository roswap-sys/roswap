/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ROSWAP_XPORT_H
#define _ROSWAP_XPORT_H

#include "map.h"

struct page;
struct rs_link;

/*
 * One posted read or write. The transport copies what it needs before
 * returning; pages stay owned by the caller until rs_xport_done().
 * RDMA posts from the caller and completes in the CQ. TCP queues to a
 * reclaim-safe thread. Both call rs_xport_done() and, on a broken link,
 * rs_xport_link_failed().
 */
#define RS_XIO_OK	0
#define RS_XIO_IO	1
#define RS_XIO_KEY	2

#define RS_XIO_COPY	1
#define RS_XIO_BOUNCE	2
#define RS_XIO_REBUILD	3

struct rs_xio {
	struct page *page[RS_MAX_SEGS];
	u32 npages;
	u32 bytes;
	u64 remote;
	u32 rkey;
	u32 gid;
	u32 gen;
	/* Read pages whose bytes must not land in page[]. */
	u32 omit;
	u8 which;
	u8 read;
	u8 kind;
	void *obj;
	void *aux;
	struct rs_link *link;
};

/* Core, called by a transport from process or softirq context. */
void rs_xport_done(const struct rs_xio *io, int status);
void rs_xport_link_failed(struct rs_link *link);

/* TCP. slot publishes the connection; detach clears it before free. */
int rs_tcp_open(const struct sockaddr_in *dst, u16 node_id, u32 epoch,
		u32 chunk_mb, u16 cpu, u8 purpose, struct rs_link *link,
		void __rcu **slot);
void rs_tcp_detach(void __rcu **slot);
int rs_tcp_submit(void __rcu **slot, const struct rs_xio *io);
int rs_tcp_heartbeat(void __rcu **slot, u64 addr, u32 rkey, void *buf, u32 len);

#endif
