/*
 * pt_messaging.c -- PeerTalk message framing, chunking, reassembly
 *
 * Implements PT_Send, PT_Broadcast, TCP frame parsing, chunked
 * message reassembly, and UDP fast message handling.
 */

#include "pt_internal.h"

/* ------------------------------------------------------------------ */
/* Internal: outbound reliable queue                                   */
/* ------------------------------------------------------------------ */

/* Offer queued bytes to the transport.  Never blocks and never calls the
   application: a broken link only sets tx_failed. */
void pt_txq_flush(PT_Context_Internal *ctx, PT_Peer_Internal *peer)
{
    while (peer->txq_len > 0 && !peer->tx_failed) {
        size_t run = peer->txq_size - peer->txq_head;
        long took;

        if (run > peer->txq_len) run = peer->txq_len;
        took = ctx->platform_ops->tcp_send(ctx, peer,
                                           peer->txq + peer->txq_head, run);
        if (took < 0) {
            peer->tx_failed = 1;
            break;
        }
        if (took == 0) break;
        peer->last_tcp_send = ctx->current_time;
        peer->txq_head += (size_t)took;
        if (peer->txq_head == peer->txq_size) peer->txq_head = 0;
        peer->txq_len -= (size_t)took;
        if ((size_t)took < run) break;
    }
    if (peer->txq_len == 0) peer->txq_head = 0;
}

void pt_parting_begin(PT_Parting *p, const PT_Context_Internal *ctx,
                      const PT_Peer_Internal *peer)
{
    p->peer = peer;
    p->head = peer->txq_head;
    p->left = peer->txq_len;
    p->since = ctx->current_time;
}

size_t pt_parting_next(const PT_Parting *p, const unsigned char **buf)
{
    size_t run = p->peer->txq_size - p->head;

    if (run > p->left) run = p->left;
    *buf = p->peer->txq + p->head;
    return run;
}

void pt_parting_took(PT_Parting *p, size_t n)
{
    p->head += n;
    if (p->head >= p->peer->txq_size) p->head -= p->peer->txq_size;
    p->left -= n;
}

int pt_parting_over(const PT_Parting *p, const PT_Context_Internal *ctx)
{
    if (PT_ELAPSED(ctx->current_time, p->since) >= PT_TCP_TIMEOUT) return 1;
    return p->left > 0 && (p->peer->state == PT_PEER_CONNECTED ||
                           p->peer->connect_start > 0);
}

/* Append to the ring.  The caller has checked the space. */
static void txq_put(PT_Peer_Internal *peer, const void *data, size_t len)
{
    size_t tail = peer->txq_head + peer->txq_len;
    size_t run;

    if (len == 0) return;
    if (tail >= peer->txq_size) tail -= peer->txq_size;
    run = peer->txq_size - tail;
    if (run > len) run = len;
    memcpy(peer->txq + tail, data, run);
    if (len > run) {
        memcpy(peer->txq, (const unsigned char *)data + run, len - run);
    }
    peer->txq_len += len;
}

static void queue_frame(PT_Peer_Internal *peer, unsigned char type,
                        unsigned char flags, unsigned short seq,
                        unsigned short total,
                        const void *payload, size_t payload_len)
{
    unsigned char hdr[PT_TCP_CHUNK_HEADER];

    hdr[0] = (unsigned char)((payload_len >> 8) & 0xFF);
    hdr[1] = (unsigned char)(payload_len & 0xFF);
    hdr[2] = type;
    hdr[3] = flags;
    hdr[4] = (unsigned char)((seq >> 8) & 0xFF);
    hdr[5] = (unsigned char)(seq & 0xFF);
    hdr[6] = (unsigned char)((total >> 8) & 0xFF);
    hdr[7] = (unsigned char)(total & 0xFF);

    txq_put(peer, hdr, (flags & PT_CHUNK_FLAG) ? PT_TCP_CHUNK_HEADER
                                               : PT_TCP_HEADER_SIZE);
    txq_put(peer, payload, payload_len);
}

/* Queue one whole reliable message (chunked if it needs to be), then push
   as much as the transport will take.  A message is queued completely or
   not at all.  A queue too full to hold it means the peer has stopped
   keeping up: the link is failed rather than the message dropped. */
static PT_Status send_reliable(PT_Context_Internal *ctx,
                               PT_Peer_Internal *peer, unsigned char type,
                               const void *data, size_t len)
{
    const unsigned char *src = (const unsigned char *)data;
    size_t max_single = peer->tcp_send_size - PT_TCP_HEADER_SIZE;
    size_t max_chunk = peer->tcp_send_size - PT_TCP_CHUNK_HEADER;
    size_t chunks = 1;
    size_t wire;
    unsigned short seq;

    if (peer->tx_failed) return PT_ERR_SEND_FAILED;

    if (len > peer->txq_size) return PT_ERR_SEND_FAILED;
    if (len > max_single) chunks = (len + max_chunk - 1) / max_chunk;
    wire = len + chunks * (len > max_single ? PT_TCP_CHUNK_HEADER
                                            : PT_TCP_HEADER_SIZE);
    if (wire > peer->txq_size) return PT_ERR_SEND_FAILED; /* can never fit */

    if (wire > peer->txq_size - peer->txq_len) pt_txq_flush(ctx, peer);
    if (wire > peer->txq_size - peer->txq_len) {
        CLOG_WARN("Send queue full for %s, dropping the link", peer->name);
        peer->tx_failed = 1;
        return PT_ERR_SEND_FAILED;
    }

    if (len <= max_single) {
        queue_frame(peer, type, 0, 0, 0, data, len);
    } else {
        for (seq = 0; seq < (unsigned short)chunks; seq++) {
            size_t n = len > max_chunk ? max_chunk : len;
            queue_frame(peer, type, PT_CHUNK_FLAG, seq,
                        (unsigned short)chunks, src, n);
            src += n;
            len -= n;
        }
    }

    pt_txq_flush(ctx, peer);
    return peer->tx_failed ? PT_ERR_SEND_FAILED : PT_OK;
}

/* ------------------------------------------------------------------ */
/* Internal: TCP keepalive and goodbye (zero-payload frames)           */
/* ------------------------------------------------------------------ */

void pt_messaging_send_keepalive(PT_Context_Internal *ctx,
                                 PT_Peer_Internal *peer)
{
    /* Queued data keeps the link alive by itself. */
    if (peer->txq_len > 0) return;
    send_reliable(ctx, peer, PT_MSG_TYPE_KEEPALIVE, NULL, 0);
}

void pt_messaging_send_goodbye(PT_Context_Internal *ctx,
                               PT_Peer_Internal *peer)
{
    send_reliable(ctx, peer, PT_MSG_TYPE_GOODBYE, NULL, 0);
}

/* ------------------------------------------------------------------ */
/* Public API: PT_Send                                                 */
/* ------------------------------------------------------------------ */

PT_Status PT_Send(PT_Context *pub_ctx, PT_Peer *pub_peer,
                  unsigned char type, const void *data, size_t len)
{
    PT_Context_Internal *ctx = (PT_Context_Internal *)pub_ctx;
    PT_Peer_Internal *peer = (PT_Peer_Internal *)pub_peer;
    PT_Transport transport;

    if (!ctx || !peer) return PT_ERR_INVALID_ARG;
    if (!data && len > 0) return PT_ERR_INVALID_ARG;
    if (peer->state != PT_PEER_CONNECTED) return PT_ERR_NOT_CONNECTED;

    transport = ctx->message_types[type];

    if (transport == PT_RELIABLE) {
        return send_reliable(ctx, peer, type, data, len);
    } else {
        /* UDP (PT_FAST) path — build header in ctx->udp_send_buf
         * (R48: moved from stack to context to avoid 68k stack
         * overflow on Mac SE with ~8KB application stack) */
        unsigned char *buf = ctx->udp_send_buf;

        if (len > PT_UDP_MTU_SAFE) return PT_ERR_SEND_FAILED;

        buf[0] = (unsigned char)((len >> 8) & 0xFF);
        buf[1] = (unsigned char)(len & 0xFF);
        buf[2] = type;

        if (len > 0) {
            memcpy(buf + PT_UDP_HEADER_SIZE, data, len);
        }

        return ctx->platform_ops->udp_send(ctx, peer,
                                            PT_UDP_MSG_PORT,
                                            buf,
                                            PT_UDP_HEADER_SIZE + len);
    }
}

/* ------------------------------------------------------------------ */
/* Public API: PT_Broadcast                                            */
/* ------------------------------------------------------------------ */

PT_Status PT_Broadcast(PT_Context *pub_ctx, unsigned char type,
                       const void *data, size_t len)
{
    PT_Context_Internal *ctx = (PT_Context_Internal *)pub_ctx;
    int i;
    int attempted = 0;
    int succeeded = 0;

    if (!ctx) return PT_ERR_INVALID_ARG;

    for (i = 0; i < ctx->max_peers; i++) {
        if (ctx->peers[i].in_use &&
            ctx->peers[i].state == PT_PEER_CONNECTED) {
            PT_Status st = PT_Send(pub_ctx,
                                   (PT_Peer *)&ctx->peers[i],
                                   type, data, len);
            attempted = 1;
            if (st == PT_OK) succeeded = 1;
        }
    }

    if (!attempted) return PT_OK;
    return succeeded ? PT_OK : PT_ERR_SEND_FAILED;
}

/* ------------------------------------------------------------------ */
/* Internal: TCP frame parsing and dispatch                            */
/* ------------------------------------------------------------------ */

/* What to do after looking at the front of the receive buffer. */
#define PT_FRAME_CONSUME  0   /* drop it and look at the next */
#define PT_FRAME_STOP     1   /* incomplete, or the peer is gone */
#define PT_FRAME_OVERSIZE 2   /* it can never fit */

/* Add the chunk at the front of the receive buffer to the message being
   reassembled, and deliver it when complete.  Returns 0 if the link was
   dropped. */
static int append_chunk(PT_Context_Internal *ctx, PT_Peer_Internal *peer,
                        unsigned char msg_type, unsigned short seq,
                        unsigned short total, size_t chunk_payload)
{
    /* Per-chunk bounds check against reassembly buffer */
    size_t offset = (size_t)seq * peer->reassembly_stride;

    if (offset + chunk_payload <=
        peer->reassembly_buf_size) {
        memcpy(peer->reassembly_buf + offset,
               peer->tcp_recv_buf + PT_TCP_CHUNK_HEADER,
               chunk_payload);
        peer->reassembly_received++;
        peer->reassembly_timer = ctx->current_time;
    } else {
        /* The message can never be delivered: say so to both
           ends rather than lose it quietly. */
        pt_fire_error(ctx, peer, PT_ERR_NO_ROOM,
                      "Reassembly buffer too small");
        pt_handle_peer_disconnect(ctx, peer,
                                  PT_DISCONNECT_ERROR);
        return 0;
    }

    /* Check if complete (guard >0 prevents false
       match after error path resets both to 0) */
    if (peer->reassembly_received > 0 &&
        peer->reassembly_received ==
        peer->reassembly_total) {
        /* Total size = (N-1) full chunks + last chunk */
        size_t total_len = (size_t)(total - 1) *
                           peer->reassembly_stride +
                           chunk_payload;

        if (ctx->callbacks.on_message[msg_type]) {
            ctx->callbacks.on_message[msg_type](
                (PT_Peer *)peer,
                peer->reassembly_buf,
                total_len,
                ctx->callbacks.on_message_data[msg_type]);
        }
        peer->reassembly_total = 0;
        peer->reassembly_received = 0;
    }
    return 1;
}

/* Drop a partial message that this chunk does not continue. */
static void check_chunk_order(PT_Peer_Internal *peer, unsigned char msg_type,
                              unsigned short seq, unsigned short total,
                              size_t chunk_payload)
{
    /* TCP is ordered and the sender emits chunks 0..total-1 in
       order, so accept only the next expected chunk of the SAME
       message: seq == received, total unchanged, every non-final
       chunk exactly one stride long and the last no longer.
       Anything else (forged total, duplicate, gap) is a protocol
       violation: drop the partial message rather than deliver a
       wrong length or a hole. */
    if (peer->reassembly_total > 0 && seq != 0 &&
        (seq != peer->reassembly_received ||
         total != peer->reassembly_total ||
         msg_type != peer->reassembly_type ||
         (seq == total - 1 ?
              chunk_payload > peer->reassembly_stride :
              chunk_payload != peer->reassembly_stride))) {
        CLOG_WARN("Bad chunk sequence from %s, dropping message",
                  peer->name);
        peer->reassembly_total = 0;
        peer->reassembly_received = 0;
    }
}

/* One chunk of a large message (8-byte header). */
static int process_chunk(PT_Context_Internal *ctx, PT_Peer_Internal *peer,
                         size_t chunk_payload, size_t *frame_size)
{
    unsigned char msg_type = peer->tcp_recv_buf[2];
    unsigned short seq, total;

    if (peer->tcp_recv_len < PT_TCP_CHUNK_HEADER) return PT_FRAME_STOP;

    seq = (unsigned short)(
        ((unsigned short)peer->tcp_recv_buf[4] << 8) |
        (unsigned short)peer->tcp_recv_buf[5]);
    total = (unsigned short)(
        ((unsigned short)peer->tcp_recv_buf[6] << 8) |
        (unsigned short)peer->tcp_recv_buf[7]);

    *frame_size = PT_TCP_CHUNK_HEADER + chunk_payload;

    if (*frame_size > peer->tcp_recv_size) return PT_FRAME_OVERSIZE;
    if (peer->tcp_recv_len < *frame_size) return PT_FRAME_STOP;

    if (seq == 0) {
        /* First chunk -- record stride (the first chunk's
           payload length, which reflects the SENDER's buffer
           size and may differ from ours on cross-platform
           connections). */
        peer->reassembly_type = msg_type;
        peer->reassembly_total = total;
        peer->reassembly_received = 0;
        peer->reassembly_timer = ctx->current_time;
        peer->reassembly_stride = chunk_payload;
    }

    check_chunk_order(peer, msg_type, seq, total, chunk_payload);

    if (peer->reassembly_total > 0 && seq < total &&
        msg_type == peer->reassembly_type) {
        if (!append_chunk(ctx, peer, msg_type, seq, total, chunk_payload)) {
            return PT_FRAME_STOP;
        }
    }
    return PT_FRAME_CONSUME;
}

/* Drop the frame at the front of the receive buffer. */
static void consume_frame(PT_Peer_Internal *peer, size_t frame_size)
{
    size_t remaining = peer->tcp_recv_len - frame_size;
    if (remaining > 0) {
        memmove(peer->tcp_recv_buf, peer->tcp_recv_buf + frame_size,
                remaining);
    }
    peer->tcp_recv_len = remaining;
}

/* One ordinary frame (4-byte header). */
static int process_frame(PT_Context_Internal *ctx, PT_Peer_Internal *peer,
                         size_t payload_len, size_t *frame_size)
{
    unsigned char msg_type = peer->tcp_recv_buf[2];

    *frame_size = PT_TCP_HEADER_SIZE + payload_len;

    if (*frame_size > peer->tcp_recv_size) return PT_FRAME_OVERSIZE;
    if (peer->tcp_recv_len < *frame_size) return PT_FRAME_STOP;

    /* Internal frame types: keepalive (254) has no callback and is
       silently consumed (receipt already updated last_tcp_activity; the
       whole declared frame goes, so a non-zero length cannot desync the
       stream); goodbye (255) disconnects. */
    if (msg_type == PT_MSG_TYPE_KEEPALIVE) return PT_FRAME_CONSUME;

    if (msg_type == PT_MSG_TYPE_GOODBYE) {
        consume_frame(peer, *frame_size);
        pt_handle_peer_disconnect(ctx, peer, PT_QUIT);
        return PT_FRAME_STOP;
    }

    /* Dispatch message callback */
    if (ctx->callbacks.on_message[msg_type]) {
        ctx->callbacks.on_message[msg_type](
            (PT_Peer *)peer,
            peer->tcp_recv_buf + PT_TCP_HEADER_SIZE,
            payload_len,
            ctx->callbacks.on_message_data[msg_type]);
    }
    return PT_FRAME_CONSUME;
}

void pt_messaging_process_tcp_data(PT_Context_Internal *ctx,
                                   PT_Peer_Internal *peer)
{
    while (peer->tcp_recv_len >= PT_TCP_HEADER_SIZE) {
        size_t payload_len, frame_size = 0;
        int next;

        payload_len = (size_t)(unsigned short)(
            ((unsigned short)peer->tcp_recv_buf[0] << 8) |
            (unsigned short)peer->tcp_recv_buf[1]);

        if (peer->tcp_recv_buf[3] & PT_CHUNK_FLAG) {
            next = process_chunk(ctx, peer, payload_len, &frame_size);
        } else {
            next = process_frame(ctx, peer, payload_len, &frame_size);
        }

        if (next == PT_FRAME_STOP) return;
        if (next == PT_FRAME_OVERSIZE) {
            /* the stream would stall here for ever */
            CLOG_WARN("Oversize frame from %s", peer->name);
            pt_fire_error(ctx, peer, PT_ERR_NO_ROOM,
                          "Incoming frame too large");
            pt_handle_peer_disconnect(ctx, peer, PT_DISCONNECT_ERROR);
            return;
        }

        /* A message callback may have called PT_Disconnect, which clears
           the receive buffer: stop rather than subtract a frame that is
           no longer there (size_t underflow) or dispatch stale frames. */
        if (peer->tcp_recv_len < frame_size) return;
        consume_frame(peer, frame_size);
    }
}

/* ------------------------------------------------------------------ */
/* Internal: UDP message processing                                    */
/* ------------------------------------------------------------------ */

void pt_messaging_process_udp_data(PT_Context_Internal *ctx,
                                   const void *data, size_t len,
                                   unsigned long source_ip)
{
    const unsigned char *pkt = (const unsigned char *)data;
    unsigned short payload_len;
    unsigned char msg_type;
    PT_Peer_Internal *peer;

    if (len < PT_UDP_HEADER_SIZE) return;

    payload_len = (unsigned short)(
        ((unsigned short)pkt[0] << 8) | (unsigned short)pkt[1]);
    msg_type = pkt[2];

    if (PT_UDP_HEADER_SIZE + (size_t)payload_len > len) return;

    /* Find sender peer */
    peer = pt_find_peer_by_ip(ctx, source_ip);
    if (!peer || peer->state != PT_PEER_CONNECTED) return;

    if (payload_len > sizeof(ctx->udp_rx.b)) return;

    if (ctx->callbacks.on_message[msg_type]) {
        memcpy(ctx->udp_rx.b, pkt + PT_UDP_HEADER_SIZE, payload_len);
        ctx->callbacks.on_message[msg_type](
            (PT_Peer *)peer,
            ctx->udp_rx.b,
            (size_t)payload_len,
            ctx->callbacks.on_message_data[msg_type]);
    }
}

/* ------------------------------------------------------------------ */
/* Internal: Reassembly timeout check                                  */
/* ------------------------------------------------------------------ */

void pt_messaging_check_reassembly_timeouts(PT_Context_Internal *ctx)
{
    int i;

    for (i = 0; i < ctx->max_peers; i++) {
        if (!ctx->peers[i].in_use) continue;
        if (ctx->peers[i].reassembly_total == 0) continue;

        ctx->peers[i].reassembly_timer =
            pt_clamp_stamp(ctx->peers[i].reassembly_timer, ctx->current_time);
        if (PT_ELAPSED(ctx->current_time, ctx->peers[i].reassembly_timer) >=
            PT_REASSEMBLY_TIMEOUT) {
            CLOG_WARN("Reassembly timeout for peer %s",
                      ctx->peers[i].name);
            ctx->peers[i].reassembly_total = 0;
            ctx->peers[i].reassembly_received = 0;
            pt_handle_peer_disconnect(ctx, &ctx->peers[i],
                                      PT_DISCONNECT_ERROR);
        }
    }
}
