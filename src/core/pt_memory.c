/*
 * pt_memory.c -- PeerTalk memory allocation
 *
 * Single contiguous block allocated at init. Zero malloc after init.
 * The peers array is carved from the front of the block, followed by
 * per-peer buffers. Only one allocation is made (Principle V / R14).
 */

#include "pt_internal.h"

size_t pt_link_bytes(const PT_Sizes *s)
{
    return s->tcp_recv + s->send_buf + PT_MAX_MESSAGE_SIZE +
           PT_TXQ_SIZE(s->backlog);
}

/* One block: the peers array, then a set of buffers for each link. */
int pt_memory_allocate(PT_Context_Internal *ctx)
{
    PT_Sizes sz;
    size_t each;                        /* bytes of buffers per peer */
    unsigned char *block;
    unsigned char *ptr;
    int records;
    int i;

    sz.max_peers = PT_MAX_PEERS;
    sz.max_known = 0;   /* mull-ignore: cxx_assign_const, under max_peers either way */
    sz.tcp_recv = PT_DEFAULT_TCP_RECV;
    sz.tcp_send = PT_DEFAULT_TCP_SEND;
    sz.send_buf = 0;
    sz.backlog = PT_DEFAULT_BACKLOG;
    pt_platform_sizes(&sz);

    each = pt_link_bytes(&sz);
    /* equal or greater: the same number */
    records = sz.max_known > sz.max_peers ? sz.max_known : sz.max_peers;   /* mull-ignore: cxx_gt_to_ge */
    block = (unsigned char *)pt_sys_alloc(
        (size_t)records * sizeof(PT_Peer_Internal) +
        (size_t)sz.max_peers * each);
    if (!block) {
        return -1;
    }

    ctx->memory_block = block;
    ctx->max_peers = records;
    ctx->max_links = sz.max_peers;
    ctx->peers = (PT_Peer_Internal *)block;
    ptr = block + (size_t)records * sizeof(PT_Peer_Internal);

    /* the records start as zero, the buffers as they come */
    memset(block, 0, (size_t)records * sizeof(PT_Peer_Internal));
    for (i = 0; i < records; i++) {
        PT_Peer_Internal *p = &ctx->peers[i];

        p->tcp_recv_size = sz.tcp_recv;
        p->tcp_send_size = sz.tcp_send;
        p->reassembly_buf_size = PT_MAX_MESSAGE_SIZE;
        p->txq_size = PT_TXQ_SIZE(sz.backlog);
        if (i < sz.max_peers) {
            p->tcp_recv_buf = ptr;
            p->tcp_send_buf = sz.send_buf ? ptr + sz.tcp_recv : NULL;
            p->reassembly_buf = ptr + sz.tcp_recv + sz.send_buf;
            p->txq = p->reassembly_buf + PT_MAX_MESSAGE_SIZE;
            ptr += each;
        }
        /* a slot never used must not look like it holds a connection */
        pt_platform_peer_clear(&p->platform_peer);
    }

    return 0;
}

/* No link, no dial and no close of its own: nothing reads or writes this
   record's buffers. */
static int buffers_idle(const PT_Peer_Internal *p)
{
    if (p->txq_holder) return 0;
    return !p->in_use || (p->state != PT_PEER_CONNECTED &&
                          p->connect_start == 0 && !p->dial_held);
}

int pt_memory_lend(PT_Context_Internal *ctx, PT_Peer_Internal *to)
{
    PT_Peer_Internal *from = NULL;
    int i;

    if (to->tcp_recv_buf) return 1;
    /* an unused record before one that may want its link back */
    for (i = 0; i < ctx->max_peers; i++) {
        PT_Peer_Internal *p = &ctx->peers[i];
        if (p->tcp_recv_buf && buffers_idle(p) && (!from || !p->in_use)) {
            from = p;
        }
    }
    if (!from) return 0;

    to->tcp_recv_buf = from->tcp_recv_buf;
    to->tcp_send_buf = from->tcp_send_buf;
    to->reassembly_buf = from->reassembly_buf;
    to->txq = from->txq;
    from->tcp_recv_buf = NULL;
    from->tcp_send_buf = NULL;
    from->reassembly_buf = NULL;
    from->txq = NULL;
    return 1;
}

int pt_memory_closing(const PT_Context_Internal *ctx)
{
    int i;

    for (i = 0; i < ctx->max_peers; i++) {
        const PT_Peer_Internal *p = &ctx->peers[i];
        if (p->txq_holder && p->tcp_recv_buf &&
            p->state != PT_PEER_CONNECTED) return 1;
    }
    return 0;
}

/* The peers are inside the block. */
void pt_memory_free(PT_Context_Internal *ctx)
{
    pt_sys_free(ctx->memory_block);
}
