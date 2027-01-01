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
        size_t run = pt_at_most(peer->txq_size - peer->txq_head,
                                peer->txq_len);
        long took;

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
    /* so the next message is in one piece: one send, not two */
    if (peer->txq_len == 0) peer->txq_head = 0;
    else ctx->tx_dirty = 1;             /* PT_Poll has something to do */
}

void pt_parting_begin(PT_Parting *p, PT_Peer_Internal *peer)
{
    peer->txq_holder = p;
    p->peer = peer;
    p->head = peer->txq_head;
    p->left = peer->txq_len;
    p->since = pt_platform_time();  /* PT_Disconnect may be long after a poll */
}

size_t pt_parting_next(const PT_Parting *p, const unsigned char **buf)
{
    *buf = p->peer->txq + p->head;
    return pt_at_most(p->peer->txq_size - p->head, p->left);
}

void pt_parting_took(PT_Parting *p, size_t n)
{
    p->head += n;
    if (p->head >= p->peer->txq_size) p->head -= p->peer->txq_size;
    p->left -= n;
}

void pt_parting_release(const PT_Parting *p)
{
    /* a later close of this peer may hold the memory by now */
    if (p->peer->txq_holder == p) p->peer->txq_holder = NULL;
}

int pt_parting_over(PT_Parting *p, const PT_Context_Internal *ctx)
{
    if (pt_age(&p->since, ctx->current_time) >= PT_TCP_TIMEOUT) return 1;
    return p->left > 0 && p->peer->txq_holder != p;
}

/* Append to the ring.  The caller has checked the space.  (gcc -fanalyzer
   calls data unset here: it loses that a frame with no payload, whose
   pointer is NULL, has left at len == 0.) */
static void txq_put(PT_Peer_Internal *peer, const void *data, size_t len)
{
    size_t tail = peer->txq_head + peer->txq_len;
    size_t run;

    if (len == 0) return;
    if (tail >= peer->txq_size) tail -= peer->txq_size;   /* mull-ignore: cxx_ge_to_gt, at the end the first copy is empty */
    run = pt_at_most(len, peer->txq_size - tail);
    memcpy(peer->txq + tail, data, run);
    if (len > run) {    /* mull-ignore: cxx_gt_to_ge, copying nothing */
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

/* The bytes a message of len takes in the queue, and its number of frames. */
static size_t wire_size(const PT_Peer_Internal *peer, size_t len,
                        size_t *chunks)
{
    size_t max_single = peer->tcp_send_size - PT_TCP_HEADER_SIZE;
    size_t max_chunk = peer->tcp_send_size - PT_TCP_CHUNK_HEADER;

    if (len <= max_single) {
        *chunks = 1;
        return len + PT_TCP_HEADER_SIZE;
    }
    *chunks = (len + max_chunk - 1) / max_chunk;
    return len + *chunks * PT_TCP_CHUNK_HEADER;
}

/* Room for wire bytes, after offering the transport what is queued? */
static int txq_room(PT_Context_Internal *ctx, PT_Peer_Internal *peer,
                    size_t wire)
{
    if (wire > peer->txq_size - peer->txq_len) pt_txq_flush(ctx, peer);
    return wire <= peer->txq_size - peer->txq_len;
}

/* The same for a message of the application's, which always leaves room
   behind it for a goodbye (a frame with nothing in it). */
static int room_for(PT_Context_Internal *ctx, PT_Peer_Internal *peer,
                    size_t len)
{
    size_t chunks;

    return txq_room(ctx, peer,
                    wire_size(peer, len, &chunks) + PT_TCP_HEADER_SIZE);
}

/* Queue one whole reliable message (chunked if it needs to be), then push
   as much as the transport will take.  A message is queued completely or
   not at all; a queue with no room for it says so and costs nothing. */
static PT_Status send_reliable(PT_Context_Internal *ctx,
                               PT_Peer_Internal *peer, unsigned char type,
                               const void *data, size_t len)
{
    const unsigned char *src = (const unsigned char *)data;
    size_t max_chunk = peer->tcp_send_size - PT_TCP_CHUNK_HEADER;
    size_t chunks;
    size_t wire;
    unsigned short seq;
    int room;

    if (len > PT_MAX_MESSAGE_SIZE) return PT_ERR_TOO_LONG;
    if (peer->tx_failed) return PT_ERR_SEND_FAILED;
    wire = wire_size(peer, len, &chunks);
    /* a goodbye may take the room room_for() leaves behind a message */
    room = txq_room(ctx, peer, type == PT_MSG_TYPE_GOODBYE
                                   ? wire : wire + PT_TCP_HEADER_SIZE);
    if (peer->tx_failed) return PT_ERR_SEND_FAILED;
    if (!room) return PT_ERR_QUEUE_FULL;

    if (chunks == 1 && wire == len + PT_TCP_HEADER_SIZE) {
        queue_frame(peer, type, 0, 0, 0, data, len);
    } else {
        for (seq = 0; seq < (unsigned short)chunks; seq++) {
            size_t n = pt_at_most(len, max_chunk);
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

/* A 2.0 keepalive carries six bytes, so that its sender is known for 2.0
   and can be sent to less often.  They are zero, which says nothing: a later
   version may put something there.  1.14 sends none and skips them. */
void pt_messaging_send_keepalive(PT_Context_Internal *ctx,
                                 PT_Peer_Internal *peer)
{
    static const unsigned char p[PT_KEEPALIVE_SIZE] = {0};

    /* Queued data keeps the link alive by itself. */
    if (peer->txq_len > 0) return;
    send_reliable(ctx, peer, PT_MSG_TYPE_KEEPALIVE, p, sizeof(p));
}

/* The first frame on a link we dialled: a keepalive whose payload is our
   name, NUL-padded to its full 32 bytes, so that the far end has it though he never heard us.  1.14 skips it.
   Only the caller sends it: he has the other's name, or he could not have
   called. */
void pt_messaging_send_hello(PT_Context_Internal *ctx,
                             PT_Peer_Internal *peer)
{
    send_reliable(ctx, peer, PT_MSG_TYPE_KEEPALIVE, ctx->name,
                  sizeof(ctx->name));
}

void pt_messaging_send_goodbye(PT_Context_Internal *ctx,
                               PT_Peer_Internal *peer)
{
    send_reliable(ctx, peer, PT_MSG_TYPE_GOODBYE, NULL, 0);
}

/* The datagram send_fast() left in ctx->udp_send_buf, to one more peer */
static PT_Status send_built(PT_Context_Internal *ctx, PT_Peer_Internal *peer,
                            size_t len)
{
    peer->last_fast = ctx->current_time;
    return ctx->platform_ops->udp_send(ctx, peer, PT_UDP_MSG_PORT,
                                       ctx->udp_send_buf + 1,
                                       PT_UDP_HEADER_SIZE + len);
}

/* A PT_FAST message: one datagram.  It is built in ctx->udp_send_buf, not on
   the stack: a Mac SE application has about 8 KB of stack. */
static PT_Status send_fast(PT_Context_Internal *ctx, PT_Peer_Internal *peer,
                           unsigned char type, const void *data, size_t len)
{
    /* one in: the payload starts even, and goes in by long words */
    unsigned char *buf = ctx->udp_send_buf + 1;

    if (len > PT_MAX_FAST_SIZE) return PT_ERR_TOO_LONG;

    buf[0] = (unsigned char)((len >> 8) & 0xFF);
    buf[1] = (unsigned char)(len & 0xFF);
    buf[2] = type;
    /* data may be NULL with nothing to copy; copying nothing changes nothing */
    if (len > 0) memcpy(buf + PT_UDP_HEADER_SIZE, data, len);   /* mull-ignore: cxx_gt_to_ge */

    return send_built(ctx, peer, len);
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
    if (type == PT_MSG_TYPE_GOODBYE || type == PT_MSG_TYPE_KEEPALIVE) {
        return PT_ERR_INVALID_ARG;
    }
    if (!PT_LINK_UP(peer)) return PT_ERR_NOT_CONNECTED;

    transport = (PT_Transport)ctx->message_types[type];

    if (transport == PT_RELIABLE) {
        return send_reliable(ctx, peer, type, data, len);
    }
    return send_fast(ctx, peer, type, data, len);
}

/* ------------------------------------------------------------------ */
/* Public API: PT_Broadcast                                            */
/* ------------------------------------------------------------------ */

/* Every link that still works has room for a message of len. */
static int all_have_room(PT_Context_Internal *ctx, size_t len)
{
    int i;

    for (i = 0; i < ctx->peer_top; i++) {   /* mull-ignore: cxx_lt_to_le, a slot more is not in use */
        PT_Peer_Internal *p = &ctx->peers[i];

        if (p->in_use && PT_LINK_UP(p) && !p->tx_failed &&
            !room_for(ctx, p, len) && !p->tx_failed) {
            return 0;
        }
    }
    return 1;
}

/* What PT_Broadcast answers before it sends to anyone; PT_OK to go on.  Said
   here too, or it is PT_OK with nobody connected. */
static PT_Status broadcast_refused(PT_Context_Internal *ctx,
                                   unsigned char type, const void *data,
                                   size_t len, int reliable)
{
    if (type == PT_MSG_TYPE_GOODBYE || type == PT_MSG_TYPE_KEEPALIVE) {
        return PT_ERR_INVALID_ARG;
    }
    if (!data && len > 0) return PT_ERR_INVALID_ARG;
    if (len > (size_t)(reliable ? PT_MAX_MESSAGE_SIZE : PT_MAX_FAST_SIZE)) {
        return PT_ERR_TOO_LONG;
    }
    /* all or nobody: to try again must not give anyone the message twice */
    if (reliable && !all_have_room(ctx, len)) return PT_ERR_QUEUE_FULL;
    return PT_OK;
}

PT_Status PT_Broadcast(PT_Context *pub_ctx, unsigned char type,
                       const void *data, size_t len)
{
    PT_Context_Internal *ctx = (PT_Context_Internal *)pub_ctx;
    int reliable;
    int i;
    int built = 0;
    int succeeded = 0;
    PT_Status failed;

    if (!ctx) return PT_ERR_INVALID_ARG;
    reliable = ctx->message_types[type] == PT_RELIABLE;
    failed = broadcast_refused(ctx, type, data, len, reliable);
    if (failed != PT_OK) return failed;

    for (i = 0; i < ctx->peer_top; i++) {   /* mull-ignore: cxx_lt_to_le, a slot more is not in use */
        PT_Peer_Internal *p = &ctx->peers[i];
        PT_Status st;

        if (!p->in_use || !PT_LINK_UP(p)) continue;
        /* PT_Send makes a fast datagram for the first, and the rest are sent
           what it made */
        st = built ? send_built(ctx, p, len) :
             PT_Send(pub_ctx, (PT_Peer *)p, type, data, len);
        built = !reliable;
        if (st == PT_OK) succeeded = 1;
        else failed = st;
    }

    return succeeded ? PT_OK : failed;
}

/* ------------------------------------------------------------------ */
/* Internal: TCP frame parsing and dispatch                            */
/* ------------------------------------------------------------------ */

/* What to do after looking at the front of the receive buffer. */
#define PT_FRAME_CONSUME  0   /* drop it and look at the next */
#define PT_FRAME_STOP     1   /* incomplete, or the peer is gone */
#define PT_FRAME_OVERSIZE 2   /* it can never fit */

/* Hand one whole message to the app, if it asked for this type. */
static void deliver(PT_Context_Internal *ctx, PT_Peer_Internal *peer,
                    unsigned char type, const void *data, size_t len)
{
    if (ctx->callbacks.on_message[type]) {
        ctx->callbacks.on_message[type]((PT_Peer *)peer, type, data, len,
                                        ctx->callbacks.on_message_data[type]);
    }
}

/* Add the chunk in `frame` to the message being reassembled, and deliver
   it when complete. */
static void append_chunk(PT_Context_Internal *ctx, PT_Peer_Internal *peer,
                        const unsigned char *frame, unsigned short seq,
                        unsigned short total, size_t chunk_payload)
{
    /* Per-chunk bounds check against reassembly buffer */
    size_t offset = (size_t)seq * peer->reassembly_stride;

    if (offset + chunk_payload <=
        peer->reassembly_buf_size) {
        memcpy(peer->reassembly_buf + offset,
               frame + PT_TCP_CHUNK_HEADER,
               chunk_payload);
        peer->reassembly_received++;
    } else {
        /* Only a sender with another limit does this.  Report it and
           drop the one message (its other chunks no longer match): a
           dropped link would be redialled and sent the same again. */
        peer->reassembly_total = 0;
        /* a sender like that does it with every message */
        if (pt_warn_due(ctx, &ctx->big_warned)) {
            pt_fire_error(ctx, peer, PT_ERR_TOO_LONG,
                          "Incoming message too large");
        }
        return;
    }

    /* Complete? */
    if (peer->reassembly_received == peer->reassembly_total) {
        /* Total size = (N-1) full chunks + last chunk */
        size_t total_len = (size_t)(total - 1) *
                           peer->reassembly_stride +
                           chunk_payload;

        deliver(ctx, peer, frame[2], peer->reassembly_buf, total_len);
        peer->reassembly_total = 0;
    }
}

/* Drop a partial message that this chunk does not continue. */
static void check_chunk_order(PT_Context_Internal *ctx,
                              PT_Peer_Internal *peer, unsigned char msg_type,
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
    /* with no message begun only the log would differ */
    if (peer->reassembly_total > 0 && seq != 0 &&   /* mull-ignore: cxx_gt_to_ge */
        (seq != peer->reassembly_received ||
         total != peer->reassembly_total ||
         msg_type != peer->reassembly_type ||
         (seq == total - 1 ?
              chunk_payload > peer->reassembly_stride :
              chunk_payload != peer->reassembly_stride))) {
        if (pt_warn_due(ctx, &ctx->chunk_warned)) {
            CLOG_WARN("Bad chunk sequence from %s, dropping message",
                      pt_who(peer));
        }
        peer->reassembly_total = 0;
    }
}

/* One chunk of a large message (8-byte header). */
static int process_chunk(PT_Context_Internal *ctx, PT_Peer_Internal *peer,
                         const unsigned char *frame, size_t have,
                         size_t chunk_payload, size_t *frame_size)
{
    unsigned char msg_type = frame[2];
    unsigned short seq, total;

    if (have < PT_TCP_CHUNK_HEADER) return PT_FRAME_STOP;

    seq = (unsigned short)(
        ((unsigned short)frame[4] << 8) |
        (unsigned short)frame[5]);
    total = (unsigned short)(
        ((unsigned short)frame[6] << 8) |
        (unsigned short)frame[7]);

    *frame_size = PT_TCP_CHUNK_HEADER + chunk_payload;

    if (*frame_size > peer->tcp_recv_size) return PT_FRAME_OVERSIZE;
    if (have < *frame_size) return PT_FRAME_STOP;

    if (seq == 0) {
        /* First chunk -- record stride (the first chunk's
           payload length, which reflects the SENDER's buffer
           size and may differ from ours on cross-platform
           connections). */
        peer->reassembly_type = msg_type;
        peer->reassembly_total = total;
        peer->reassembly_received = 0;
        peer->reassembly_stride = chunk_payload;
    }

    check_chunk_order(ctx, peer, msg_type, seq, total, chunk_payload);

    if (peer->reassembly_total > 0 &&
        msg_type == peer->reassembly_type) {
        append_chunk(ctx, peer, frame, seq, total, chunk_payload);
    }
    return PT_FRAME_CONSUME;
}

/* Drop the frames before `at`, once for all that one read brought.  A
   callback that disconnected has already emptied the buffer. */
static void consume_frames(PT_Peer_Internal *peer, size_t at)
{
    if (at == 0 || peer->tcp_recv_len < at) return;
    peer->tcp_recv_len -= at;
    memmove(peer->tcp_recv_buf, peer->tcp_recv_buf + at, peer->tcp_recv_len);
}

/* The frame at `at` on the 4-byte boundary below it, if it is all there;
   else where it is. */
static const unsigned char *move_down(const PT_Peer_Internal *peer, size_t at,
                                      size_t have, size_t payload_len)
{
    unsigned char *frame = peer->tcp_recv_buf + at;
    size_t size = payload_len + ((frame[3] & PT_CHUNK_FLAG)
                                 ? PT_TCP_CHUNK_HEADER : PT_TCP_HEADER_SIZE);

    if (size > have) return frame;
    memmove(frame - (at & 3), frame, size);
    return frame - (at & 3);
}

static void refuse_oversize(PT_Context_Internal *ctx, PT_Peer_Internal *peer)
{
    CLOG_WARN("Oversize frame from %s", pt_who(peer));
    pt_fire_error(ctx, peer, PT_ERR_TOO_LONG, "Incoming frame too large");
    pt_handle_peer_disconnect(ctx, peer, PT_DISCONNECT_ERROR);
}

/* One ordinary frame (4-byte header). */
static int process_frame(PT_Context_Internal *ctx, PT_Peer_Internal *peer,
                         const unsigned char *frame, size_t have,
                         size_t payload_len, size_t *frame_size)
{
    unsigned char msg_type = frame[2];

    *frame_size = PT_TCP_HEADER_SIZE + payload_len;

    if (*frame_size > peer->tcp_recv_size) return PT_FRAME_OVERSIZE;
    if (have < *frame_size) return PT_FRAME_STOP;

    /* Internal frame types: keepalive (254) has no callback and is
       silently consumed (receipt already updated last_tcp_activity; the
       whole declared frame goes, so a non-zero length cannot desync the
       stream); goodbye (255) disconnects. */
    if (msg_type == PT_MSG_TYPE_KEEPALIVE) {
        if (payload_len >= PT_KEEPALIVE_SIZE) peer->v2 = 1;
        /* a caller's hello: answer, for he tells nobody until he hears us */
        if (payload_len == sizeof(peer->name)) {
            pt_messaging_send_keepalive(ctx, peer);
        }
        return PT_FRAME_CONSUME;
    }

    if (msg_type == PT_MSG_TYPE_GOODBYE) {
        peer->held = 1;     /* they asked: do not dial straight back */
        pt_handle_peer_disconnect(ctx, peer, PT_QUIT);
        return PT_FRAME_STOP;
    }

    deliver(ctx, peer, msg_type, frame + PT_TCP_HEADER_SIZE,
            payload_len);
    return PT_FRAME_CONSUME;
}

/* The first frame of a link whose far end has no name yet: his hello has
   it, and then the application is told of him.  0 once the link is gone. */
static int first_frame(PT_Context_Internal *ctx, PT_Peer_Internal *peer,
                       const unsigned char *frame, size_t payload_len)
{
    /* one too large was never a link to tell of */
    if (payload_len > PT_MAX_MESSAGE_SIZE) {
        refuse_oversize(ctx, peer);
        return 0;
    }
    /* his hello: a keep-alive the size of a name, with a NUL at the end.
       2.0's idle one is 6 bytes and 1.x's is empty. */
    if (frame[2] == PT_MSG_TYPE_KEEPALIVE &&
        payload_len == sizeof(peer->name) &&
        frame[PT_TCP_HEADER_SIZE + PT_NAME_MAX] == 0) {
        memcpy(peer->name, frame + PT_TCP_HEADER_SIZE, payload_len);
    }
    pt_announce(ctx, peer);
    return peer->state == PT_PEER_CONNECTED;
}

void pt_messaging_process_tcp_data(PT_Context_Internal *ctx,
                                   PT_Peer_Internal *peer)
{
    size_t at = 0;      /* where the next frame starts */

    for (;;) {
        /* set by whichever reads it */
        size_t payload_len, frame_size = 0;   /* mull-ignore: cxx_init_const */
        int next;
        const unsigned char *frame;
        size_t have;

        have = peer->tcp_recv_len - at;
        if (have < PT_TCP_HEADER_SIZE) break;
        frame = peer->tcp_recv_buf + at;

        payload_len = (size_t)(unsigned short)(
            ((unsigned short)frame[0] << 8) |
            (unsigned short)frame[1]);

        /* A game may lay a struct over what it is given, which a 68000
           reads only from an even address: a whole frame that starts off a
           4-byte boundary is moved down onto one, over bytes already used.
           Only that frame: moving all that follows cost a second for a
           read of small odd messages. */
        /* mull-ignore-next: cxx_and_to_or, moving one needlessly is only slower */
        if (at & 3) frame = move_down(peer, at, have, payload_len);

        if (!peer->linked && have >= PT_TCP_HEADER_SIZE + payload_len &&
            !first_frame(ctx, peer, frame, payload_len)) return;

        if (payload_len > PT_MAX_MESSAGE_SIZE) {
            next = PT_FRAME_OVERSIZE;   /* even where the buffer is larger */
        } else if (frame[3] & PT_CHUNK_FLAG) {
            next = process_chunk(ctx, peer, frame, have, payload_len,
                                 &frame_size);
        } else {
            next = process_frame(ctx, peer, frame, have, payload_len,
                                 &frame_size);
        }

        if (next == PT_FRAME_STOP) break;
        if (next == PT_FRAME_OVERSIZE) {
            /* no sender of ours does this, and on a small buffer the
               stream would stall here for ever */
            refuse_oversize(ctx, peer);
            return;
        }

        /* A message callback may have called PT_Disconnect, which clears
           the receive buffer: stop rather than subtract a frame that is
           no longer there (size_t underflow) or dispatch stale frames. */
        if (peer->tcp_recv_len < at + frame_size) return;
        at += frame_size;
    }
    consume_frames(peer, at);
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
    /* nor from one the application has not been told of: his name may still
       be on its way, and a fast message may be lost anyway */
    if (!peer || peer->state != PT_PEER_CONNECTED || !peer->linked) return;
    peer->last_udp = ctx->current_time;

    if (payload_len > sizeof(ctx->udp_rx.b)) return;

    memcpy(ctx->udp_rx.b, pkt + PT_UDP_HEADER_SIZE, payload_len);
    deliver(ctx, peer, msg_type, ctx->udp_rx.b, (size_t)payload_len);
}
