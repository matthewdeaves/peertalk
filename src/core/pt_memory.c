/*
 * pt_memory.c -- PeerTalk memory allocation
 *
 * Single contiguous block allocated at init. Zero malloc after init.
 * The peers array is carved from the front of the block, followed by
 * per-peer buffers. Only one allocation is made (Principle V / R14).
 */

#include "pt_internal.h"

/* One block: the peers array, then each peer's buffers in turn. */
int pt_memory_allocate(PT_Context_Internal *ctx)
{
    PT_Sizes sz;
    size_t each;                        /* bytes of buffers per peer */
    unsigned char *block;
    unsigned char *ptr;
    int i;

    sz.max_peers = PT_DEFAULT_MAX_PEERS;
    sz.tcp_recv = PT_DEFAULT_TCP_RECV;
    sz.tcp_send = PT_DEFAULT_TCP_SEND;
    sz.send_buf = 0;
    sz.backlog = PT_DEFAULT_BACKLOG;
    pt_platform_sizes(&sz);

    each = sz.tcp_recv + sz.send_buf + PT_MAX_MESSAGE_SIZE +
           PT_TXQ_SIZE(sz.backlog);
    block = (unsigned char *)pt_sys_alloc(
        (size_t)sz.max_peers * (sizeof(PT_Peer_Internal) + each));
    if (!block) {
        return -1;
    }

    ctx->memory_block = block;
    ctx->max_peers = sz.max_peers;
    ctx->peers = (PT_Peer_Internal *)block;
    ptr = block + (size_t)sz.max_peers * sizeof(PT_Peer_Internal);

    /* the block comes zeroed: only what is not zero is set */
    for (i = 0; i < sz.max_peers; i++, ptr += each) {
        PT_Peer_Internal *p = &ctx->peers[i];

        p->tcp_recv_buf = ptr;
        p->tcp_recv_size = sz.tcp_recv;
        p->tcp_send_buf = sz.send_buf ? ptr + sz.tcp_recv : NULL;
        p->tcp_send_size = sz.tcp_send;
        p->reassembly_buf = ptr + sz.tcp_recv + sz.send_buf;
        p->reassembly_buf_size = PT_MAX_MESSAGE_SIZE;
        p->txq = p->reassembly_buf + PT_MAX_MESSAGE_SIZE;
        p->txq_size = PT_TXQ_SIZE(sz.backlog);
        /* a slot never used must not look like it holds a connection */
        pt_platform_peer_clear(&p->platform_peer);
    }

    return 0;
}

/* The peers are inside the block. */
void pt_memory_free(PT_Context_Internal *ctx)
{
    pt_sys_free(ctx->memory_block);
}
