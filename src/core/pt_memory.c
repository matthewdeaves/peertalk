/*
 * pt_memory.c -- PeerTalk memory allocation
 *
 * Single contiguous block allocated at init. Zero malloc after init.
 * The peers array is carved from the front of the block, followed by
 * per-peer buffers. Only one allocation is made (Principle V / R14).
 */

#include "pt_internal.h"

/* One block: the peers array, then each peer's buffers. */
int pt_memory_allocate(PT_Context_Internal *ctx)
{
    PT_Sizes sz;
    size_t total;
    unsigned char *block;
    unsigned char *ptr;
    int i;

    sz.max_peers = PT_DEFAULT_MAX_PEERS;
    sz.tcp_recv = PT_DEFAULT_TCP_RECV;
    sz.tcp_send = PT_DEFAULT_TCP_SEND;
    sz.send_buf = 0;
    sz.backlog = PT_DEFAULT_BACKLOG;
    pt_platform_sizes(&sz);

    total = (size_t)sz.max_peers *
            (sizeof(PT_Peer_Internal) + sz.tcp_recv + sz.send_buf +
             PT_MAX_MESSAGE_SIZE + PT_TXQ_SIZE(sz.backlog));

    block = (unsigned char *)pt_sys_alloc(total);
    if (!block) {
        return -1;
    }

    ctx->memory_block = block;
    ctx->memory_size = total;
    ctx->max_peers = sz.max_peers;
    ctx->peers = (PT_Peer_Internal *)block;
    ptr = block + (size_t)sz.max_peers * sizeof(PT_Peer_Internal);

    for (i = 0; i < sz.max_peers; i++) {
        ctx->peers[i].in_use = 0;
        ctx->peers[i].state = PT_PEER_DISCONNECTED;

        ctx->peers[i].tcp_recv_buf = ptr;
        ctx->peers[i].tcp_recv_size = sz.tcp_recv;
        ctx->peers[i].tcp_recv_len = 0;
        ptr += sz.tcp_recv;

        ctx->peers[i].tcp_send_buf = sz.send_buf ? ptr : NULL;
        ctx->peers[i].tcp_send_size = sz.tcp_send;
        ptr += sz.send_buf;

        ctx->peers[i].reassembly_buf = ptr;
        ctx->peers[i].reassembly_buf_size = PT_MAX_MESSAGE_SIZE;
        ctx->peers[i].reassembly_total = 0;
        ctx->peers[i].reassembly_received = 0;
        ptr += PT_MAX_MESSAGE_SIZE;

        ctx->peers[i].txq = ptr;
        ctx->peers[i].txq_size = PT_TXQ_SIZE(sz.backlog);
        ptr += PT_TXQ_SIZE(sz.backlog);

        pt_platform_peer_clear(&ctx->peers[i].platform_peer);
    }

    return 0;
}

void pt_memory_free(PT_Context_Internal *ctx)
{
    /* peers array is inside memory_block — just NULL the pointer */
    ctx->peers = NULL;

    if (ctx->memory_block) {
        pt_sys_free(ctx->memory_block);
        ctx->memory_block = NULL;
    }
    ctx->memory_size = 0;
    ctx->max_peers = 0;
    ctx->peer_count = 0;
}
