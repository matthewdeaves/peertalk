/*
 * The real classic backend (pt_mactcp.c or pt_ot.c) plus the real core,
 * driven through the public API against a fake transport.  Each test runs
 * in its own process: the backends keep static state.
 */
#define _POSIX_C_SOURCE 200112L /* fork, waitpid, alarm */

#include "pt_internal.h"
#include "fake.h"
#include <limits.h>
#include <Traps.h>
#ifndef PT_PLATFORM_OT
#include <MacTCP.h>
#include "../../src/platform/mactcp/pt_copy.h"
#endif

#include <stdio.h>
#include <stdlib.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#include <string.h>
#include "clog.h"

#define PEER_IP  0x0A000001UL
#define OTHER_IP 0x0A000009UL
#define MSG_R 10
#define MSG_F 11

static int g_fail;
#define CHECK(c, m) do { if (c) printf("  ok    %s\n", m); \
    else { printf("  FAIL  %s\n", m); g_fail++; } } while (0)
/* a call that must succeed */
#define TAKEN(call) do { PT_Status taken_ = (call); \
    if (taken_ != PT_OK) { printf("  FAIL  %s answered %d (line %d)\n", \
        #call, (int)taken_, __LINE__); g_fail++; } } while (0)

static PT_Context *ctx;
static PT_Peer *g_peer;
static int g_conn, g_disc, g_reason, g_msgs, g_errs;
static unsigned char g_rx[200000];
static size_t g_rxlen;

static void on_conn(PT_Peer *p, void *u) { (void)u; g_peer = p; g_conn++; }
static void on_disc(PT_Peer *p, PT_DisconnectReason r, void *u)
{ (void)p; (void)u; g_disc++; g_reason = (int)r; }
static void on_msg(PT_Peer *p, unsigned char type,
                   const void *d, size_t n, void *u)
{
    (void)type;
    (void)p; (void)u;
    g_msgs++;
    if (g_rxlen + n <= sizeof(g_rx)) {
        memcpy(g_rx + g_rxlen, d, n);
        g_rxlen += n;
    }
}
static char g_err_text[64];
static PT_Status g_err_code;
static void on_err(PT_Peer *p, PT_Status e, const char *d, void *u)
{
    (void)p; (void)u;
    g_errs++;
    g_err_code = e;
    strncpy(g_err_text, d, sizeof(g_err_text) - 1);
}

/* The create that makes the pool's first one (OT opens its listener
   before it). */
#ifdef PT_PLATFORM_OT
#define FIRST_POOL_CREATE 2
#else
#define FIRST_POOL_CREATE 1
#endif

static void poll_n(int n)
{
    while (n-- > 0) {
        fake_advance();
        PT_Poll(ctx);
    }
}

static void setup(void)
{
    if (PT_Init(&ctx, "me") != PT_OK) {
        printf("  FAIL  PT_Init\n");
        exit(1);
    }
    PT_RegisterMessage(ctx, MSG_R, PT_RELIABLE);
    PT_RegisterMessage(ctx, MSG_F, PT_FAST);
    PT_OnConnected(ctx, on_conn, NULL);
    PT_OnDisconnected(ctx, on_disc, NULL);
    PT_OnMessage(ctx, MSG_R, on_msg, NULL);
    PT_OnMessage(ctx, MSG_F, on_msg, NULL);
    PT_OnError(ctx, on_err, NULL);
}

static void start(void)
{
    setup();
    TAKEN(PT_StartDiscovery(ctx));
    poll_n(1);
}

static int accept_one(unsigned long ip)
{
    int c = fake_incoming(ip);
    poll_n(2);
    return c;
}

static size_t frame(unsigned char *out, unsigned char type,
                    const void *p, size_t n)
{
    out[0] = (unsigned char)(n >> 8);
    out[1] = (unsigned char)n;
    out[2] = type;
    out[3] = 0;
    memcpy(out + 4, p, n);
    return n + 4;
}

static void disc_pkt(unsigned long ip)
{
    static const unsigned char d[] = {'P','T','L','K',3,0,1,'h','i',0};
    fake_udp(7353, d, sizeof(d), ip);
}

/* Payload bytes of complete reliable MSG_R frames on the wire, or -1 if the
   stream is not a clean sequence of frames. */
static long wire_payload(int c, unsigned char *out, int *frames)
{
    static unsigned char w[262144];
    size_t n = fake_sent(c, w, sizeof(w)), i = 0;
    long total = 0;
    *frames = 0;
    while (i + 4 <= n) {
        size_t len = ((size_t)w[i] << 8) | w[i + 1];
        unsigned char type = w[i + 2], flags = w[i + 3];
        size_t hdr = (flags & 1) ? 8 : 4;
        if ((type != MSG_R && type != 254 && type != 255) || flags > 1 ||
            i + hdr + len > n)
            return -1;
        if (type == MSG_R) {
            memcpy(out + total, w + i + hdr, len);
            total += (long)len;
            (*frames)++;
        }
        i += hdr + len;
    }
    return i == n ? total : -1;
}

static void fill(unsigned char *p, size_t n, int seed)
{
    size_t i;
    for (i = 0; i < n; i++) p[i] = (unsigned char)(i * 7 + (size_t)seed);
}

/* ---- tests ------------------------------------------------------- */

/* MacTCP sends from our memory; Open Transport copies, so it has no buffer. */
static void t_send_buffer(void)
{
    const PT_Context_Internal *in;
    const PT_Peer_Internal *p;
    int with_buf;

    start();
    in = (const PT_Context_Internal *)ctx;
    p = &in->peers[0];
#if defined(PT_PLATFORM_MACTCP)
    with_buf = p->tcp_send_buf == p->tcp_recv_buf + p->tcp_recv_size &&
               p->reassembly_buf == p->tcp_send_buf + p->tcp_send_size;
#else
    with_buf = p->tcp_send_buf == NULL &&
               p->reassembly_buf == p->tcp_recv_buf + p->tcp_recv_size;
#endif
    CHECK(with_buf, "a send buffer only where one is used");
    CHECK(in->local_ip == fake_local_ip, "our address is known from the start");
}

/* Items 1 and 9: the transport takes only part of a message. */
static void t_partial_send(void)
{
    static unsigned char msg[600], got[4096];
    int c, i, frames, ok = 0;
    start();
    c = accept_one(PEER_IP);
    CHECK(g_conn == 1, "connected");
    fill(msg, sizeof(msg), 1);
    fake_set_window(c, 100);
    for (i = 0; i < 3; i++)
        ok += PT_Send(ctx, g_peer, MSG_R, msg, sizeof(msg)) == PT_OK;
    poll_n(3);
    CHECK(ok == 3, "sends under flow control are accepted");
    fake_set_window(c, -1);
    poll_n(20);
    CHECK(wire_payload(c, got, &frames) == 1800, "all bytes arrive, stream intact");
    CHECK(memcmp(got, msg, 600) == 0 && memcmp(got + 1200, msg, 600) == 0,
          "content intact");
    CHECK(g_disc == 0, "link kept");
}

/* A peer that does not take what is sent: the queue says so, and the link is
   kept with all that was taken. */
static void t_overflow(void)
{
    static unsigned char msg[PT_MAX_MESSAGE_SIZE], got[131072];
    PT_Status st = PT_OK;
    int c, i, frames, taken = 0;
    start();
    c = accept_one(PEER_IP);
    fake_set_window(c, 0);
    fill(msg, sizeof(msg), 3);
    CHECK(PT_Send(ctx, g_peer, MSG_R, msg, sizeof(msg)) == PT_OK,
          "one of the largest always fits an empty queue");
    for (i = 0; i < 400 && st == PT_OK; i++, taken++)
        st = PT_Send(ctx, g_peer, MSG_R, msg, sizeof(msg));
    CHECK(st == PT_ERR_QUEUE_FULL, "a full queue: try later");
    poll_n(3);
    CHECK(g_disc == 0, "the link is kept");
    fake_set_window(c, -1);
    poll_n(60);
    CHECK(PT_Send(ctx, g_peer, MSG_R, msg, sizeof(msg)) == PT_OK,
          "taken again once the peer reads");
    poll_n(20);
    CHECK(wire_payload(c, got, &frames) == (long)((taken + 1) * sizeof(msg)),
          "all that was said taken, and nothing else");
}

/* Nobody is reported before PT_StartDiscovery.  After PT_StopAnnouncing we
   still listen, and a peer no longer heard is still lost. */
static void t_before_start(void)
{
    static const unsigned char d[] = {'P','T','L','K',3,0,1,'h','i',0};
    setup();
    fake_udp(7353, d, sizeof(d), OTHER_IP);
    accept_one(PEER_IP);
    poll_n(3);
    CHECK(PT_GetPeerCount(ctx) == 0 && g_conn == 0, "nothing before the start");
    TAKEN(PT_StartDiscovery(ctx));
    poll_n(2);
    disc_pkt(OTHER_IP);
    poll_n(3);
    CHECK(PT_GetPeerCount(ctx) >= 1, "heard once started");
    PT_StopAnnouncing(ctx);
    disc_pkt(PEER_IP + 20UL);
    poll_n(3);
    CHECK(PT_GetPeer(ctx, PT_GetPeerCount(ctx) - 1) != NULL &&
          PT_GetPeerCount(ctx) >= 2, "still listening after the stop");
    fake_ticks += 16 * 60;
    poll_n(3);
    CHECK(PT_GetPeerCount(ctx) <= 1, "and silent peers are still lost");
}

/* Closes that cannot finish must not use up the streams or endpoints. */
static void t_many_closes(void)
{
    int i, c;
    fake_fail_create = FIRST_POOL_CREATE + 2;       /* two in the pool */
    start();
    for (i = 0; i < 2; i++) {
        c = accept_one(PEER_IP + 2 * (unsigned long)i);  /* not ours */
        fake_set_window(c, 0);
        TAKEN(PT_Send(ctx, g_peer, MSG_R, "x", 1));
        PT_Disconnect(ctx, g_peer);
        poll_n(2);
    }
    CHECK(g_conn == 2, "two connections, neither closed");
    accept_one(OTHER_IP);
    CHECK(g_conn == 3, "and a third caller is still accepted");
#ifndef PT_PLATFORM_OT
    CHECK(fake_tcp_aborts() > 0, "one close is cut short for its stream");
#endif
}

/* A backlog larger than the receive buffer is read over several polls
   without the transport announcing it again. */
static size_t backlog(int c)
{
    static unsigned char wire[16000], body[500];
    size_t n = 0;
    int i;
    for (i = 0; i < 30; i++) {
        fill(body, sizeof(body), i);
        n += frame(wire + n, MSG_R, body, sizeof(body));
    }
    fake_feed(c, wire, n);
    return n;
}

static void t_backlog(void)
{
    int c;
    start();
    c = accept_one(PEER_IP);
    backlog(c);
    poll_n(20);
    CHECK(g_msgs == 30, "all of it is read");
}

/* ... and all of it is delivered when the peer has closed behind it. */
static void t_backlog_then_close(void)
{
    int c;
    start();
    c = accept_one(PEER_IP);
    backlog(c);
#ifdef PT_PLATFORM_OT
    fake_close(c, 1);
#else
    fake_close(c, 0);   /* MacTCP reports an orderly close only once read */
#endif
    poll_n(20);
    CHECK(g_msgs == 30, "all of it is delivered first");
    CHECK(g_disc == 1, "then the disconnect");
}

#ifdef PT_PLATFORM_OT
/* A datagram longer than the read buffer is dropped whole: neither its
   start nor its remainder is taken for a packet. */
static void t_oversize_datagram(void)
{
    static const unsigned char d[] = {'P','T','L','K',3,0,1,'h','i',0};
    static unsigned char big[3000 + sizeof(d)];
    memset(big, 'x', sizeof(big));
    memcpy(big, d, sizeof(d));
    memcpy(big + 1500, d, sizeof(d));   /* in a middle piece */
    memcpy(big + 3000, d, sizeof(d));   /* the last piece */
    start();
    fake_udp(7353, big, sizeof(big), OTHER_IP);
    poll_n(3);
    CHECK(PT_GetPeerCount(ctx) == 0, "no peer from any piece of it");
    disc_pkt(PEER_IP);
    poll_n(3);
    CHECK(PT_GetPeerCount(ctx) == 1, "the next one is read");
}

/* One byte too long for the buffer is too long: the datagram is dropped, not
   taken for a shorter one. */
static void t_one_byte_too_long(void)
{
    static unsigned char big[1501];
    start();
    accept_one(PEER_IP);
    big[0] = (unsigned char)((sizeof(big) - 3) >> 8);
    big[1] = (unsigned char)(sizeof(big) - 3);
    big[2] = MSG_F;
    fake_udp(7355, big, sizeof(big), PEER_IP);
    poll_n(2);
    CHECK(g_msgs == 0, "nothing delivered");
}

/* An endpoint whose close is answered is free at that poll, not when the
   close times out. */
static void t_freed_at_once(void)
{
    int c;
    fake_fail_create = FIRST_POOL_CREATE + 1;
    start();
    c = accept_one(PEER_IP);
    PT_Disconnect(ctx, g_peer);
    fake_close(c, 1);
    poll_n(1);
    CHECK(fake_rebinds() == 1, "our close first");
    c = accept_one(PEER_IP);
    fake_close(c, 1);
    poll_n(2);
    CHECK(fake_rebinds() == 2 && !fake_aborted(c), "theirs first");
}

/* The only endpoint is closing, with data and a release not yet looked at,
   and a dial needs it. */
static void t_taken_with_events(void)
{
    static const unsigned char junk[600];
    PT_Peer *other;
    int c;
    fake_fail_create = FIRST_POOL_CREATE + 1;
    start();
    c = accept_one(PEER_IP);
    disc_pkt(OTHER_IP);
    poll_n(2);
    other = PT_GetPeer(ctx, 1);
    fake_set_window(c, 0);
    TAKEN(PT_Send(ctx, g_peer, MSG_R, "x", 1));
    PT_Disconnect(ctx, g_peer);
    fake_feed(c, junk, sizeof(junk));
    fake_close(c, 1);
    CHECK(PT_Connect(ctx, other) == PT_OK && fake_dialed(OTHER_IP) >= 0,
          "reset and dialling");
}

/* The caller gives up before the accept is done: the endpoint is had back at
   once. */
static void t_caller_gave_up(void)
{
    int c;
    fake_fail_create = FIRST_POOL_CREATE + 1;
    start();
    fake_hang_accept();
    c = accept_one(PEER_IP);
    fake_close(c, 0);
    poll_n(1);
    CHECK(fake_refusals() == 1, "turned down");
    accept_one(OTHER_IP);
    CHECK(g_conn == 1, "and the next gets in");
}

/* A failure that names its endpoint is acted on though another accept is
   still under way. */
static void t_named_failure_beside_hung(void)
{
    start();
    fake_hang_accept();
    fake_fail_accept();
    fake_incoming(PEER_IP);
    fake_incoming(OTHER_IP);
    poll_n(3);
    CHECK(fake_refusals() == 1, "the failed one is turned down");
}

/* A failure that named no endpoint is settled by the accept that times out,
   and not held against the one still waiting. */
static void t_timeout_takes_the_blame(void)
{
    fake_accept_cookie_opaque();
    start();
    fake_hang_accept();
    accept_one(PEER_IP);
    fake_ticks += 5 * 60;
    poll_n(1);
    fake_fail_accept();
    accept_one(OTHER_IP);
    CHECK(fake_refusals() == 0, "either may have failed");
    fake_ticks += 4 * 60;
    poll_n(2);
    CHECK(fake_refusals() == 1, "only the older one is given up");
}

/* Of two accepts under way, one failed (none says which) and its caller
   then gave up: that accounts for the failure, and the other is kept. */
static void t_blame_used_once(void)
{
    int first;
    fake_accept_cookie_opaque();
    start();
    first = fake_incoming(PEER_IP);
    fake_incoming(OTHER_IP);
    PT_Poll(ctx);                   /* both under way */
    fake_late_accept_error(0);
    fake_close(first, 0);
    PT_Poll(ctx);
    poll_n(3);
    CHECK(fake_refusals() == 1 && g_conn == 1, "the other gets in");
}

/* More accepts fail at once than there are endpoints: each is given back. */
static void t_accepts_keep_failing(void)
{
    int i;
    start();
    for (i = 0; i < PT_MAC_MAX_PEERS + 4; i++) {
        fake_fail_accept_sync();
        accept_one(PEER_IP);
    }
    CHECK(g_conn == 0 && fake_refusals() == i, "each is turned down");
    accept_one(OTHER_IP);
    CHECK(g_conn == 1, "and the next gets in");
}

/* A caller that gives up while we turn another away. */
static void t_refusal_meets_abort(void)
{
    start();
    fake_fail_accept();
    fake_incoming(PEER_IP);
    poll_n(1);
    fake_advance();                 /* the failure is reported */
    fake_listener_abort(0);
    PT_Poll(ctx);
    CHECK(fake_refusals() == 1 && !fake_listener_pending(),
          "both are dealt with");
}

/* A rediscovery takes a given-up call off the listener. */
static void t_restart_clears_listener(void)
{
    start();
    fake_listener_abort(0);
    PT_StopAnnouncing(ctx);
    TAKEN(PT_StartDiscovery(ctx));
    CHECK(!fake_listener_pending(), "taken");
}

/* An error on a datagram socket is taken at the next poll, and does not
   cost the next send. */
static void t_udp_error_consumed(void)
{
    start();
    accept_one(PEER_IP);
    fake_udp_error(7353);
    poll_n(1);
    CHECK(!fake_udp_error_pending(7353), "taken by the poll");
    fake_udp_error(7355);
    CHECK(PT_Send(ctx, g_peer, MSG_F, "hi", 2) == PT_OK, "sent all the same");
}

/* A confirmation that cannot be taken is a failed dial. */
static void t_bad_confirm(void)
{
    int c;
    start();
    disc_pkt(OTHER_IP);
    poll_n(2);
    TAKEN(PT_Connect(ctx, PT_GetPeer(ctx, 0)));
    c = fake_dialed(OTHER_IP);
    fake_bad_confirm(c);
    poll_n(2);
    CHECK(g_conn == 0 && g_errs > 0, "reported as failed");
    CHECK(PT_Connect(ctx, PT_GetPeer(ctx, 0)) == PT_OK, "and may be tried again");
}

/* OTSnd takes a piece at a time. */
static void t_send_in_pieces(void)
{
    static unsigned char msg[600], got[4096];
    int c, frames;
    start();
    c = accept_one(PEER_IP);
    fake_set_chunk(c, 100);
    fill(msg, sizeof(msg), 3);
    TAKEN(PT_Send(ctx, g_peer, MSG_R, msg, sizeof(msg)));
    poll_n(3);
    CHECK(wire_payload(c, got, &frames) == 600 && !memcmp(got, msg, 600),
          "once and whole");
}

/* A caller that gave up does not hold back the next one. */
static void t_listen_abort(void)
{
    start();
    fake_listener_abort(0);
    fake_incoming(PEER_IP);
    poll_n(1);
    CHECK(fake_listener_queued() == 0, "answered in the same round");
    poll_n(1);
    CHECK(g_conn == 1, "and accepted");
}

static void t_listen_abort_alone(void)
{
    start();
    fake_listener_abort(1);
    poll_n(2);
    CHECK(!fake_listener_pending(), "the listener's disconnect is taken");
}

/* A caller refused may give up just then: it is still taken off the listener,
   and everyone is told we have no room. */
static void t_no_endpoint_abort(void)
{
    unsigned char d[64];
    size_t n;

    fake_fail_create = 3;           /* the listener and one more */
    start();
    accept_one(PEER_IP);
    fake_abort_after_listen();
    accept_one(OTHER_IP);
    CHECK(fake_refusals() == 1, "it is refused");
    CHECK(!fake_listener_pending(), "and the listener is clear");
    n = fake_udp_last(d, sizeof(d));
    CHECK(n > 5 && d[5] == 2, "we say we are full");
}

/* With no endpoint left a caller is refused, and the app told once. */
static void t_no_endpoint(void)
{
    fake_fail_create = 3;           /* the listener and one more */
    start();
    accept_one(PEER_IP);
    accept_one(OTHER_IP);
    accept_one(OTHER_IP + 1UL);
    CHECK(g_conn == 1, "one connection");
    CHECK(fake_refusals() == 2, "the others are refused");
    CHECK(g_errs == 1, "and reported once a minute");
}
#else
/* Callers of one instant are all taken, and as many streams listen again. */
static void t_callers_at_once(void)
{
    int i;
    start();
    CHECK(fake_listening() == 4, "four listen");
    for (i = 0; i < 4; i++) {
        CHECK(fake_incoming(OTHER_IP + (unsigned long)i) >= 0, "none refused");
    }
    poll_n(2);
    CHECK(g_conn == 4, "all four connected");
    CHECK(fake_listening() == 4, "and four listen again");
}

/* Of three streams: one is connected, two listen.  A dial takes one of the
   two, a second dial the last. */
static void t_dials_take_listeners(void)
{
    PT_Peer *p[2];
    int i, n = 0, c;

    fake_fail_create = 4;           /* three streams */
    start();
    accept_one(PEER_IP);
    disc_pkt(OTHER_IP);
    disc_pkt(OTHER_IP + 1UL);
    poll_n(2);
    for (i = 0; i < PT_GetPeerCount(ctx) && n < 2; i++) {
        if (PT_GetPeer(ctx, i) != g_peer) p[n++] = PT_GetPeer(ctx, i);
    }
    CHECK(n == 2 && fake_listening() == 2, "two listen");
    TAKEN(PT_Connect(ctx, p[0]));
    CHECK(fake_listening() == 1, "one is spared");
    TAKEN(PT_Connect(ctx, p[1]));
    CHECK(fake_listening() == 0, "the last one too");
    c = fake_dialed(OTHER_IP);
    CHECK(c >= 0, "dialled");
    fake_dial_result(c, 0);
    poll_n(3);
    CHECK(fake_listening() == 1, "and there is a listener again");
}

/* A dial takes a listener that can be spared before it cuts a close short. */
static void t_dial_spares_a_close(void)
{
    PT_Peer *p = NULL;
    int i;

    fake_fail_create = 4;           /* three streams */
    start();
    accept_one(PEER_IP);
    disc_pkt(OTHER_IP);
    poll_n(2);
    for (i = 0; i < PT_GetPeerCount(ctx); i++) {
        if (PT_GetPeer(ctx, i) != g_peer) p = PT_GetPeer(ctx, i);
    }
    PT_Disconnect(ctx, g_peer);
    CHECK(PT_IsClosing(ctx) && fake_listening() == 2, "closing, two listen");
    CHECK(p && PT_Connect(ctx, p) == PT_OK, "the dial starts");
    CHECK(PT_IsClosing(ctx), "the close goes on");
    CHECK(fake_listening() == 1, "on a listener's stream");
}

#ifndef PT_PLATFORM_OT
/* A TCPAbort that has not ended the open: its block is left alone, and the
   stream comes back when it has ended. */
static void t_slow_abort(void)
{
    PT_Peer *p = NULL;
    int i;

    fake_fail_create = 4;           /* three streams */
    start();
    accept_one(PEER_IP);
    disc_pkt(OTHER_IP);
    poll_n(2);
    for (i = 0; i < PT_GetPeerCount(ctx); i++) {
        if (PT_GetPeer(ctx, i) != g_peer) p = PT_GetPeer(ctx, i);
    }
    fake_slow_abort();
    CHECK(p && PT_Connect(ctx, p) != PT_OK, "no stream to dial with");
    poll_n(2);
    CHECK(fake_reused_pending() == 0, "no block used again");
    CHECK(fake_listening() == 0, "nor a stream");
    fake_abort_done();
    poll_n(2);
    CHECK(fake_listening() == 2, "both listen again");
}
#endif

/* PT_Shutdown releases every stream that listens. */
static void t_shutdown_ends_listeners(void)
{
    start();
    CHECK(fake_listening() == 4, "four listen");
    PT_Shutdown(ctx);
    CHECK(fake_listening() == 0 && fake_open_handles() == 0, "none is left");
}

/* With every stream in use a dial takes the listener's. */
static void t_dial_takes_listener(void)
{
    PT_Peer *p = NULL;
    int i;
    fake_fail_create = 3;           /* two streams */
    start();
    accept_one(PEER_IP);
    disc_pkt(OTHER_IP);
    poll_n(2);
    for (i = 0; i < PT_GetPeerCount(ctx); i++) {
        if (PT_GetPeer(ctx, i) != g_peer) p = PT_GetPeer(ctx, i);
    }
    CHECK(p && PT_Connect(ctx, p) == PT_OK, "the dial starts");
    i = fake_dialed(OTHER_IP);
    CHECK(i >= 0, "on a stream");
    CHECK(fake_listening() == 0, "the listener's");
    fake_dial_result(i, 0);
    poll_n(3);
    CHECK(fake_listening() == 1, "and there is a listener again");
}

/* Four listeners, from PT_StartDiscovery on, whatever else happens. */
static void t_listeners(void)
{
    setup();
    poll_n(2);
    CHECK(fake_listening() == 0, "none before discovery starts");
    TAKEN(PT_StartDiscovery(ctx));
    CHECK(fake_listening() == 4, "four before the first poll");
    accept_one(PEER_IP);
    CHECK(fake_listening() == 4, "four after a call");
    PT_StopAnnouncing(ctx);
    TAKEN(PT_StartDiscovery(ctx));
    poll_n(2);
    CHECK(fake_listening() == 4, "four after a restart");
    disc_pkt(OTHER_IP);
    poll_n(2);
    TAKEN(PT_Connect(ctx, PT_GetPeer(ctx, 1)));
    CHECK(fake_dialed(OTHER_IP) >= 0 && fake_listening() == 4,
          "a dial with streams to spare leaves it");
}

/* A stream used again remembers nothing of the link before. */
static void t_streams_start_clean(void)
{
    int c, round;
    fake_fail_create = FIRST_POOL_CREATE + 2;
    start();
    for (round = 0; round < 4; round++) {
        c = accept_one(PEER_IP);
        g_disc = 0;
        poll_n(3);
        CHECK(g_conn == round + 1 && g_disc == 0, "a clean link");
        PT_Disconnect(ctx, g_peer);
        poll_n(3);
        CHECK(!fake_aborted(c), "the close waits for the peer");
        fake_close(c, 1);
        poll_n(3);
    }
}
#endif

/* PT_IsClosing is 1 from a disconnect until the far end has closed too. */
static void t_is_closing(void)
{
    int c;
    start();
    c = accept_one(PEER_IP);
    CHECK(!PT_IsClosing(ctx), "a link that is up is not closing");
    PT_Disconnect(ctx, g_peer);
    poll_n(3);
    CHECK(PT_IsClosing(ctx), "closing while the far end has not");
    fake_close(c, 1);
    poll_n(5);
    CHECK(!PT_IsClosing(ctx), "and closed once it has");
}

/* Bytes and the end of a link wake the program, which may be asleep in
   WaitNextEvent; System 6 has no such call. */
static void wakes_on(long system, int wanted)
{
    unsigned char one[16];
    size_t len;
    int c;

    fake_system = system;
    start();
    c = accept_one(PEER_IP);
    len = frame(one, MSG_R, "x", 1);
    fake_wakes = 0;
    fake_feed(c, one, len);
    CHECK((fake_wakes > 0) == wanted, "bytes arrived");
    poll_n(3);
    fake_wakes = 0;
    fake_close(c, 1);
    CHECK((fake_wakes > 0) == wanted, "the far end closed");
    PT_Shutdown(ctx);
    fake_system = 0x0753;
}

static void t_wakes_the_program(void)
{
    wakes_on(0x0753, 1);
    wakes_on(0x0608, 0);
}

/* Item 2: everything that arrived is read, not one segment per event. */
static void t_read_all(void)
{
    static unsigned char body[500];
    int c, i;
    start();
    c = accept_one(PEER_IP);
    for (i = 0; i < 6; i++) {
        unsigned char one[600];
        size_t len;
        fill(body, sizeof(body), i);
        len = frame(one, MSG_R, body, sizeof(body));
        fake_feed(c, one, len);
    }
    poll_n(12);
    CHECK(g_msgs == 6, "all six segments delivered");
    CHECK(fake_unread(c) == 0, "nothing left in the transport");
    CHECK(g_disc == 0, "and the link stays");
}

/* A closing link throws away a bounded amount at each poll. */
static void t_closing_drains_bounded(void)
{
    static unsigned char junk[3000];
    int c;
    start();
    c = accept_one(PEER_IP);
    fake_set_window(c, 0);
    TAKEN(PT_Send(ctx, g_peer, MSG_R, "x", 1));
    PT_Disconnect(ctx, g_peer);
    fake_feed(c, junk, sizeof(junk));
    poll_n(1);
    CHECK(fake_unread(c) == sizeof(junk) - 8 * 256, "eight reads of 256");
}

/* A peer that closes its side still gets what was queued for it, and our
   side is closed after it. */
static void t_data_outlives_their_close(void)
{
    static unsigned char got[512];
    int c, frames;
    start();
    c = accept_one(PEER_IP);
    fake_set_window(c, 0);
    TAKEN(PT_Send(ctx, g_peer, MSG_R, "late", 4));
    fake_close(c, 1);
    poll_n(2);
    fake_set_window(c, -1);
    poll_n(5);
    CHECK(wire_payload(c, got, &frames) == 4 && !memcmp(got, "late", 4),
          "sent after their close");
    CHECK(fake_closed_orderly(c) && !fake_aborted(c), "then ours");
}

/* Both callers' bytes are delivered by one poll, and a last message and the
   close behind it by one. */
static int g_rounds;
static void count_round(void) { g_rounds++; fake_at_round_window(count_round); }

static void t_one_round(void)
{
    static unsigned char f[16];
    size_t n = frame(f, MSG_R, (const unsigned char *)"x", 1);
    int a, b;

    start();
    a = accept_one(PEER_IP);
    b = accept_one(OTHER_IP);
    fake_feed(a, f, n);
    fake_feed(b, f, n);
    fake_at_round_window(count_round);
    PT_Poll(ctx);
    CHECK(g_msgs == 2 && g_rounds == 1, "both, in one round");
    fake_feed(a, f, n);
#ifdef PT_PLATFORM_OT
    fake_close(a, 1);
#else
    fake_close(a, 0);           /* MacTCP tells of an orderly one later */
#endif
    PT_Poll(ctx);
    CHECK(g_msgs == 3 && g_disc == 1, "the message and the close");
}

#ifdef PT_PLATFORM_OT
/* An endpoint that reports an event for ever does not keep PT_Poll. */
static void t_noisy_listener(void)
{
    start();
    fake_incoming(PEER_IP);
    fake_noisy = 1;
    poll_n(1);
    CHECK(fake_noisy_listens == 4, "asked again three times, then left");
    CHECK(fake_noisy_looks <= 40, "a few events drained each time");
    fake_noisy = 0;
}
#else
/* After a dial's event the round goes on to the next stream: the datagrams
   and the listener are seen to once a poll. */
static void t_dial_in_one_round(void)
{
    static unsigned char f[16];
    size_t n = frame(f, MSG_R, (const unsigned char *)"x", 1);
    int c;

    start();
    PT_EnableAutoMesh(ctx, 1);
    disc_pkt(PEER_IP + 40UL);    /* higher than ours: we dial it */
    poll_n(1);
    c = fake_dialed(PEER_IP + 40UL);
    CHECK(c >= 0, "dialled");
    if (c < 0) return;
    fake_dial_result(c, 1);
    g_rounds = 0;
    fake_at_round_window(count_round);
    PT_Poll(ctx);
    CHECK(g_rounds == 1, "the dial's end, in one round");
    fake_feed(c, f, n);
    poll_n(2);
    CHECK(g_conn == 1, "and he is there");
}
#endif

/* More waits than the receive buffer holds: it is read a buffer at a time,
   nothing is written past the buffer, and a close behind it all loses none
   of it. */
static void t_read_bounded(void)
{
    static unsigned char one[600], body[500];
    const PT_Peer_Internal *p;
    unsigned char canary[64];
    size_t fed = 0, len;
    int c, sent = 0;

    start();
    c = accept_one(PEER_IP);
    p = (const PT_Peer_Internal *)g_peer;
    memset(canary, 0x5A, sizeof(canary));
    memcpy(p->reassembly_buf, canary, sizeof(canary));
    len = frame(one, MSG_R, body, sizeof(body));
    for (; fed < p->tcp_recv_size + 4096; fed += len, sent++)
        fake_feed(c, one, len);
    poll_n(20);
    CHECK(g_msgs == sent, "all delivered");
    CHECK(memcmp(p->reassembly_buf, canary, sizeof(canary)) == 0,
          "nothing written past the receive buffer");
    for (fed = 0; fed < p->tcp_recv_size + 4096; fed += len, sent++)
        fake_feed(c, one, len);
    fake_close(c, 1);
    poll_n(20);
    CHECK(g_msgs == sent && g_disc == 1, "all of it, then the close");
}

/* Item 2: data that arrives while the dial is still completing. */
static void t_data_with_connect(void)
{
    unsigned char one[16];
    size_t len;
    int c;
    PT_Peer *p;
    start();
    disc_pkt(OTHER_IP);
    poll_n(2);
    p = PT_GetPeer(ctx, 0);
    CHECK(p && PT_Connect(ctx, p) == PT_OK, "dialling");
    c = fake_dialed(OTHER_IP);
    len = frame(one, MSG_R, "hello", 5);
    fake_dial_result(c, 1);
    fake_feed(c, one, len);
    poll_n(5);
    CHECK(g_conn == 1, "connected");
    CHECK(g_msgs == 1, "the early message is delivered");
    CHECK(g_disc == 0, "and the link stays");
}

/* More datagrams than one poll takes: the rest come at the next, though the
   backend hears of them only once. */
static void t_udp_backlog(void)
{
    static const unsigned char f[] = {0, 2, MSG_F, 'h', 'i'};
    int i;
    start();
    accept_one(PEER_IP);
    for (i = 0; i < 40; i++) fake_udp(7355, f, sizeof(f), PEER_IP);
    poll_n(1);
    CHECK(g_msgs <= 32, "one poll takes a bounded number");
    poll_n(3);
    CHECK(g_msgs == 40, "and the rest follow");
}

/* The link closes before the dial's confirmation has been looked at. */
static void close_with_confirm(int orderly)
{
    int c;
    PT_Peer *p;
    start();
    disc_pkt(OTHER_IP);
    poll_n(2);
    p = PT_GetPeer(ctx, 0);
    CHECK(p && PT_Connect(ctx, p) == PT_OK, "dialling");
    c = fake_dialed(OTHER_IP);
    fake_dial_result(c, 1);
    /* an abortive close may discard data not yet read */
    if (!orderly) poll_n(2);
    fake_close(c, orderly);
    poll_n(5);
    CHECK(g_conn == 1 && g_disc == 1, "connected, then disconnected");
}

static void t_close_with_confirm(void) { close_with_confirm(1); }
static void t_abort_with_confirm(void) { close_with_confirm(0); }

/* A peer whose link ended is disconnected, whichever side had dialled. */
static void t_state_after_link(void)
{
    int c;
    PT_Peer *p;
    start();
    c = accept_one(PEER_IP);
    fake_close(c, 1);
    poll_n(5);
    p = PT_GetPeer(ctx, 0);
    CHECK(p && PT_GetPeerState(p) == PT_PEER_DISCONNECTED, "they dialled");
    PT_Shutdown(ctx);
    start();
    disc_pkt(OTHER_IP);
    poll_n(2);
    p = PT_GetPeer(ctx, 0);
    TAKEN(PT_Connect(ctx, p));
    c = fake_dialed(OTHER_IP);
    fake_dial_result(c, 1);
    poll_n(3);
    fake_close(c, 1);
    poll_n(5);
    CHECK(PT_GetPeerState(p) == PT_PEER_DISCONNECTED, "we dialled");
}

/* The system's reason for a failed dial reaches PT_OnError. */
static void dial_says(int error, const char *want)
{
    PT_Peer *p;
    start();
    g_errs = 0;
    disc_pkt(OTHER_IP);
    poll_n(2);
    p = PT_GetPeer(ctx, 0);
    CHECK(p && PT_Connect(ctx, p) == PT_OK, "dialling");
    fake_dial_error = error;
    fake_dial_result(fake_dialed(OTHER_IP), 0);
    poll_n(3);
    fake_dial_error = 0;
    CHECK(g_errs == 1 && !strcmp(g_err_text, want), want);
    CHECK(PT_GetPeerState(p) == PT_PEER_DISCOVERED, "never connected");
    PT_Shutdown(ctx);
}

static void t_dial_reason(void)
{
#ifdef PT_PLATFORM_OT
    dial_says(61, "Connection refused");
    dial_says(-3260, "Connection refused");     /* kECONNREFUSEDErr */
    dial_says(60, "Connection timed out");
    dial_says(65, "Peer unreachable");
#else
    dial_says(openFailed, "Connection refused");
    dial_says(commandTimeout, "Connection timed out");
#endif
    dial_says(-1, "Connection failed");
}

/* A dial is answered "full" and then reset: the app is told it is full. */
static void t_full_then_reset(void)
{
    static const unsigned char full[] = {'P','T','L','K',3,
                                         PT_DISCOVERY_FLAG_FULL,1,'h','i',0};
    PT_Peer *p;
    start();
    g_errs = 0;
    disc_pkt(OTHER_IP);
    poll_n(2);
    p = PT_GetPeer(ctx, 0);
    CHECK(p && PT_Connect(ctx, p) == PT_OK, "dialling");
    fake_udp(7353, full, sizeof(full), OTHER_IP);
    fake_dial_result(fake_dialed(OTHER_IP), 0);
    poll_n(3);
    CHECK(g_errs == 1 && g_err_code == PT_ERR_NO_ROOM, "it says full");
    PT_Shutdown(ctx);
}

#ifdef PT_PLATFORM_OT
/* Item 3 (OT): an ICMP error must not stop the UDP port. */
static void t_udp_error(void)
{
    static const unsigned char f[] = {0, 2, MSG_F, 'h', 'i'};
    int i;
    start();
    accept_one(PEER_IP);
    fake_udp_error(7355);
    fake_udp(7355, f, sizeof(f), PEER_IP);
    poll_n(3);
    CHECK(g_msgs == 1, "datagram after T_UDERR delivered");
    for (i = 0; i < 3; i++) fake_udp(7355, f, sizeof(f), PEER_IP);
    poll_n(3);
    CHECK(g_msgs == 4, "and later ones");
}

/* A caller announced before discovery restarts is still accepted. */
static void t_listen_across_restart(void)
{
    start();
    PT_StopAnnouncing(ctx);
    CHECK(fake_incoming(PEER_IP) >= 0, "a caller arrives");
    TAKEN(PT_StartDiscovery(ctx));
    poll_n(3);
    CHECK(g_conn == 1, "and is accepted");
}

/* OT came up before TCP/IP had an address. */
static void t_late_address(void)
{
    int sent = fake_udp_writes(1);

    fake_local_ip = 0;
    start();
    CHECK(PT_GetLocalIP(ctx, NULL) == 0 && PT_GetLocalAddress(ctx)[0] == '\0',
          "no address yet");
#ifdef PT_PLATFORM_OT
    fake_ticks += 180;
    poll_n(2);
    CHECK(fake_udp_writes(1) == sent, "nothing is announced without one");
#endif
    (void)sent;
    fake_local_ip = 0x0A000002UL;
    fake_ticks += 180; /* past the next discovery broadcast */
    poll_n(2);
    CHECK(PT_GetLocalIP(ctx, NULL) != 0, "address once TCP/IP has one");
    fake_local_ip = 0;                          /* and loses it again */
    fake_ticks += 180;
    poll_n(2);
    CHECK(PT_GetLocalIP(ctx, NULL) == 0, "and 0 when it goes");
    fake_local_ip = 0x0A000002UL;
    fake_ticks += 180;
    poll_n(2);
    disc_pkt(0x0A000002UL);
    disc_pkt(0);                /* as sent before TCP/IP had an address */
    poll_n(3);
    CHECK(PT_GetPeerCount(ctx) == 0, "our own broadcast is not a peer");
#ifdef PT_PLATFORM_OT
    CHECK(fake_udp_writes(1) > sent, "announced once there is one");
    fake_other_ip = 0x0A010002UL;               /* a second interface */
    fake_ticks += 180;
    poll_n(2);
    disc_pkt(0x0A010002UL);
    disc_pkt(0x0A0100FFUL);                     /* and its broadcast */
    poll_n(3);
    CHECK(PT_GetPeerCount(ctx) == 0, "every interface's address is ours");
    fake_other_ip = 0;
#endif
}

/* Item 1 (OT, suspected): T_GODATA before the failed OTSnd returns. */
static void t_godata_race(void)
{
    static unsigned char got[4096];
    int c, frames;
    start();
    c = accept_one(PEER_IP);
    fake_set_window(c, 0);
    fake_godata_during_flow_err(c);
    TAKEN(PT_Send(ctx, g_peer, MSG_R, "one", 3));
    poll_n(3);
    CHECK(PT_Send(ctx, g_peer, MSG_R, "two", 3) == PT_OK, "sends not wedged");
    poll_n(3);
    CHECK(wire_payload(c, got, &frames) == 6, "both arrive");
}

#else
/* Item 4 (MacTCP): a data flag with nothing behind it. */
static void t_stale_flag(void)
{
    int c;
    start();
    c = accept_one(PEER_IP);
    fake_stale_data_flag(c);
    poll_n(2);
    CHECK(fake_blocked == 0, "no receive that could wait forever");
    CHECK(g_disc == 0, "link kept");
}

/* Item 5 (MacTCP): sending to a dead peer must not wait. */
static void t_dead_send(void)
{
    int c;
    start();
    c = accept_one(PEER_IP);
    fake_set_peer_dead(c);
    TAKEN(PT_Send(ctx, g_peer, MSG_R, "x", 1));
    TAKEN(PT_Send(ctx, g_peer, MSG_R, "y", 1));
    CHECK(fake_blocked == 0, "PT_Send did not block");
}

/* An ASR between the poll's read and clear of the event must not be lost. */
static int g_conn_id;

static void raise_data(void)
{
    unsigned char one[16];
    fake_feed(g_conn_id, one, frame(one, MSG_R, "late", 4));
}

static void raise_close(void) { fake_close(g_conn_id, 1); }

static void t_asr_race(void)
{
    start();
    g_conn_id = accept_one(PEER_IP);
    fake_at_asr_window(raise_data);
    poll_n(4);
    CHECK(g_msgs == 1 && fake_unread(g_conn_id) == 0,
          "data announced inside the window is read");
    fake_at_asr_window(raise_close);
    poll_n(4);
    CHECK(g_disc == 1, "close announced inside the window is seen");
}

/* A failed passive open must not hand its events to the next connection. */
static void t_stale_terminate(void)
{
    start();
    fake_fail_listen();
    poll_n(2);
    CHECK(accept_one(PEER_IP) >= 0, "listening again");
    poll_n(3);
    CHECK(g_conn == 1 && g_disc == 0, "the next connection stays up");
}

/* A callback run from inside a datagram restarts discovery. */
static int g_restarts, g_found;

static void restart_on_peer(PT_Peer *p, void *u)
{
    (void)p; (void)u;
    g_found++;
    if (!g_restarts++) {
        PT_StopAnnouncing(ctx);
        TAKEN(PT_StartDiscovery(ctx));
    }
}

static void t_restart_in_datagram(void)
{
    start();
    PT_OnPeerDiscovered(ctx, restart_on_peer, NULL);
    disc_pkt(OTHER_IP);
    poll_n(3);
    CHECK(g_restarts == 1, "restarted from the callback");
    CHECK(fake_udp_misuse == 0, "old buffer and read block left alone");
    disc_pkt(PEER_IP);
    poll_n(3);
    CHECK(g_found == 2, "discovery still receives");
}

#endif

/* Item 7: a burst of datagrams is drained, not one per poll. */
static void t_udp_burst(void)
{
    static const unsigned char f[] = {0, 2, MSG_F, 'h', 'i'};
    int i;
    start();
    accept_one(PEER_IP);
    for (i = 0; i < 6; i++) fake_udp(7355, f, sizeof(f), PEER_IP);
    poll_n(1);
    CHECK(g_msgs == 6, "six datagrams delivered in one poll");
    for (i = 0; i < 24; i++) fake_udp(7355, f, sizeof(f), PEER_IP);
    poll_n(1);
    CHECK(g_msgs == 30, "a slow machine's backlog goes in one poll");
}

#ifndef PT_PLATFORM_OT
/* A send names every field it hands to MacTCP: nothing is left over from
   what its block was last used for.  The fake refuses one that is. */
static void t_send_block_reused(void)
{
    int c;

    start();
    c = accept_one(PEER_IP);
    TAKEN(PT_Send(ctx, g_peer, MSG_R, "one", 3));
    TAKEN(PT_Send(ctx, g_peer, MSG_F, "one", 3));
    poll_n(3);
    CHECK(fake_junk_send_blocks() >= 2, "the blocks of both are free again");
    TAKEN(PT_Send(ctx, g_peer, MSG_R, "two", 3));
    TAKEN(PT_Send(ctx, g_peer, MSG_F, "two", 3));
    poll_n(3);
    CHECK(g_disc == 0 && fake_sends_pending(c) == 0, "sent, the link kept");
}
#endif

#ifndef PT_PLATFORM_OT
/* As on a real Mac, where a read issued now is not finished until later. */
static void t_udp_burst_late(void)
{
    static const unsigned char f[] = {0, 2, MSG_F, 'h', 'i'};
    int i, round;
    start();
    accept_one(PEER_IP);
    fake_udp_late = 1;
    for (round = 1; round <= 5; round++) {
        for (i = 0; i < 12; i++) fake_udp(7355, f, sizeof(f), PEER_IP);
        poll_n(1);
        CHECK(g_msgs == 12 * round, "a burst goes in one poll, not one each");
    }
    fake_udp_late = 0;
    CHECK(fake_udp_misuse == 0, "buffers returned once, blocks not reissued");
}
#endif

/* One context a program: a second PT_Init would take the first one's. */
static void t_second_init(void)
{
    PT_Context *other = NULL;
    start();
    CHECK(PT_Init(&other, "again") == PT_ERR_ALREADY_RUNNING && !other,
          "no second one");
    accept_one(PEER_IP);
    CHECK(PT_Send(ctx, g_peer, MSG_F, "x", 1) == PT_OK, "the first goes on");
    PT_Shutdown(ctx);
}

/* Goodbye right behind a message still reaches the peer. */
static void t_send_then_disconnect(void)
{
    static unsigned char got[4096], w[4096];
    int c, frames;
    size_t n;
    start();
    c = accept_one(PEER_IP);
    TAKEN(PT_Send(ctx, g_peer, MSG_R, "bye", 3));
    PT_Disconnect(ctx, g_peer);
#ifndef PT_PLATFORM_OT
    fake_advance();     /* PT_Disconnect started it: no poll is needed */
    n = fake_sent(c, w, sizeof(w));
    CHECK(n >= 4 && w[n - 2] == 255, "the goodbye is already on its way");
#endif
    poll_n(3);
    n = fake_sent(c, w, sizeof(w));
    CHECK(wire_payload(c, got, &frames) == 3 && n >= 4 && w[n - 2] == 255,
          "message and goodbye both reach the peer");
    CHECK(fake_closed_orderly(c) && !fake_aborted(c),
          "closed in order, not aborted");
    fake_close(c, 1);
    poll_n(3);
    CHECK(!fake_aborted(c) && g_disc == 1, "release from the peer ends it");
}

/* What was still queued at PT_Disconnect goes out before the close. */
static void t_disconnect_backlog(void)
{
    static unsigned char msg[3000], got[8192], w[8192];
    int c, frames;
    size_t n;
    fake_free_mem = 1500000L;
    start();
    c = accept_one(PEER_IP);
    fill(msg, sizeof(msg), 3);
    fake_set_window(c, 100);
    TAKEN(PT_Send(ctx, g_peer, MSG_R, msg, sizeof(msg)));
    PT_Disconnect(ctx, g_peer);
    poll_n(3);
    fake_set_window(c, -1);
    poll_n(20);
    n = fake_sent(c, w, sizeof(w));
    CHECK(wire_payload(c, got, &frames) == (long)sizeof(msg) &&
          memcmp(got, msg, sizeof(msg)) == 0 && n >= 4 && w[n - 2] == 255,
          "queued bytes and goodbye all sent");
    CHECK(fake_closed_orderly(c) && !fake_aborted(c), "then closed in order");
}

/* A peer that never answers the close is reset after 8 s. */
static void t_disconnect_silent(void)
{
    int c, c2;
    start();
    c = accept_one(PEER_IP);
    PT_Disconnect(ctx, g_peer);
    fake_ticks += 6 * 60;
    poll_n(3);
    CHECK(!fake_aborted(c), "still waiting at 6 s");
    fake_ticks += 4 * 60;
    poll_n(3);
    CHECK(fake_aborted(c) == 1, "reset at 10 s");
    c2 = accept_one(OTHER_IP);
    CHECK(c2 >= 0 && g_conn == 2, "slot usable again");
}

/* A dial and a goodbye made long after the last poll are timed from when
   they are made. */
static void t_after_a_gap(void)
{
    int c;
    PT_Peer *p;
    start();
    disc_pkt(OTHER_IP);
    poll_n(2);
    p = PT_GetPeer(ctx, 0);
    fake_ticks += 16 * 60;
    disc_pkt(OTHER_IP);         /* still announcing, unread */
    g_errs = 0;
    CHECK(p && PT_Connect(ctx, p) == PT_OK, "dialling");
    poll_n(2);
    CHECK(g_errs == 0, "not timed out at once");
    fake_dial_result(fake_dialed(OTHER_IP), 1);
    poll_n(3);
    CHECK(g_conn == 1, "connected");
    c = accept_one(PEER_IP);
    fake_set_window(c, 0);
    fake_ticks += 16 * 60;
    PT_Disconnect(ctx, g_peer);
    poll_n(2);
    CHECK(!fake_aborted(c), "the goodbye is not given up on at once");
    fake_set_window(c, -1);
    poll_n(10);
    CHECK(fake_closed_orderly(c) && !fake_aborted(c), "and goes out");
}

static void dial_on_found(PT_Peer *p, void *u)
{
    (void)u;
    fake_ticks += 16 * 60;      /* a dialog before the answer */
    TAKEN(PT_Connect(ctx, p));
}

/* The same for a dial made by a callback that had held the poll up. */
static void t_dial_after_slow_callback(void)
{
    start();
    g_errs = 0;
    PT_OnPeerDiscovered(ctx, dial_on_found, NULL);
    disc_pkt(OTHER_IP);
    poll_n(1);
    disc_pkt(OTHER_IP);
    poll_n(3);
    CHECK(fake_dialed(OTHER_IP) >= 0 && g_errs == 0, "still dialling");
}

/* A redial while the old connection is still draining gets none of the old
   bytes. */
static void t_redial_while_closing(void)
{
    static unsigned char msg[3000], got[8192];
    int c, c2, frames;
    fake_free_mem = 1500000L;
    start();
    c = accept_one(PEER_IP);
    fill(msg, sizeof(msg), 5);
    fake_set_window(c, 100);
    TAKEN(PT_Send(ctx, g_peer, MSG_R, msg, sizeof(msg)));
    PT_Disconnect(ctx, g_peer);
    c2 = accept_one(PEER_IP);
    TAKEN(PT_Send(ctx, g_peer, MSG_R, "new", 3));
    poll_n(5);
    CHECK(c2 >= 0 && g_conn == 2 && wire_payload(c2, got, &frames) == 3 &&
          memcmp(got, "new", 3) == 0, "new connection carries only new data");
    CHECK(fake_aborted(c) == 1, "the old close is given up, not sent from "
          "a reused buffer");
}

/* Dialling a peer again while the old link still drains waits for it, so the
   last message and the goodbye get through. */
static void t_connect_while_closing(void)
{
    static unsigned char msg[3000], got[8192];
    int c, c2, n, frames;
    fake_free_mem = 1500000L;
    start();
    c = accept_one(PEER_IP);
    fill(msg, sizeof(msg), 5);
    fake_set_window(c, 100);
    TAKEN(PT_Send(ctx, g_peer, MSG_R, msg, sizeof(msg)));
    PT_Disconnect(ctx, g_peer);
    CHECK(PT_Connect(ctx, g_peer) == PT_OK, "redial accepted");
    fake_set_window(c, -1);
    poll_n(10);
    CHECK(wire_payload(c, got, &frames) == sizeof(msg),
          "the old link gets the whole message");
    n = (int)fake_sent(c, got, sizeof(got));
    CHECK(n >= 4 && got[n - 2] == 255 && !fake_aborted(c), "and the goodbye");
    c2 = fake_dialed(PEER_IP);
    CHECK(c2 >= 0, "then it dials");
    if (c2 < 0) return;
    fake_dial_result(c2, 1);
    poll_n(2);
    TAKEN(PT_Send(ctx, g_peer, MSG_R, "new", 3));
    poll_n(5);
    CHECK(g_conn == 2 && wire_payload(c2, got, &frames) == 3 &&
          memcmp(got, "new", 3) == 0, "new connection carries only new data");
}

static void leave_pkt(void)
{
    static const unsigned char d[] = {'P','T','L','K',3,1,1,'h','i',0};
    fake_udp(7353, d, sizeof(d), PEER_IP);
}

/* Giving up on the redial, or losing it, leaves the old close to finish. */
static void t_cancel_redial(void)
{
    static unsigned char got[4096];
    int c, c2, fails, frames;

    start();
    for (fails = 0; fails < 2; fails++) {
        disc_pkt(PEER_IP);
        poll_n(1);
        c = accept_one(PEER_IP);
        TAKEN(PT_Send(ctx, g_peer, MSG_R, "last", 4));
        PT_Disconnect(ctx, g_peer);
        CHECK(PT_Connect(ctx, g_peer) == PT_OK, "redial accepted");
        poll_n(3);
        c2 = fake_dialed(PEER_IP);
        CHECK(c2 >= 0, "it dials");
        if (c2 < 0) return;
        if (fails) {
            fake_dial_result(c2, 0);
        } else {
            leave_pkt();
        }
        poll_n(3);
        CHECK(!fake_aborted(c), fails ? "a failed dial leaves the old close"
                                      : "a dropped dial leaves the old close");
        fake_close(c, 1);
        poll_n(3);
        CHECK(fake_closed_orderly(c) && !fake_aborted(c) &&
              wire_payload(c, got, &frames) == 4, "and it ends in order");
    }
    PT_Shutdown(ctx);
}

/* A PT_Connect held behind an old link that will not drain. */
static int held_dial(void)
{
    static unsigned char msg[3000];
    int c;

    fake_free_mem = 1500000L;
    start();
    c = accept_one(PEER_IP);
    fill(msg, sizeof(msg), 5);
    fake_set_window(c, 0);
    TAKEN(PT_Send(ctx, g_peer, MSG_R, msg, sizeof(msg)));
    PT_Disconnect(ctx, g_peer);
    CHECK(PT_Connect(ctx, g_peer) == PT_OK, "redial accepted");
    poll_n(3);
    CHECK(fake_dialed(PEER_IP) < 0, "and held");
    return c;
}

/* A peer that leaves takes what was queued with it: the next one in its slot
   is dialled at once. */
static void t_leave_frees_slot(void)
{
    static const unsigned char leave[] = {'P','T','L','K',3,1,1,'h','i',0};
    static unsigned char msg[3000];
    int c;

    fake_free_mem = 1500000L;
    start();
    c = accept_one(PEER_IP);
    fill(msg, sizeof(msg), 5);
    fake_set_window(c, 0);
    TAKEN(PT_Send(ctx, g_peer, MSG_R, msg, sizeof(msg)));
    fake_udp(7353, leave, sizeof(leave), PEER_IP);
    poll_n(2);
    disc_pkt(OTHER_IP);
    poll_n(2);
    CHECK(PT_Connect(ctx, PT_GetPeer(ctx, 0)) == PT_OK, "dial accepted");
    poll_n(3);
    CHECK(fake_dialed(OTHER_IP) >= 0, "and under way at once");
}

/* The peer gets in first: that link serves, and nothing is dialled. */
static void t_held_dial_incoming(void)
{
    unsigned char one[16];
    int c, i;

    held_dial();
    c = accept_one(PEER_IP);
    CHECK(g_conn == 2, "the incoming link connects");
    for (i = 0; i < 2; i++) {       /* past the old close's 8 s */
        fake_ticks += 5 * 60;
        fake_feed(c, one, frame(one, MSG_R, "on", 2));
        poll_n(3);
    }
    CHECK(fake_dialed(PEER_IP) < 0, "nothing is dialled");
    CHECK(g_errs == 0 && g_disc == 1 && g_conn == 2, "and it stays up");
    PT_Shutdown(ctx);
}

/* PT_Disconnect does nothing on a peer whose dial waits, as on one being
   dialled: the old close goes on, and the dial follows it. */
static void t_held_dial_disconnect(void)
{
    int c = held_dial();
    PT_Disconnect(ctx, g_peer);
    poll_n(3);
    CHECK(!fake_aborted(c), "the old close goes on");
    fake_set_window(c, -1);
    poll_n(10);
    fake_ticks += 10 * 60;
    poll_n(3);
    CHECK(fake_dialed(PEER_IP) >= 0, "and the dial follows");
}

static void t_held_dial_no_drain(void)
{
    held_dial();
    fake_ticks += 6 * 60;
    poll_n(3);
    CHECK(fake_dialed(PEER_IP) < 0, "still held at 6 s");
    fake_ticks += 4 * 60;
    poll_n(3);
    CHECK(fake_dialed(PEER_IP) >= 0, "dialled once the close gives up");
    PT_Shutdown(ctx);
}

static void t_held_dial_fails(void)
{
    int c2;

    held_dial();
    fake_ticks += 10 * 60;
    poll_n(3);
    c2 = fake_dialed(PEER_IP);
    CHECK(c2 >= 0 && g_errs == 0, "dialled");
    if (c2 < 0) return;
    fake_dial_result(c2, 0);
    poll_n(3);
    CHECK(g_errs == 1, "on_error reports the failure");
    PT_Shutdown(ctx);
}

/* Restarting discovery right after leaving does not cut the close short. */
static void t_disconnect_then_rediscover(void)
{
    static unsigned char got[4096];
    int c, frames;
    start();
    c = accept_one(PEER_IP);
    TAKEN(PT_Send(ctx, g_peer, MSG_R, "bye", 3));
    PT_DisconnectAll(ctx);
    TAKEN(PT_StartDiscovery(ctx));
    poll_n(3);
    CHECK(wire_payload(c, got, &frames) == 3 && !fake_aborted(c),
          "last message survives the restart");
}

/* No orderly release: fall back to the abortive close. */
static void t_no_orderly_release(void)
{
    int c, c2;
    fake_no_orderly_release();
    start();
    c = accept_one(PEER_IP);
    PT_Disconnect(ctx, g_peer);
    poll_n(3);
#ifdef PT_PLATFORM_OT
    CHECK(fake_aborted(c) == 1, "aborted at once");
#else
    (void)c;
#endif
    c2 = accept_one(OTHER_IP);
    CHECK(c2 >= 0 && g_conn == 2, "slot usable again");
}

/* A refused dial is reported at once, not after the connect timeout. */
static void t_refused_dial(void)
{
    int c;
    PT_Peer *p;
    start();
    disc_pkt(OTHER_IP);
    poll_n(2);
    p = PT_GetPeer(ctx, 0);
    TAKEN(PT_Connect(ctx, p));
    c = fake_dialed(OTHER_IP);
    fake_dial_result(c, 0);
    poll_n(3);
    CHECK(g_errs == 1, "failure reported");
}

/* Discovery restarted while connected keeps the connection. */
static void t_discovery_restart(void)
{
    static unsigned char got[64];
    unsigned char one[16];
    int c, frames;
    start();
    c = accept_one(PEER_IP);
    PT_StopAnnouncing(ctx);
    TAKEN(PT_StartDiscovery(ctx));
    poll_n(2);
    TAKEN(PT_Send(ctx, g_peer, MSG_R, "hi", 2));
    fake_feed(c, one, frame(one, MSG_R, "yo", 2));
    poll_n(3);
    CHECK(g_disc == 0, "still connected");
    CHECK(wire_payload(c, got, &frames) == 2, "can still send");
    CHECK(g_msgs == 1, "can still receive");
    CHECK(fake_incoming(OTHER_IP) >= 0, "still listening");
}

/* Second PT_Connect while the first is in flight. */
static void t_double_connect(void)
{
    PT_Peer *p;
    int a;
    start();
    disc_pkt(OTHER_IP);
    poll_n(2);
    p = PT_GetPeer(ctx, 0);
    TAKEN(PT_Connect(ctx, p));
    a = fake_dialed(OTHER_IP);
    TAKEN(PT_Connect(ctx, p));
    fake_dial_result(a, 1);
    poll_n(3);
    CHECK(g_conn == 1, "first dial still the one that connects");
    CHECK(fake_dialed(OTHER_IP) == -1, "no second dial left behind");
}

/* A dead peer is noticed in about 8 seconds; a clock at zero counts too. */
static void t_timeout(void)
{
    int s;
    fake_ticks = 0;
    start();
    accept_one(PEER_IP);
    for (s = 0; s < 12 && !g_disc; s++) {
        fake_ticks += 60;
        poll_n(1);
    }
    CHECK(g_disc == 1 && g_reason == PT_TIMEOUT, "timed out");
    CHECK(s >= 7 && s <= 10, "after about 8 seconds");
}

/* A length that can never fit drops the link instead of stalling it. */
static void t_oversize(void)
{
    static const unsigned char f[] = {0xFF, 0xF0, MSG_R, 0, 1, 2};
    int c;
    start();
    c = accept_one(PEER_IP);
    fake_feed(c, f, sizeof(f));
    poll_n(3);
    CHECK(g_disc == 1 && g_reason == PT_DISCONNECT_ERROR, "disconnected");
}

/* The other end closes, in order or abortively, with and without goodbye. */
static void t_remote_close(void)
{
    static const char *const what[] = {
        "orderly: ERROR, data delivered", "abortive: ERROR, data delivered",
        "orderly after goodbye: QUIT", "abortive after goodbye: QUIT"
    };
    static const unsigned char bye[] = {0, 0, 255, 0};
    unsigned char one[16];
    int k, c;
    start();
    for (k = 0; k < 4; k++) {
        int orderly = !(k & 1), goodbye = k >= 2;
        int msgs = g_msgs, disc = g_disc;
        c = accept_one(PEER_IP);
        fake_feed(c, one, frame(one, MSG_R, "end", 3));
        if (goodbye) fake_feed(c, bye, sizeof(bye));
        /* an abortive close may discard data not yet read */
        if (!orderly) poll_n(2);
        fake_close(c, orderly);
        poll_n(4);
        CHECK(g_msgs == msgs + 1 && g_disc == disc + 1 &&
              g_reason == (goodbye ? PT_QUIT : PT_DISCONNECT_ERROR), what[k]);
    }
    CHECK(g_conn == 4, "the same peer got back in each time");
}

/* PT_Shutdown with sends still in flight releases everything. */
/* Between two polls the other end says goodbye, closes and calls again. */
static int g_no_close;

static void gone_and_back(int we_dialled, unsigned long ip)
{
    static const unsigned char bye[4] = {0, 0, 255, 0};
    int c, again;
    PT_Peer *p;
    start();
    if (we_dialled) {
        disc_pkt(ip);
        poll_n(2);
        p = PT_GetPeer(ctx, 0);
        CHECK(p && PT_Connect(ctx, p) == PT_OK, "dialling");
        c = fake_dialed(ip);
        fake_dial_result(c, 1);
        poll_n(3);
    } else {
        c = accept_one(ip);
    }
    CHECK(g_conn == 1 && g_disc == 0, "connected");
    fake_feed(c, bye, sizeof(bye));
    if (!g_no_close) fake_close(c, 1);
    again = fake_incoming(ip);
    poll_n(3);
    CHECK(g_disc == 1 && g_reason == PT_QUIT, "they quit");
    CHECK(g_conn == 2 && PT_GetPeerState(g_peer) == PT_PEER_CONNECTED,
          "and are back");
    CHECK(!fake_aborted(again), "on the new link");
}

static void t_gone_and_back_they_dialled(void) { gone_and_back(0, PEER_IP); }
/* OTHER_IP is above ours, PEER_IP below: whose dial wins differs. */
static void t_gone_and_back_we_dialled(void) { gone_and_back(1, OTHER_IP); }
static void t_gone_and_back_low(void) { gone_and_back(1, PEER_IP); }
/* The goodbye is in, the close behind it not yet. */
static void t_gone_and_back_no_fin(void)
{
    g_no_close = 1;
    gone_and_back(0, PEER_IP);
}

static void t_shutdown(void)
{
    static unsigned char msg[600];
    int a, b;
    PT_Peer *first;
    start();
    a = accept_one(PEER_IP);
    first = g_peer;
    b = accept_one(OTHER_IP);
    fake_set_window(a, 0);
    fake_set_window(b, 0);
    TAKEN(PT_Send(ctx, first, MSG_R, msg, sizeof(msg)));
    TAKEN(PT_Send(ctx, g_peer, MSG_R, msg, sizeof(msg)));
    PT_Disconnect(ctx, first); /* leaves a close lingering on MacTCP */
    PT_Shutdown(ctx);
    CHECK(fake_blocked == 0, "did not wait on the network");
    CHECK(fake_open_handles() == 0, "every stream released");
    CHECK(fake_allocated == 0, "every block freed");
    start();
    CHECK(accept_one(PEER_IP) >= 0 && g_conn == 3, "usable again");
}

static int s_dropped;
static void on_dropped(PT_Peer *p, PT_DisconnectReason why, void *data)
{
    (void)p;
    (void)why;
    (void)data;
    s_dropped++;
}

/* A forced quit: ExitToShell without PT_Shutdown. */
static void t_forced_quit(void)
{
    start();
    PT_OnDisconnected(ctx, on_dropped, NULL);
    accept_one(PEER_IP);
    CHECK(fake_exit_patched(), "ExitToShell is watched");
    ExitToShell();
    CHECK(fake_exits == 1, "the program ends all the same");
    CHECK(fake_open_handles() == 0 && fake_allocated == 0,
          "nothing left open behind it");
    CHECK(s_dropped == 0, "no callback on the way out");
    CHECK(!fake_exit_patched(), "the trap is put back");
}

static void t_quit_unwatches(void)
{
    start();
    PT_Shutdown(ctx);
    CHECK(!fake_exit_patched(), "PT_Shutdown takes the patch out");
    ExitToShell();
    CHECK(fake_exits == 1, "a plain exit");
}

/* Another patch on ours stays; ours then only passes the call on. */
static void t_quit_under_another_patch(void)
{
    start();
    fake_patch_over();
    PT_Shutdown(ctx);
    CHECK(fake_exit_patched(), "their patch is not thrown out");
    start();                    /* a second PT_Init patches no further */
    PT_Shutdown(ctx);
    ExitToShell();
    CHECK(fake_exits == 1, "and the chain still ends the program");
}

/* PT_Init failing at any point leaves nothing behind. */
static void fails_with(int init, int alloc, int no_sys_heap)
{
    PT_Context *c = NULL;
    fake_fail_init = init;
    fake_fail_alloc = alloc;
    fake_no_sys_heap = no_sys_heap;
    int ok = PT_Init(&c, "me") == PT_OK;
    if (ok) PT_Shutdown(c);
    CHECK(!init || !ok, "PT_Init fails");
    CHECK(fake_open_handles() == 0 && fake_allocated == 0, "nothing left");
    fake_fail_init = fake_fail_alloc = fake_no_sys_heap = 0;
}

static void t_failed_init(void)
{
    int kind, n, failed = 0, leaks = 0;
    for (kind = 0; kind < 3; kind++) {
        for (n = 1; n <= (kind == 2 ? 2 : 16); n++) {
            PT_Context *c = NULL;
            fake_fail_alloc = kind == 0 ? n : 0;
            fake_fail_create = kind == 1 ? n : 0;
            fake_fail_init = kind == 2 ? n : 0;
            if (PT_Init(&c, "me") == PT_OK) PT_Shutdown(c);
            else failed++;
            leaks += fake_open_handles() != 0 || fake_allocated != 0;
            fake_fail_alloc = fake_fail_create = fake_fail_init = 0;
        }
    }
    printf("  %d of 34 attempts failed\n", failed);
    fails_with(1, 0, 0);        /* no driver, or no Open Transport */
    fails_with(2, 0, 0);        /* no address */
#ifndef PT_PLATFORM_OT
    for (n = 1; n <= 16; n++) fails_with(0, n, 1);
#else
    fake_fail_bind();           /* the listener's */
    fails_with(0, 0, 0);
    fake_fail_udp = 1;
    fails_with(0, 0, 0);
    fake_fail_udp = 2;          /* the second UDP port */
    fails_with(0, 0, 0);
#endif
    CHECK(failed >= 6, "the failures were reported");
    CHECK(leaks == 0, "no stream or memory left behind");
    start();
    CHECK(accept_one(PEER_IP) >= 0 && g_conn == 1, "a later PT_Init works");
}

/* Every peer's buffers lie inside the one block the core asked for. */
static int buffers_inside_the_block(void)
{
    const PT_Context_Internal *in = (const PT_Context_Internal *)ctx;
    const long *block = (const long *)in->memory_block;
    const unsigned char *end = (const unsigned char *)block + block[-2];
    int i;

    for (i = 0; i < in->max_peers; i++) {
        const PT_Peer_Internal *p = &in->peers[i];

        if (p->tcp_send_buf + p->tcp_send_size > end ||
            p->txq + p->txq_size > end) return 0;
    }
    return 1;
}

static PT_Status init_status(void)
{
    PT_Context *c = NULL;
    PT_Status status = PT_Init(&c, "me");

    if (status == PT_OK) PT_Shutdown(c);
    return status;
}

/* PT_Init says which kind of thing stopped it, and leaves nothing open. */
static void t_init_status(void)
{
    fake_fail_init = 1;
    CHECK(init_status() == PT_ERR_NO_NETWORK, "no driver: no network");
    fake_fail_init = 2;
    CHECK(init_status() == PT_ERR_NO_NETWORK, "no address: no network");
    fake_fail_init = 0;
    fake_fail_alloc = 1;
    CHECK(init_status() == PT_ERR_NO_MEMORY, "no context: no memory");
    fake_fail_alloc = 2;
    CHECK(init_status() == PT_ERR_NO_MEMORY, "no buffers: no memory");
    fake_fail_alloc = 0;
    fake_fail_upp = 1;
    CHECK(init_status() == PT_ERR_NO_MEMORY, "no callback: no memory");
    CHECK(fake_open_handles() == 0 && fake_allocated == 0, "nothing left");
    fake_port_taken();
    CHECK(init_status() == PT_ERR_PORT_TAKEN, "a port another has");
    CHECK(fake_open_handles() == 0 && fake_allocated == 0, "nothing left");
#ifdef PT_PLATFORM_OT
    fake_port_held(1);
    CHECK(init_status() == PT_ERR_PORT_TAKEN, "7354 held: -3154 means it too");
    fake_port_held(0);
    fake_bind_elsewhere(1);
    CHECK(init_status() == PT_ERR_PORT_TAKEN, "bound, but not on 7354");
    fake_bind_elsewhere(0);
    CHECK(fake_open_handles() == 0 && fake_allocated == 0, "nothing left");
    fake_refuse_option(1);
    CHECK(init_status() == PT_OK, "no reuse granted: a free port still binds");
    fake_refuse_option(0);
    fake_port_lingers();
    CHECK(init_status() == PT_OK, "a start right after quitting");
#endif
    fake_fail_create = 1;
    CHECK(init_status() == PT_ERR_INIT, "anything else: see the log");
    fake_fail_create = 0;
    CHECK(init_status() == PT_OK, "and then it starts");
}

/* PT_Shutdown is abortive (peertalk.h): no close is begun that nothing
   will poll to its end. */
static void t_shutdown_begins_no_close(void)
{
    int c;

    start();
    c = accept_one(PEER_IP);
    PT_Shutdown(ctx);
    CHECK(!fake_closed_orderly(c), "no orderly close begun");
    CHECK(fake_open_handles() == 0, "all released");
}

static void shut_on_found(PT_Peer *p, void *u)
{
    (void)p; (void)u;
    g_conn++;
    PT_Shutdown(ctx);
}

/* PT_Shutdown from a callback: the rest of that poll starts no new dial. */
static void t_shutdown_in_poll(void)
{
    int before;

    start();
    PT_EnableAutoMesh(ctx, 1);
    PT_OnPeerDiscovered(ctx, shut_on_found, NULL);
    before = fake_dials;
    disc_pkt(PEER_IP + 40UL);    /* higher than ours: we would dial it */
    while (g_conn == 0) poll_n(1);      /* shuts down in this poll */
    CHECK(fake_dials == before, "nothing dialled");
    CHECK(fake_open_handles() == 0, "shut down");
}

/* 4 MB machine: seven peers at most, and little memory. */
static void t_memory(void)
{
    int i, accepted = 0;
    fake_free_mem = 2500000L;
    start();
    printf("  allocated %ld bytes\n", fake_allocated);
    CHECK(fake_allocated < 250000L, "under 250 KB");
    CHECK(buffers_inside_the_block(), "the peers' buffers are all inside it");
    for (i = 0; i < PT_MAC_MAX_PEERS + 2; i++) {
        accept_one(PEER_IP + 10UL + (unsigned long)i);
    }
    accepted = g_conn;
    CHECK(accepted == PT_MAC_MAX_PEERS, "as many links as the build allows");
#ifndef PT_PLATFORM_OT
    accepted = fake_tcp_aborts();
    accept_one(PEER_IP + 30UL);
    CHECK(fake_tcp_aborts() > accepted, "one too many is reset");
    CHECK(fake_listening() == 1, "and its stream listens again");
#else
    CHECK(fake_aborted(accept_one(PEER_IP + 30UL)) == 1,
          "one too many is reset");
#endif
}

/* More memory than a long can multiply: the largest sizes, not the least. */
static void t_memory_huge(void)
{
    fake_free_mem = LONG_MAX;
    start();
    CHECK(fake_allocated > 250000L, "not the small tier");
}

#ifndef PT_PLATFORM_OT
/* MacTCP's least for each stream where memory is short, its recommended
   8 KB where there is room. */
static void t_stream_buffer(void)
{
    fake_free_mem = 2500000L;
    start();
    CHECK(fake_tcp_rcv_len == 4096UL, "4 KB a stream on a small machine");
    PT_Shutdown(ctx);
    fake_free_mem = 3000000L;
    start();
    CHECK(fake_tcp_rcv_len == 8192UL, "8 KB with room");
}
#endif

static void on_conn_send(PT_Peer *p, void *u)
{
    (void)u;
    g_conn++;
    g_peer = p;
    TAKEN(PT_Send(ctx, p, MSG_R, "hello", 5));
}

/* A message sent from on_connected, for a connection we accepted. */
static void t_send_on_accept(void)
{
    static unsigned char got[4096];
    int c, frames;
    start();
    PT_OnConnected(ctx, on_conn_send, NULL);
    c = accept_one(PEER_IP);
    poll_n(3);
    CHECK(g_conn == 1 && g_disc == 0, "connected and stays up");
    CHECK(c >= 0 && wire_payload(c, got, &frames) == 5, "greeting arrives");
}

static int g_old_conn, g_old_aborted;

static void on_conn_redial(PT_Peer *p, void *u)
{
    on_conn_send(p, u);
    g_old_aborted = fake_aborted(g_old_conn);
}

/* The new link's first send takes the buffer an old close may still be
   sending from: that close is stopped first, not at the next poll. */
static void t_send_on_redial(void)
{
    static unsigned char msg[3000];
    fake_free_mem = 1500000L;
    start();
    g_old_conn = accept_one(PEER_IP);
    fill(msg, sizeof(msg), 5);
    fake_set_window(g_old_conn, 100);
    TAKEN(PT_Send(ctx, g_peer, MSG_R, msg, sizeof(msg)));
    PT_Disconnect(ctx, g_peer);
    PT_OnConnected(ctx, on_conn_redial, NULL);
    accept_one(PEER_IP);
#ifndef PT_PLATFORM_OT  /* Open Transport copies what it is given */
    CHECK(g_old_aborted == 1, "stopped before the new data is queued");
#endif
    PT_Shutdown(ctx);
}

#ifndef PT_PLATFORM_OT   /* Open Transport copies what it is given */
/* A close whose last send is still under way, its peer back and gone again:
   the record is idle, and a newcomer borrows its buffers.  The old send
   is stopped before those are written. */
/* A link closed with a send under way, its record's buffers then lent to a
   newcomer, g_peer. */
static int lend_while_sending(void)
{
    PT_Peer *first;
    int c, again, late, i;

    fake_free_mem = 2500000L;
    start();
    c = accept_one(PEER_IP);
    first = g_peer;
    for (i = 1; i < 3; i++) accept_one(PEER_IP + 10UL + (unsigned long)i);
    for (i = 30; i < 27 + PT_MAC_MAX_PEERS; i++) {  /* not linked: every */
        disc_pkt(PEER_IP + (unsigned long)i);   /* record with buffers */
        poll_n(1);                              /* is taken */
    }
    fake_set_window(c, 0);
    TAKEN(PT_Send(ctx, first, MSG_R, "old", 3));
    PT_Disconnect(ctx, first);
    poll_n(2);
    CHECK(fake_sends_pending(c) > 0 && g_conn == 3, "a send under way");
    again = accept_one(PEER_IP);
    CHECK(again >= 0 && g_conn == 4, "back over a new link");
    fake_close(again, 0);
    poll_n(3);
    CHECK(!fake_aborted(c) && fake_sends_pending(c) > 0,
          "a reset link does not end the older close");
    late = accept_one(OTHER_IP);
    CHECK(late >= 0 && g_conn == 5 && g_peer != first &&
          ((PT_Peer_Internal *)first)->tcp_send_buf == NULL,
          "a record more borrows its buffers");
    CHECK(fake_sends_pending(c) > 0, "the old send still under way");
    return c;
}

static void t_lent_while_sending(void)
{
    int c = lend_while_sending();
    TAKEN(PT_Send(ctx, g_peer, MSG_R, "new", 3));
    CHECK(fake_sends_pending(c) == 0, "stopped before its buffer is written");
}

/* The old send has since finished: its link is left to close in order. */
static void t_lent_after_sending(void)
{
    int c = lend_while_sending();
    fake_set_window(c, -1);
    fake_advance();
    CHECK(fake_sends_pending(c) == 0, "the old send is done");
    TAKEN(PT_Send(ctx, g_peer, MSG_R, "new", 3));
    CHECK(!fake_aborted(c), "not reset");
}
#endif

/* Only one close per peer lingers: the next one gives the first up. */
static void t_closed_twice(void)
{
    int c;
    start();
    c = accept_one(PEER_IP);
    PT_Disconnect(ctx, g_peer);
    poll_n(2);
    CHECK(!fake_aborted(c), "the first close still waits for the peer");
    accept_one(PEER_IP);
    PT_Disconnect(ctx, g_peer);
    CHECK(fake_aborted(c) == 1, "given up for the second");
}

static void on_conn_leave(PT_Peer *p, void *u)
{
    (void)u;
    g_conn++;
    PT_Disconnect(ctx, p);
}

/* Refusing a caller from on_connected is a goodbye, not a reset. */
static void t_disconnect_on_accept(void)
{
    static unsigned char w[64];
    int c;
    size_t n;
    start();
    PT_OnConnected(ctx, on_conn_leave, NULL);
    c = accept_one(PEER_IP);
    poll_n(3);
    n = fake_sent(c, w, sizeof(w));
    CHECK(g_conn == 1 && g_disc == 1, "accepted, then left");
    CHECK(n >= 4 && w[n - 2] == 255, "the goodbye reaches the caller");
    CHECK(!fake_aborted(c), "no reset");
}

#ifdef PT_PLATFORM_MACTCP
/* Data that arrives during our close must be read, or MacTCP never says the
   peer has closed. */
static void t_close_unread_data(void)
{
    unsigned char one[16];
    int c, before;
    start();
    c = accept_one(PEER_IP);
    PT_Disconnect(ctx, g_peer);
    for (before = 0; before < 40; before++) {     /* 320 bytes */
        fake_feed(c, one, frame(one, MSG_R, "late", 4));
    }
    fake_close(c, 1);
    before = fake_tcp_aborts();
    poll_n(5);
    CHECK(fake_unread(c) == 0, "the late data is read");
    CHECK(fake_tcp_aborts() > before, "the close finishes at once");
}

/* The peer closes first: our close does not wait for a second notice. */
static void t_peer_closed_first(void)
{
    int c, before;
    start();
    c = accept_one(PEER_IP);
    before = fake_tcp_aborts();
    fake_close(c, 1);
    poll_n(5);
    CHECK(g_disc == 1, "reported");
    CHECK(fake_tcp_aborts() > before, "the stream is finished with at once");
}
#endif

#ifdef PT_PLATFORM_OT
/* A peer that answers our close, with data still on the way or with a
   reset, frees the endpoint at once. */
/* A link PeerTalk has given up on is not closed in the background, however
   well the transport thinks of it. */
static void t_close_given_up(void)
{
    int c;
    start();
    c = accept_one(PEER_IP);
    ((PT_Peer_Internal *)g_peer)->tx_failed = 1;
    PT_Disconnect(ctx, g_peer);
    CHECK(fake_aborted(c) && !fake_closed_orderly(c), "closed at once");
}

static void t_close_is_answered(void)
{
    unsigned char one[16];
    int c, round;
    fake_fail_create = FIRST_POOL_CREATE + 1;       /* one in the pool */
    start();
    for (round = 0; round < 2; round++) {
        c = accept_one(PEER_IP);
        CHECK(c >= 0 && g_conn == round + 1, "the endpoint is free");
        PT_Disconnect(ctx, g_peer);
        if (round == 0) {
            fake_feed(c, one, frame(one, MSG_R, "late", 4));
            fake_close(c, 1);
        } else {
            fake_close(c, 0);
        }
        poll_n(3);
    }
    accept_one(PEER_IP);
    CHECK(g_conn == 3, "after a reset too");
}

/* The peer closes first: we release as well, and nothing is reset. */
static void t_peer_closed_first(void)
{
    int c;
    start();
    c = accept_one(PEER_IP);
    fake_close(c, 1);
    poll_n(5);
    CHECK(g_disc == 1, "reported");
    CHECK(fake_closed_orderly(c), "our release follows");
    fake_ticks += 10 * 60;
    poll_n(3);
    CHECK(!fake_aborted(c), "and nothing is left to time out");
}

/* Data announced while a dial is under way is not a refusal. */
static void t_data_before_confirm(void)
{
    unsigned char one[16];
    int c;
    start();
    disc_pkt(OTHER_IP);
    poll_n(2);
    TAKEN(PT_Connect(ctx, PT_GetPeer(ctx, 0)));
    c = fake_dialed(OTHER_IP);
    fake_feed(c, one, frame(one, MSG_R, "early", 5));
    g_errs = 0;
    poll_n(2);
    CHECK(g_errs == 0 && g_conn == 0, "still dialling");
    fake_dial_result(c, 1);
    poll_n(3);
    CHECK(g_conn == 1 && g_msgs == 1, "connected, and the message is read");
}

static void t_connect_call_fails(void)
{
    PT_Peer *p;
    start();
    disc_pkt(OTHER_IP);
    poll_n(2);
    p = PT_GetPeer(ctx, 0);
    fake_fail_connect();
    CHECK(PT_Connect(ctx, p) != PT_OK, "PT_Connect reports it");
    CHECK(PT_Connect(ctx, p) == PT_OK && fake_dialed(OTHER_IP) >= 0,
          "and the next try dials");
}

/* The goodbye arrives while the peer's new call is still being accepted. */
static void t_left_during_accept(void)
{
    static const unsigned char bye[4] = {0, 0, 255, 0};
    int c;
    start();
    c = accept_one(PEER_IP);
    fake_incoming(PEER_IP);
    poll_n(1);
    fake_feed(c, bye, sizeof(bye));
    poll_n(3);
    CHECK(g_disc == 1 && g_reason == PT_QUIT, "they quit");
    CHECK(g_conn == 2, "and are back");
}

/* PT_Shutdown resets a close that has not finished. */
static void t_shutdown_resets(void)
{
    int c;
    start();
    c = accept_one(PEER_IP);
    fake_set_window(c, 0);
    TAKEN(PT_Send(ctx, g_peer, MSG_R, "x", 1));
    PT_Disconnect(ctx, g_peer);
    PT_Shutdown(ctx);
    CHECK(fake_aborted(c) == 1, "reset");
}

#ifdef PT_PLATFORM_OT
/* PT_Shutdown resets a link that has news nobody has read: else OT refuses
   the reset, and the link closes the slow way on the listener's port. */
static void t_shutdown_resets_unread(void)
{
    int c;
    start();
    c = accept_one(PEER_IP);
    fake_close(c, 1);
    PT_Shutdown(ctx);
    CHECK(fake_aborted(c) == 1, "reset with a release unread");
    CHECK(!fake_abort_pending(c), "and over before the endpoint closes");
}
#endif

/* A queued caller gives up as we turn it away. */
static void t_refusal_after_abort(void)
{
    start();
    fake_fail_accept();
    accept_one(PEER_IP);
    fake_listener_abort(0);
    poll_n(3);
    accept_one(OTHER_IP);
    CHECK(g_conn == 1, "the next caller still gets in");
}

/* One pool endpoint: a refused accept must leave it free. */
static void t_accept_refused_frees(void)
{
    fake_fail_create = FIRST_POOL_CREATE + 1;
    start();
    fake_fail_accept_sync();
    accept_one(PEER_IP);
    accept_one(OTHER_IP);
    CHECK(g_conn == 1, "the next caller has the endpoint at once");
}

/* A failure once settled is not held against a later accept. */
static void t_failure_settled_once(void)
{
    int refused;
    fake_accept_cookie_opaque();
    start();
    fake_fail_accept();
    accept_one(PEER_IP);
    poll_n(3);
    refused = fake_refusals();
    fake_hang_accept();
    accept_one(OTHER_IP);
    poll_n(3);
    CHECK(refused > 0 && fake_refusals() == refused,
          "the later accept is left to finish");
}
#endif

/* The only stream is in use: there is nothing to dial with. */
static void t_no_stream_to_dial(void)
{
    fake_fail_create = FIRST_POOL_CREATE + 1;
    start();
    accept_one(PEER_IP);
    disc_pkt(OTHER_IP);
    poll_n(2);
    CHECK(PT_Connect(ctx, PT_GetPeer(ctx, 1)) == PT_ERR_NO_ROOM,
          "PT_Connect says there is no room");
    CHECK(g_disc == 0, "and the link in use is kept");
}

/* A send that completes with an error ends the link, and only that link. */
static void t_send_fails(void)
{
    static unsigned char got[4096];
    int c, frames, round;
    fake_fail_create = FIRST_POOL_CREATE + 2;       /* the streams come round */
    start();
    for (round = 0; round < 2; round++) {
        c = accept_one(PEER_IP);
        g_disc = 0;
        fake_fail_send(c);
        CHECK(PT_Send(ctx, g_peer, MSG_R, "x", 1) == PT_ERR_SEND_FAILED,
              "told so");
        poll_n(3);
        CHECK(g_disc == 1 && g_reason == PT_DISCONNECT_ERROR,
              "a failed send drops the link");
    }
    c = accept_one(PEER_IP);
    g_disc = 0;
    TAKEN(PT_Send(ctx, g_peer, MSG_R, "y", 1));
    poll_n(5);
    CHECK(g_disc == 0 && wire_payload(c, got, &frames) == 1,
          "the next link stays up");
    fake_set_window(c, 0);
    TAKEN(PT_Send(ctx, g_peer, MSG_R, "z", 1));
    PT_Disconnect(ctx, g_peer);
    fake_fail_send(c);
    fake_set_window(c, -1);
    poll_n(3);
    CHECK(fake_aborted(c), "and one failing during a close resets it");
}

/* The send call returned; the failure only shows afterwards. */
static void t_send_fails_later(void)
{
    start();
    {
        int c = accept_one(PEER_IP);
        g_disc = 0;
        fake_set_window(c, 0);
        TAKEN(PT_Send(ctx, g_peer, MSG_R, "x", 1));
        fake_fail_send(c);
        fake_set_window(c, -1);
        fake_advance();
        poll_n(3);
        CHECK(g_disc == 1 && g_reason == PT_DISCONNECT_ERROR,
              "a send that fails later drops the link");
    }
}

/* Starting discovery again does not wait out the old interval. */
static void t_restart_announces(void)
{
    int sent;
    start();
    poll_n(2);
    PT_StopAnnouncing(ctx);
    TAKEN(PT_StartDiscovery(ctx));
    sent = fake_udp_writes(1);
    poll_n(2);
    CHECK(fake_udp_writes(1) > sent, "announced at the first poll");
}

static void t_udp_payload(void)
{
    static const unsigned char head[3] = {1, 44, MSG_F};   /* 300 bytes */
    unsigned char last[1500], big[302];
    size_t n;
    start();
    accept_one(PEER_IP);
    CHECK(PT_Send(ctx, g_peer, MSG_F, "fast!", 5) == PT_OK, "sent");
    n = fake_udp_last(last, sizeof(last));
    CHECK(n >= 5 && memcmp(last + n - 5, "fast!", 5) == 0,
          "the datagram carries it");
    /* from an even address and an odd one: a backend may copy either way */
    memset(big, 'x', sizeof(big));
    for (n = 0; n < 2; n++) {
        CHECK(PT_Send(ctx, g_peer, MSG_F, big + n, 300) == PT_OK, "sent");
        CHECK(fake_udp_last(last, sizeof(last)) == 303 &&
              memcmp(last, head, 3) == 0 && memcmp(last + 3, big, 300) == 0,
              "header and payload, whole");
        poll_n(1);
    }
}

/* Each datagram in is as long as the network says: a short one whole, a long
   one whole, and one cut short of what its header claims not at all. */
static void t_udp_lengths(void)
{
    unsigned char d[303], want[300];
    size_t i;

    start();
    accept_one(PEER_IP);
    for (i = 0; i < sizeof(want); i++) want[i] = (unsigned char)i;
    memcpy(d + 3, want, sizeof(want));
    d[2] = MSG_F;
    d[0] = 0;
    d[1] = 10;
    fake_udp(7355, d, 13, PEER_IP);
    poll_n(1);
    CHECK(g_rxlen == 10 && !memcmp(g_rx, want, 10), "a short one");
    d[0] = 1;
    d[1] = 44;
    g_rxlen = 0;
    fake_udp(7355, d, sizeof(d), PEER_IP);
    poll_n(1);
    CHECK(g_rxlen == 300 && !memcmp(g_rx, want, 300), "a long one");
    g_rxlen = 0;
    fake_udp(7355, d, 200, PEER_IP);
    poll_n(1);
    CHECK(g_rxlen == 0, "a cut one is dropped");
}

/* The other end says goodbye and closes; we send before the next poll. */
static void t_send_after_their_close(void)
{
    static const unsigned char bye[4] = {0, 0, 255, 0};
    int c;
    start();
    c = accept_one(PEER_IP);
    fake_feed(c, bye, sizeof(bye));
    fake_close(c, 1);
    TAKEN(PT_Send(ctx, g_peer, MSG_R, "late", 4));
    poll_n(3);
    CHECK(g_disc == 1 && g_reason == PT_QUIT, "they quit, no error");
}

static char g_log[4096];
static int g_bad_moves;     /* link moves core's table does not allow */

static void keep_line(const char *msg, int len, void *u)
{
    size_t have = strlen(g_log);
    (void)u;
    if (strstr(msg, "Bad link move")) g_bad_moves++;
    if (have + (size_t)len + 2 < sizeof(g_log)) {
        sprintf(g_log + have, "%.*s\n", len, msg);
    }
}

static void keep_log_at(ClogLevel level)
{
    g_log[0] = '\0';
    clog_set_file("/dev/null");
    clog_init("test", level);
    clog_set_network_sink(keep_line, NULL);
}

static void keep_log(void)
{
    keep_log_at(CLOG_LVL_DBG);
}

static int log_lines_with(const char *word)
{
    const char *at;
    int n = 0;

    for (at = g_log; (at = strstr(at, word)) != NULL; at++) n++;
    return n;
}

/* A Mac with next to nothing free still asks for two links. */
static void t_memory_floor(void)
{
    fake_free_mem = 40000L;
    keep_log_at(CLOG_LVL_INFO);
    setup();
    CHECK(log_lines_with("Mac sizing: 2 links") == 1, "two links");
    PT_Shutdown(ctx);
    clog_shutdown();
}

#ifdef PT_PLATFORM_OT
/* The log wired to the debug broadcast, as games do it. */
static void debug_line(const char *msg, int len, void *u)
{
    (void)u;
    PT_DebugSend(ctx, msg, (size_t)len);
}

/* An ICMP error met while sending a debug line does not put another line in
   its place. */
static void t_debug_line_past_udp_error(void)
{
    static unsigned char got[512];
    size_t n;

    start();
    PT_StartDebugBroadcast(ctx, 0);
    keep_log();
    clog_set_network_sink(debug_line, NULL);
    fake_udp_error(7353);
    fake_udp_error(7355);
    PT_DebugSend(ctx, "mine", 4);
    n = fake_udp_last(got, sizeof(got));
    CHECK(n > 5 && memcmp(got + n - 5, "mine\n", 5) == 0, "the line sent");
    clog_set_network_sink(NULL, NULL);
}

/* One accept failing leaves the others under way. */
static void t_one_accept_of_two_fails(void)
{
    start();
    fake_fail_accept();
    fake_incoming(PEER_IP);
    fake_incoming(OTHER_IP);
    poll_n(4);
    CHECK(g_conn == 1, "the second caller still gets in");
}

/* An endpoint that will not rebind is retried, not replaced. */
static void t_rebind_fails(void)
{
    int opens, i;
    fake_no_orderly_release();
    start();
    accept_one(PEER_IP);
    opens = fake_opens();
    fake_fail_bind();
    PT_Disconnect(ctx, g_peer);
    CHECK(fake_opens() == opens, "no endpoint opened during play");
    CHECK(fake_unbound() == 1, "the bind did fail");
    keep_log();
    for (i = 0; i < 5; i++) {       /* it goes on failing */
        fake_fail_bind();
        fake_ticks += 2 * 60;
        poll_n(1);
    }
    CHECK(log_lines_with("; will retry") == 1, "and said once a minute");
    i = fake_bind_tries();
    fake_fail_bind();
    poll_n(5);
    CHECK(fake_bind_tries() == i, "tried once a second, not every poll");
    fake_fail_bind();
    fake_ticks += 90 * 60;
    poll_n(1);
    keep_log();
    fake_ticks += 90 * 60;
    poll_n(2);
    CHECK(fake_unbound() == 0 && fake_opens() == opens, "bound again later");
    CHECK(log_lines_with("; will retry") == 0, "and no warning for that");
    accept_one(OTHER_IP);
    CHECK(g_conn == 2, "and connections go on");
}

/* OTAccept that fails after returning noErr. */
static void t_accept_fails(void)
{
    start();
    fake_fail_accept();
    accept_one(PEER_IP);
    poll_n(3);
    CHECK(g_conn == 0, "no connection reported");
    accept_one(PEER_IP);
    CHECK(g_conn == 1, "next one works");
}

/* An accept that timed out may report its failure afterwards: that is not
   the failure of the accept now pending.  A cookie that is the endpoint
   cannot say which of two accepts on it failed, so there the late one comes
   before the next caller takes that endpoint. */
static int g_form_listener_only;    /* the cookie names no endpoint */

static void late_failure(int arrives)
{
    int early = arrives && !g_form_listener_only;

    start();
    fake_hang_accept();
    accept_one(PEER_IP);
    fake_ticks += 9 * 60;
    poll_n(2);
    if (!arrives) {
        fake_ticks += 9 * 60;
        poll_n(2);
    }
    if (early) {
        fake_late_accept_error(arrives);
        PT_Poll(ctx);
    }
    fake_incoming(OTHER_IP);
    PT_Poll(ctx);                   /* accepted, not yet connected */
    if (!early) fake_late_accept_error(arrives);
    PT_Poll(ctx);
    poll_n(3);
}

static void t_accept_fails_late(void)
{
    int refused;

    late_failure(1);
    CHECK(g_conn == 1, "the next caller is not refused for it");
    refused = fake_refusals();
    fake_fail_accept();
    accept_one(PEER_IP + 9);
    CHECK(fake_refusals() == refused + 1, "a later failure is acted on");
    PT_Shutdown(ctx);
}

/* If it never does, later failures are still acted on at once. */
static void t_accept_never_fails(void)
{
    late_failure(0);
    CHECK(g_conn == 0, "that failure was the pending accept's");
    accept_one(PEER_IP + 9);
    CHECK(g_conn == 1, "and the listener is free again");
    PT_Shutdown(ctx);
}

/* An accept still pending when TickCount wraps is given up in its time. */
static void t_accept_across_wrap(void)
{
    fake_ticks = 4000000000UL;
    start();
    fake_hang_accept();
    accept_one(PEER_IP);
    fake_ticks = 600;
    poll_n(2);
    fake_ticks += 10 * 60;
    poll_n(2);
    accept_one(OTHER_IP);
    CHECK(g_conn == 1, "the listener is free again");
}

static void t_two_accepts(void)
{
    t_one_accept_of_two_fails();
    accept_one(PEER_IP + 9);
    CHECK(g_conn == 2, "and later callers too");
}

/* Every accept failure, under each form the cookie may take. */
#define UNDER_EACH_COOKIE(name) \
    static void name##_listener(void) \
    { g_form_listener_only = 1; fake_accept_cookie_listener(); name(); } \
    static void name##_opaque(void) \
    { g_form_listener_only = 1; fake_accept_cookie_opaque(); name(); }
UNDER_EACH_COOKIE(t_accept_fails)
UNDER_EACH_COOKIE(t_two_accepts)
UNDER_EACH_COOKIE(t_accept_fails_late)
UNDER_EACH_COOKIE(t_accept_never_fails)

/* A flood of callers cannot hold PT_Poll: a few are taken each time, and
   the rest at the next without another event. */
static void t_accept_bounded(void)
{
    int i, taken;
    start();
    for (i = 0; i < 20; i++) fake_incoming(OTHER_IP + i);
    poll_n(1);
    taken = 20 - fake_listener_queued();
    CHECK(taken > 0 && taken <= 4, "one poll takes a few callers");
    poll_n(10);
    CHECK(fake_listener_queued() == 0, "the others follow");
    CHECK(g_conn == PT_MAC_MAX_PEERS, "and every link is taken");
}

/* OTAccept itself failing: the call is refused so the next one is not held
   back. */
static void t_accept_refused_sync(void)
{
    start();
    fake_fail_accept_sync();
    accept_one(PEER_IP);
    CHECK(g_conn == 0, "no connection reported");
    accept_one(OTHER_IP);
    CHECK(g_conn == 1, "the next one is not held back");
}

/* Aborting connections must not cost endpoints. */
static void t_abort_keeps_pool(void)
{
    int i, c;
    fake_no_orderly_release();
    start();
    for (i = 0; i < 20; i++) {
        c = accept_one(PEER_IP);
        if (c < 0 || g_conn != i + 1) break;
        PT_Disconnect(ctx, g_peer);
        poll_n(2);
    }
    CHECK(g_conn == 20, "twenty connections in turn");
    CHECK(fake_open_handles() >= 10, "no endpoint was closed");
}
#endif

static void t_no_streams(void)
{
    PT_Context *c = (PT_Context *)&fake_ticks;  /* must not survive */
    fake_fail_create = FIRST_POOL_CREATE;
    CHECK(PT_Init(&c, "me") != PT_OK && !c, "PT_Init fails");
    CHECK(fake_allocated == 0 && fake_open_handles() == 0, "nothing left over");
}

/* PT_Init with one create failing: 1 if a line of the log has both words. */
static int init_logs(int *which, int n, const char *port, const char *also)
{
    PT_Context *c = NULL;
    char *line;
    int found = 0;

    g_log[0] = '\0';
    *which = n;
    if (PT_Init(&c, "me") == PT_OK) PT_Shutdown(c);
    *which = 0;
    for (line = strtok(g_log, "\n"); line; line = strtok(NULL, "\n")) {
        if (strstr(line, port) && strstr(line, also)) found = 1;
    }
    return found;
}

/* A stream that will not open names its port and the system's error. */
static void t_init_says_why(void)
{
#ifdef PT_PLATFORM_OT
    const char *tcp = "tcp", *code = ": -";
#else
    const char *tcp = "port 7354", *code = "error -1";
#endif
    keep_log_at(CLOG_LVL_INFO);     /* what the troubleshooting guide says */
    CHECK(init_logs(&fake_fail_udp, 1, "port 7353", code), "discovery UDP");
    CHECK(init_logs(&fake_fail_udp, 2, "port 7355", code), "message UDP");
    CHECK(init_logs(&fake_fail_create, 1, tcp, code), "TCP");
    keep_log();
    setup();
    CHECK(log_lines_with("Only ") == 0, "a whole pool is not remarked on");
    clog_shutdown();
}

#define MANY_IP(i) (PEER_IP + 100UL + (unsigned long)(i))

static PT_Peer *peer_at(unsigned long ip)
{
    int i;
    for (i = 0; i < PT_GetPeerCount(ctx); i++) {
        PT_Peer *p = PT_GetPeer(ctx, i);
        if (((const PT_Peer_Internal *)p)->ip_addr == ip) return p;
    }
    return NULL;
}

static void hear_many(int n)
{
    int i;
    for (i = 0; i < n; i++) disc_pkt(MANY_IP(i));
    poll_n(n + 2);
}

/* More machines are known than linked: the one heard last is as reachable
   as the first, and a link given up serves another. */
static void t_known_peers(void)
{
    int i, ok = 1;
    fake_free_mem = 2500000L;
    start();
    hear_many(18);
    CHECK(PT_GetPeerCount(ctx) == 15, "fifteen are known");
    accept_one(MANY_IP(14));
    for (i = 13; i > 14 - PT_MAC_MAX_PEERS; i--) {
        ok = ok && PT_Connect(ctx, peer_at(MANY_IP(i))) == PT_OK;
    }
    CHECK(ok && g_conn == 1, "as many of them as there are links");
    CHECK(PT_Connect(ctx, peer_at(MANY_IP(0))) == PT_ERR_NO_ROOM,
          "and one more is told there is no room");
    CHECK(buffers_inside_the_block(), "the buffers moved stay in the block");
    PT_Disconnect(ctx, peer_at(MANY_IP(14)));
    CHECK(PT_Connect(ctx, peer_at(MANY_IP(0))) == PT_OK,
          "a link given up is had again");
    poll_n(5);
    CHECK(fake_dialed(MANY_IP(0)) >= 0, "and it dials");
}

/* Auto-mesh with more machines than links says nothing about the rest. */
static void t_mesh_full(void)
{
    fake_free_mem = 2500000L;
    start();
    PT_EnableAutoMesh(ctx, 1);
    hear_many(12);
    fake_ticks += 60UL * 6;
    poll_n(5);
    CHECK(g_errs == 0, "no error for those it cannot link");
}

/* A stranger that dials when every link is taken is not kept either. */
static void t_stranger_refused(void)
{
    int i;
    fake_free_mem = 2500000L;
    start();
    for (i = 0; i <= PT_MAC_MAX_PEERS; i++) accept_one(MANY_IP(i));
    CHECK(g_conn == PT_MAC_MAX_PEERS &&
          PT_GetPeerCount(ctx) == PT_MAC_MAX_PEERS, "all links, no record");
}

static void t_short_pool(void)
{
    char said[24];

    sprintf(said, "Only 2 of %d", PT_MAC_MAX_PEERS + 1);
    fake_fail_create = FIRST_POOL_CREATE + 2;
    keep_log();
    start();
    CHECK(log_lines_with(said) == 1, "a short pool is said");
    accept_one(PEER_IP);
    accept_one(PEER_IP + 10UL);
    accept_one(PEER_IP + 11UL);
    poll_n(3);
    CHECK(g_conn >= 1 && g_conn <= 2, "works with what it got");
    PT_Shutdown(ctx);
    CHECK(fake_allocated == 0 && fake_open_handles() == 0, "nothing left over");
}

/* A second call from a peer whose link is alive is turned away. */
static void t_second_call(void)
{
    start();
    accept_one(PEER_IP);
    accept_one(PEER_IP);
    CHECK(g_conn == 1 && g_disc == 0, "one link kept");
}

/* A call from a peer whose old link still holds a message and its end:
   both are read first, and the new link takes its place. */
static void t_call_behind_goodbye(void)
{
    unsigned char one[16];
    int c;
    start();
    c = accept_one(PEER_IP);
    fake_feed(c, one, frame(one, MSG_R, "bye", 3));
    fake_close(c, 1);
    fake_incoming(PEER_IP);
    poll_n(3);
    CHECK(g_msgs == 1 && g_disc == 1 && g_conn == 2, "in that order");
}

/* A dial answered and closed before the next poll: both are told. */
static void answered_and_closed(int orderly)
{
    int c;
    PT_Peer *p;
    start();
    g_conn = g_disc = g_errs = 0;
    disc_pkt(OTHER_IP);
    poll_n(2);
    p = PT_GetPeer(ctx, 0);
    CHECK(p && PT_Connect(ctx, p) == PT_OK, "dialling");
    c = fake_dialed(OTHER_IP);
    fake_dial_result(c, 1);
    fake_close(c, orderly);
    poll_n(4);
    CHECK(g_conn == g_disc && g_disc + g_errs == 1,
          orderly ? "the app is told it ended" : "or that it was reset");
    PT_Shutdown(ctx);
}

static void t_dial_answered_and_closed(void)
{
    answered_and_closed(1);
    answered_and_closed(0);
}

static unsigned rnd(unsigned long *r, unsigned below)
{
    *r = *r * 1103515245UL + 12345UL;
    return (unsigned)((*r >> 16) % below);
}

/* Messages of random length in data; the bytes used, how many in *count. */
static size_t random_frames(unsigned long *r, unsigned char *data,
                            size_t size, int *count)
{
    size_t at = 0;

    for (*count = 0; ; (*count)++) {
        size_t len = 1 + rnd(r, 1000);
        if (at + 4 + len > size) return at;
        frame(data + at, MSG_R, data + at + 4, len);
        at += 4 + len;
    }
}

/* Rule: however a stream is cut up, a read never writes past the receive
   buffer and every message arrives.  Fixed seed. */
static void t_read_into_part_full(void)
{
    static unsigned char data[12000];
    const PT_Peer_Internal *p;
    unsigned long r = 1;
    int c, round, bad = 0;

    start();
    c = accept_one(PEER_IP);
    p = (const PT_Peer_Internal *)g_peer;
    memset(data, 'x', sizeof(data));
    for (round = 0; round < 40 && !bad; round++) {
        size_t at, got, step;
        int want, before = g_msgs;

        at = random_frames(&r, data, sizeof(data), &want);
        fake_rcv_end = NULL;
        for (got = 0; got < at; got += step) {
            step = 1 + rnd(&r, 1500);
            if (step > at - got) step = at - got;
            fake_feed(c, data + got, step);
            if (!rnd(&r, 4)) poll_n(1);
        }
        poll_n(8);
        bad = fake_rcv_end > p->tcp_recv_buf + p->tcp_recv_size ||
              g_msgs - before != want;
        if (bad) printf("  seed 1, round %d: %d of %d messages\n", round,
                        g_msgs - before, want);
    }
    CHECK(!bad, "every message, and nothing written past the buffer");
    PT_Shutdown(ctx);
}

#ifdef PT_PLATFORM_OT
/* The broadcast address of our own subnet is no machine's.  The mask is the
   one of a /24 as it lies in memory, whichever way the host orders bytes. */
static void t_own_broadcast_is_nobody(void)
{
    const unsigned long one = 1;
    const int little = *(const unsigned char *)&one;
    unsigned long broadcast;

    fake_netmask = little ? 0x00FFFFFFUL : 0xFFFFFF00UL;
    broadcast = fake_local_ip | (~fake_netmask & 0xFFFFFFFFUL);
    start();
    disc_pkt(broadcast);
    poll_n(2);
    CHECK(PT_GetPeerCount(ctx) == 0, "not taken for a peer");
    disc_pkt(broadcast ^ (little ? 0x00010000UL : 0x00000100UL));
    poll_n(2);
    CHECK(PT_GetPeerCount(ctx) == 1, "the next subnet's .255 is one");
    fake_netmask = 0xFFFFFF00UL;
}

/* A sender address too short to hold an IP names nobody. */
static void t_short_sender(void)
{
    start();
    fake_udp_short_from = 1;
    disc_pkt(PEER_IP);
    poll_n(2);
    CHECK(PT_GetPeerCount(ctx) == 0, "not taken for a peer");
    fake_udp_short_from = 0;
    disc_pkt(PEER_IP);
    poll_n(2);
    CHECK(PT_GetPeerCount(ctx) == 1, "a whole one is");
}
#endif
#ifdef PT_PLATFORM_MACTCP
/* A UDPWrite that hangs is waited on for three seconds at quit. */
static void t_quit_waits_a_while(void)
{
    unsigned long before;
    start();
    fake_udp_stall(1);
    poll_n(1);
    before = fake_ticks;
    PT_Shutdown(ctx);
    CHECK(fake_ticks - before >= 180 && fake_ticks - before < 400,
          "three seconds, not for ever");
}

/* The goodbye datagram leaves before the links are reset, or the far end
   sees the reset first and calls it an error. */
static void t_quit_says_so_first(void)
{
    unsigned long before;
    start();
    accept_one(PEER_IP);
    fake_udp_stall_for(3);
    PT_Shutdown(ctx);
    CHECK(fake_releases_over_writes == 0, "the leave is out before the reset");

    start();
    accept_one(PEER_IP);
    fake_udp_stall(1);
    before = fake_ticks;
    PT_Shutdown(ctx);
    CHECK(fake_released_at - before >= 6 && fake_released_at - before <= 12,
          "a few ticks, and no more, on a driver that does not answer");
}

static void t_quit_waits_for_a_message(void)
{
    unsigned long before;
    start();
    accept_one(PEER_IP);
    PT_StopAnnouncing(ctx);
    poll_n(3);
    fake_udp_stall(1);
    TAKEN(PT_Send(ctx, g_peer, MSG_F, "x", 1));
    before = fake_ticks;
    PT_Shutdown(ctx);
    CHECK(fake_ticks - before >= 180, "waited");
}

/* The largest fast message is sent, and one the driver refuses is said. */
static void t_udp_send_limits(void)
{
    static unsigned char big[PT_MAX_FAST_SIZE];
    unsigned char out[1500];
    start();
    accept_one(PEER_IP);
    poll_n(2);
    CHECK(PT_Send(ctx, g_peer, MSG_F, big, sizeof(big)) == PT_OK &&
          fake_udp_last(out, sizeof(out)) == sizeof(big) + 3, "the largest");
    fake_fail_write();
    CHECK(PT_Send(ctx, g_peer, MSG_F, "x", 1) == PT_ERR_SEND_FAILED,
          "a refused write");
}

/* Both send blocks are used, half the buffer each, and freed ones are
   found again at the next send. */
static void t_two_sends(void)
{
    static unsigned char msg[4000], got[16384];
    const PT_Peer_Internal *p;
    size_t before;
    int c, frames;
    start();
    c = accept_one(PEER_IP);
    p = (const PT_Peer_Internal *)g_peer;
    fill(msg, sizeof(msg), 7);
    fake_set_window(c, 0);
    CHECK(PT_Send(ctx, g_peer, MSG_R, msg, sizeof(msg)) == PT_OK, "taken");
    CHECK(fake_sends_pending(c) == 2, "two under way");
    CHECK(fake_send_len(c) == p->tcp_send_size / 2, "half the buffer each");
    fake_set_window(c, -1);
    fake_advance();
    before = fake_sent(c, got, sizeof(got));
    TAKEN(PT_Send(ctx, g_peer, MSG_R, "x", 1));
    CHECK(fake_sent(c, got, sizeof(got)) > before, "goes out at once");
    poll_n(5);
    CHECK(wire_payload(c, got, &frames) == sizeof(msg) + 1 && g_disc == 0,
          "all of it");
}

static void t_send_fails_at_once(void)
{
    int c;
    start();
    c = accept_one(PEER_IP);
    fake_fail_send(c);
    CHECK(PT_Send(ctx, g_peer, MSG_R, "x", 1) != PT_OK, "said by that send");
}

/* Sends cut off by an abort do not fail the next user of the stream. */
static void t_stream_reused_clean(void)
{
    static unsigned char msg[4000];
    int c;
    fake_fail_create = FIRST_POOL_CREATE + 1;
    start();
    c = accept_one(PEER_IP);
    fake_set_peer_dead(c);
    TAKEN(PT_Send(ctx, g_peer, MSG_R, msg, sizeof(msg)));
    fake_close(c, 0);
    poll_n(2);
    accept_one(OTHER_IP);
    poll_n(3);
    CHECK(g_conn == 2 && g_disc == 1, "the next link stays");
}

/* A stream that has closed in order closes in order the next time too. */
static void t_stream_closes_twice(void)
{
    static unsigned char w[4096];
    int c, turn;
    size_t n;
    fake_fail_create = FIRST_POOL_CREATE + 2;   /* two: each serves twice */
    start();
    for (turn = 0; turn < 4; turn++) {
        c = accept_one(PEER_IP);
        PT_Disconnect(ctx, g_peer);
        poll_n(3);
        n = fake_sent(c, w, sizeof(w));
        CHECK(n >= 4 && w[n - 2] == 255, "the goodbye went");
        CHECK(fake_closed_orderly(c) && !fake_aborted(c), "closed in order");
        fake_close(c, 1);
        poll_n(3);
    }
}

/* Our FIN unanswered, the stream waits though the peer has closed. */
static void t_close_waits_for_ack(void)
{
    int c, aborts;
    start();
    c = accept_one(PEER_IP);
    fake_lose_fin(c);
    aborts = fake_tcp_aborts();
    PT_Disconnect(ctx, g_peer);
    fake_close(c, 1);
    poll_n(3);
    CHECK(fake_closed_orderly(c) && !fake_aborted(c), "not reset");
    CHECK(fake_tcp_aborts() == aborts, "nor before it is acknowledged");
}

#ifndef PT_PLATFORM_OT
/* An ASR that ran late, after its link was gone, leaves the next link on
   that stream alone. */
static void t_late_asr_before_dial(void)
{
    int c;
    start();
    disc_pkt(PEER_IP);
    poll_n(1);
    c = accept_one(PEER_IP);
    PT_Disconnect(ctx, g_peer);
    fake_close(c, 1);
    poll_n(5);
    fake_late_terminate(c);
    CHECK(PT_Connect(ctx, g_peer) == PT_OK && fake_dialed(PEER_IP) == c,
          "dialled on the same stream");
    fake_dial_result(c, 1);
    poll_n(3);
    CHECK(g_conn == 2 && g_disc == 1, "and the new link is up and stays");
}

/* Nothing more goes out on a UDP stream that waits to be released. */
static void t_udp_restart_no_write(void)
{
    int writes;
    start();
    accept_one(PEER_IP);
    poll_n(2);
    fake_udp_stall(1);
    TAKEN(PT_Send(ctx, g_peer, MSG_F, "x", 1));
    PT_Disconnect(ctx, g_peer);
    poll_n(3);
    PT_StopAnnouncing(ctx);
    writes = fake_udp_writes(1);
    TAKEN(PT_StartDiscovery(ctx));
    fake_ticks += 3 * 60;
    poll_n(2);
    fake_udp_stall(0);
    poll_n(3);
    CHECK(fake_udp_writes(1) == writes, "nothing went while it waited");
    fake_ticks += 3 * 60;
    poll_n(2);
    CHECK(fake_udp_writes(1) > writes, "then announced again");
}
#endif

/* A stream that a restart cannot reopen is tried again after a second. */
static void t_stream_heals(void)
{
    int open;
    keep_log();
    start();
    open = fake_open_handles();
    PT_StopAnnouncing(ctx);
    fake_fail_create = 1;
    TAKEN(PT_StartDiscovery(ctx));
    fake_fail_create = 1;
    poll_n(1);
    CHECK(fake_fail_create == 0 && log_lines_with("Cannot reopen") == 1,
          "tried, and said");
    fake_fail_create = 1;
    fake_ticks += 59;
    poll_n(1);
    CHECK(fake_fail_create == 1, "not again within a second");
    fake_ticks += 1;
    poll_n(1);
    CHECK(fake_fail_create == 0 && log_lines_with("Cannot reopen") == 1,
          "again, without a second line");
    fake_ticks += 60;
    poll_n(1);
    CHECK(fake_open_handles() == open, "had back");
    clog_shutdown();
}

/* Streams made anew listen again, as many as before. */
static void t_restart_listeners(void)
{
    start();
    PT_StopAnnouncing(ctx);
    TAKEN(PT_StartDiscovery(ctx));
    poll_n(3);
    CHECK(fake_listening() == 4, "four");
}

/* A UDP port that cannot be reopened is reported, and had later. */
static void t_udp_reopen(void)
{
    int open;
    start();
    open = fake_open_handles();
    PT_StopAnnouncing(ctx);
    fake_fail_udp = 1;
    CHECK(PT_StartDiscovery(ctx) == PT_ERR_INIT, "said at once");
    fake_ticks += 60;
    poll_n(2);
    CHECK(fake_open_handles() == open, "had back");
}

/* Rule: the copy for a datagram has every byte, ends even on both sides and
   writes nothing else, for any length and any start.  Fixed seed. */
static void t_copy_alike(void)
{
    static unsigned long src_words[70], dst_words[70];
    unsigned char *src = (unsigned char *)src_words;
    unsigned char *dst = (unsigned char *)dst_words;
    unsigned long r = 1;
    int i, bad = 0;
    for (i = 0; i < (int)sizeof(src_words); i++) src[i] = (unsigned char)i;
    for (i = 0; i < 2000 && !bad; i++) {
        size_t from, len, k;
        const unsigned char *got;
        r = r * 1103515245UL + 12345UL;
        from = (r >> 16) & 3;
        len = 1 + (size_t)((r >> 20) % 200);
        memset(dst, 0xEE, sizeof(dst_words));
        got = pt_copy_alike(dst, src + from, len);
        bad = got != dst + (from & 1) || memcmp(got, src + from, len) != 0;
        for (k = (from & 1) + len; k < sizeof(dst_words); k++) {
            bad |= dst[k] != 0xEE;
        }
        if (bad) printf("  seed 1, step %d: from %lu, %lu bytes\n", i,
                        (unsigned long)from, (unsigned long)len);
    }
    CHECK(!bad, "exact copies");
}

/* Rule: a port that is not had is asked for again once a second, no sooner,
   until it is had: either of the two ports (the nth UDPCreate), however
   often it is refused.  Fixed seed. */
static void t_udp_retry(void)
{
    unsigned long r = 1;
    int i, bad = 0;

    for (i = 0; i < 30 && !bad; i++) {
        int nth = 1 + (i & 1), refusals, open;

        start();
        fake_ticks += 100000;
        open = fake_open_handles();
        PT_StopAnnouncing(ctx);
        fake_fail_udp = nth;
        bad = PT_StartDiscovery(ctx) == PT_OK;
        for (refusals = (int)rnd(&r, 4); refusals >= 0 && !bad; refusals--) {
            unsigned early = rnd(&r, 60);

            fake_fail_udp = 1;
            fake_ticks += early;
            poll_n(3);
            bad = fake_fail_udp != 1;               /* asked too soon */
            if (!refusals) fake_fail_udp = 0;
            fake_ticks += 60 - early;
            poll_n(1);
            bad |= fake_fail_udp != 0;              /* not asked */
        }
        bad |= fake_open_handles() != open;
        if (bad) printf("  seed 1, step %d: port %d\n", i, nth);
        PT_Shutdown(ctx);
    }
    CHECK(!bad, "asked once a second until had");
}

/* A restart that waited on a write is finished by a later poll. */
static void t_udp_restart_waits(void)
{
    start();
    accept_one(PEER_IP);
    poll_n(2);
    fake_udp_stall(1);
    TAKEN(PT_Send(ctx, g_peer, MSG_F, "x", 1));
    PT_Disconnect(ctx, g_peer);
    poll_n(3);
    PT_StopAnnouncing(ctx);
    TAKEN(PT_StartDiscovery(ctx));
    fake_udp_stall(0);
    poll_n(3);
    accept_one(PEER_IP);
    {
        static const unsigned char f[] = {0, 1, MSG_F, 'y'};
        fake_udp(7355, f, sizeof(f), PEER_IP);
    }
    poll_n(3);
    CHECK(g_msgs == 1, "heard on the new stream");
}

/* A listen that fails frees its stream, and one other takes its place. */
static void t_listen_fails_once(void)
{
    start();
    fake_fail_listen();
    poll_n(10);
    CHECK(fake_listening() == 4, "four");
}

/* With a free stream the listener is left alone; with none it is taken. */
static void t_dial_and_listener(void)
{
    start();
    accept_one(PEER_IP);
    PT_Disconnect(ctx, g_peer);
    poll_n(1);
    fake_close(0, 1);
    poll_n(3);
    disc_pkt(OTHER_IP);
    poll_n(2);
    TAKEN(PT_Connect(ctx, PT_GetPeer(ctx, 1)));
    CHECK(fake_dialed(OTHER_IP) >= 0 && fake_listening() == 4, "still listens");
}

static void t_dial_takes_the_only(void)
{
    fake_fail_create = FIRST_POOL_CREATE + 1;
    start();
    disc_pkt(OTHER_IP);
    poll_n(2);
    CHECK(PT_Connect(ctx, PT_GetPeer(ctx, 0)) == PT_OK &&
          fake_dialed(OTHER_IP) >= 0, "the only stream");
}

/* UDPWrite to a host that does not answer ARP must not stall the loop. */
static void t_udp_never_blocks(void)
{
    int c, i, ok = 0, full = 0, bcast;
    char m[4];
    start();
    c = accept_one(PEER_IP);
    (void)c;
    poll_n(2);
    fake_udp_stall(1);
    for (i = 0; i < 8; i++) {
        sprintf(m, "%03d", i);
        PT_Status st = PT_Send(ctx, g_peer, MSG_F, m, 3);
        if (st == PT_OK) ok++;
        else if (st == PT_ERR_QUEUE_FULL) full++;
    }
    CHECK(fake_blocked == 0, "no synchronous wait");
    CHECK(ok >= 1 && ok < 8 && ok + full == 8,
          "a full set of blocks drops the message, and says try later");
    bcast = fake_udp_writes(1);
    fake_udp_stall(0);
    poll_n(2);
    CHECK(PT_Send(ctx, g_peer, MSG_F, "end", 3) == PT_OK, "blocks come back");
    fake_ticks += 3 * 60;
    poll_n(2);
    CHECK(fake_udp_writes(1) > bcast, "discovery still broadcasts");
    CHECK(fake_udp_misuse == 0, "blocks and buffers left alone");
}

/* Releasing a UDP stream waits for the writes on it. */
static void t_udp_release(void)
{
    start();
    accept_one(PEER_IP);
    TAKEN(PT_Send(ctx, g_peer, MSG_F, "x", 1));
    PT_Shutdown(ctx);
    CHECK(fake_udp_misuse == 0, "no write pending at UDPRelease");
    CHECK(fake_sys_allocated == 0 && fake_open_handles() == 0, "all released");
}

static void t_udp_restart(void)
{
    start();
    PT_StopAnnouncing(ctx);
    TAKEN(PT_StartDiscovery(ctx));
    CHECK(fake_udp_releases() == 2, "both sockets are reopened at once");
}

#define PT_DISC_PORT 7353

/* Quit while a write is stuck: it cannot be aborted and UDPRelease is not
   allowed, so the stream and its memory are left, in the system heap. */
static void t_udp_quit_stalled(void)
{
    unsigned long before;
    start();
    accept_one(PEER_IP);
    fake_udp_stall(1);
    TAKEN(PT_Send(ctx, g_peer, MSG_F, "x", 1));
    before = fake_ticks;
    PT_Shutdown(ctx);
    CHECK(fake_ticks - before <= 4 * 60, "quit is not held long");
    CHECK(fake_udp_misuse == 0, "no UDPRelease with a write pending");
    CHECK(fake_sys_allocated > 0 && fake_open_handles() >= 1,
          "the busy streams and their memory are left");
    CHECK(fake_udp_left_unsafe() == 0, "nothing the driver holds is ours");
    CHECK(fake_allocated == 0, "nothing left in our own heap");
}

/* Quit while the driver does not answer even a release: the same wait, and
   the streams and their memory are left. */
static void t_udp_quit_no_answer(void)
{
    unsigned long before;
    start();
    fake_udp_hang_release();
    before = fake_ticks;
    PT_Shutdown(ctx);
    CHECK(fake_ticks - before >= 2 * 180 && fake_ticks - before <= 7 * 60,
          "each of the two releases is waited for, and no longer");
    CHECK(fake_udp_misuse == 0, "no UDPRelease with a write pending");
    CHECK(fake_sys_allocated > 0, "their memory is left");
    CHECK(fake_udp_left_unsafe() == 0, "nothing the driver holds is ours");
    CHECK(fake_allocated == 0, "nothing left in our own heap");
}

/* A restart with a write stuck is finished by later polls, never by
   waiting. */
static void t_udp_restart_stalled(void)
{
    unsigned long before;
    start();
    fake_udp_stall(1);
    fake_ticks += 3 * 60;
    poll_n(1);
    PT_StopAnnouncing(ctx);
    before = fake_ticks;
    CHECK(PT_StartDiscovery(ctx) == PT_OK, "restart accepted");
    CHECK(fake_ticks - before < 10, "no spinning");
    CHECK(fake_udp_misuse == 0, "stream not released yet");
    fake_udp_stall(0);
    poll_n(3);
    CHECK(fake_udp_misuse == 0 && fake_open_handles() >= 3, "reopened");
    disc_pkt(OTHER_IP);
    poll_n(2);
    CHECK(fake_udp_pending(PT_DISC_PORT) == 0, "and reading again");
}

/* Retrying a UDP port adds nothing to the log each second, at any level a
   game would run at: the once-a-minute line says it, with the error. */
static void t_udp_retry_quiet(void)
{
    int i;
    start();
    PT_StopAnnouncing(ctx);
    fake_fail_udp = 1;
    keep_log_at(CLOG_LVL_INFO);
    CHECK(PT_StartDiscovery(ctx) == PT_ERR_INIT, "told so");
    CHECK(log_lines_with("; will retry") == 1, "said");
    CHECK(log_lines_with("error -1;") == 1, "with the error");
    keep_log_at(CLOG_LVL_INFO);
    for (i = 0; i < 10; i++) {
        fake_fail_udp = 1;
        fake_ticks += 2 * 60;
        poll_n(1);
    }
    CHECK(log_lines_with("\n") == 0, "no line more within the minute");
}

/* A stream that cannot be recreated is reported and tried again. */
static void t_recreate_fails(void)
{
    int handles, i;
    start();
    handles = fake_open_handles();
    PT_StopAnnouncing(ctx);
    fake_fail_udp = 1;
    fake_fail_create = 1;       /* and the first TCPCreate */
    keep_log();
    CHECK(PT_StartDiscovery(ctx) != PT_OK, "failure is reported");
    for (i = 0; i < 5; i++) {       /* it goes on failing */
        fake_fail_create = 1;
        fake_ticks += 2 * 60;
        poll_n(1);
    }
    CHECK(log_lines_with("; will retry") == 1, "and said once a minute");
    fake_fail_create = 0;
    fake_ticks += 3 * 60;
    poll_n(3);
    CHECK(fake_open_handles() == handles, "every stream is back");
    disc_pkt(OTHER_IP);
    poll_n(2);
    CHECK(fake_udp_pending(PT_DISC_PORT) == 0, "discovery reads again");
    accept_one(PEER_IP);
    CHECK(g_conn == 1, "and incoming calls are taken");
}

/* What an emulated SE with System 6 has free in its system heap: the writes'
   memory fits, the receive buffer for messages stays with us, and a write
   that never ends does not hold the quit. */
static void t_udp_tight_sys_heap(void)
{
    unsigned long before;
    fake_sys_free = 20310;
    start();
    accept_one(PEER_IP);
    /* the host's blocks, with 8-byte pointers, are larger than a Mac's */
    CHECK(fake_sys_allocated > 0 && fake_sys_allocated < 13 * 1024,
          "about 10 KB of the system heap");
    CHECK(g_errs == 0, "nothing to warn of");
    fake_udp_stall(1);
    TAKEN(PT_Send(ctx, g_peer, MSG_F, "x", 1));
    before = fake_ticks;
    PT_Shutdown(ctx);
    CHECK(fake_ticks - before <= 4 * 60, "quit is not held long");
    CHECK(fake_udp_misuse == 0 && fake_udp_left_unsafe() == 0,
          "nothing the driver holds is ours");
    CHECK(fake_open_handles() == 1 && fake_allocated == 0,
          "only the writing stream is left");
    CHECK(fake_notices == 0, "no notice");
}

/* The same heap, and a release of the message stream not answered: its
   buffer is ours, so this one is waited for, and the user told. */
static void t_udp_release_ours_waits(void)
{
    unsigned long before;
    fake_sys_free = 20310;
    start();
    fake_udp_hang_release_for(60 * 60);
    before = fake_ticks;
    PT_Shutdown(ctx);
    CHECK(fake_ticks - before >= 60 * 60, "waited until it was answered");
    CHECK(fake_notices == 1 && !fake_notice_up, "told once, and taken back");
    CHECK(fake_udp_left_unsafe() == 0 && fake_allocated == 0,
          "nothing the driver holds is ours");
}

/* A roomy system heap takes the receive buffer too, and keeps a spare. */
static void t_udp_sys_heap_spare(void)
{
    fake_sys_free = 26 * 1024;
    start();
    CHECK(fake_sys_allocated < 13 * 1024, "8 KB are left to others");
    PT_Shutdown(ctx);
    fake_sys_free = 64 * 1024;
    start();
    CHECK(fake_sys_allocated > 18 * 1024, "and with room, all of it");
    PT_Shutdown(ctx);
    CHECK(fake_sys_allocated == 0, "given back");
}

/* Without a system heap block the quit waits for the write instead, for as
   long as that is, having told the program at the start and the user after
   ten seconds. */
static void t_udp_no_sys_heap(void)
{
    unsigned long before;
    fake_no_sys_heap = 1;
    start();
    CHECK(g_errs == 1 && strstr(g_err_text, "quitting may wait"),
          "the program is told");
    CHECK(g_err_code == PT_ERR_SLOW_QUIT, "by a name of its own");
    accept_one(PEER_IP);
    CHECK(g_errs == 1, "once");
    fake_udp_stall_for(60 * 60);
    TAKEN(PT_Send(ctx, g_peer, MSG_F, "x", 1));
    before = fake_ticks;
    PT_Shutdown(ctx);
    CHECK(fake_ticks - before >= 60 * 60, "waited until the write ended");
    CHECK(fake_notices == 1 && !fake_notice_up, "told once, and taken back");
    CHECK(fake_flushed == 6, "every volume is on disk by then");
    CHECK(fake_udp_misuse == 0, "no write pending at UDPRelease");
    CHECK(fake_allocated == 0 && fake_open_handles() == 0, "nothing left over");
}

/* A wait under ten seconds passes without a word. */
static void t_udp_short_wait(void)
{
    fake_no_sys_heap = 1;
    start();
    fake_udp_stall_for(9 * 60);
    PT_Shutdown(ctx);
    CHECK(fake_notices == 0 && fake_flushed == 0, "no notice");
    CHECK(fake_open_handles() == 0 && fake_allocated == 0, "nothing left over");
}
#endif

/* A peer that said it was leaving is reported as quitting however its link
   then ends, and the next connection starts clean. */
static void t_leave_then_end(void)
{
    static const unsigned char leave[] = {'P','T','L','K',3,1,1,'h','i',0};
    int c, orderly;

    start();
    for (orderly = 0; orderly < 2; orderly++) {
        disc_pkt(PEER_IP);
        poll_n(1);
        c = accept_one(PEER_IP);
        g_disc = 0;
        fake_udp(7353, leave, sizeof(leave), PEER_IP);
        fake_close(c, orderly);
        poll_n(3);
        CHECK(g_disc == 1 && g_reason == PT_QUIT, "reported as quit");
    }
    c = accept_one(PEER_IP);
    g_disc = 0;
    fake_close(c, 0);
    poll_n(3);
    CHECK(g_disc == 1 && g_reason == PT_DISCONNECT_ERROR, "no leave, error");
    PT_Shutdown(ctx);
}

/* The leave and the reset both land after this poll has read UDP. */
static int g_mid, g_mid_orderly;

static void leave_and_close(void)
{
    static const unsigned char leave[] = {'P','T','L','K',3,1,1,'h','i',0};
    fake_udp(7353, leave, sizeof(leave), PEER_IP);
    fake_close(g_mid, g_mid_orderly);
}

static void t_leave_mid_round(void)
{
    static unsigned char msg[3000];

    start();
    for (g_mid_orderly = 0; g_mid_orderly < 2; g_mid_orderly++) {
        disc_pkt(PEER_IP);
        poll_n(1);
        g_mid = accept_one(PEER_IP);
        g_disc = 0;
        fake_at_round_window(leave_and_close);
        poll_n(4);
        CHECK(g_disc == 1 && g_reason == PT_QUIT, "reported as quit");
    }
    /* the same with bytes still queued, so a send fails in that poll */
    disc_pkt(PEER_IP);
    poll_n(1);
    g_mid = accept_one(PEER_IP);
    g_disc = 0;
    g_mid_orderly = 0;
    fake_set_window(g_mid, 0);
    fill(msg, sizeof(msg), 3);
    TAKEN(PT_Send(ctx, g_peer, MSG_R, msg, sizeof(msg)));
    fake_at_round_window(leave_and_close);
    poll_n(4);
    CHECK(g_disc == 1 && g_reason == PT_QUIT, "quit with a send pending");
    PT_Shutdown(ctx);
}


#ifdef PT_PLATFORM_OT
/* A datagram Open Transport has no room for is no broken link. */
static void t_udp_flow(void)
{
    start();
    accept_one(PEER_IP);
    poll_n(2);
    fake_udp_flow();
    CHECK(PT_Send(ctx, g_peer, MSG_F, "x", 1) == PT_ERR_QUEUE_FULL,
          "flow control: try later");
    CHECK(PT_Send(ctx, g_peer, MSG_F, "x", 1) == PT_OK, "and it goes");
    PT_Shutdown(ctx);
}

/* A datagram and a call that are waiting the moment a port is bound. */
static void t_events_at_bind(void)
{
    static const unsigned char d[] = {'P','T','L','K',3,0,1,'h','i',0};
    int c;

    fake_udp(7353, d, sizeof(d), OTHER_IP);
    c = fake_incoming_at_bind(PEER_IP);
    start();
    disc_pkt(OTHER_IP);
    poll_n(3);
    CHECK(c >= 0 && g_conn == 1, "the call is answered");
    CHECK(PT_GetPeerCount(ctx) == 2, "discovery is heard");
    PT_Shutdown(ctx);
}
#endif

/* ---- what a callback may do ------------------------------------ */

enum { IN_DISCOVERED, IN_CONNECTED, IN_DISCONNECTED, IN_MESSAGE, IN_ERROR,
       IN_LOST, IN_COUNT };
enum { DO_RESTART, DO_START, DO_STOP, DO_DISCONNECT, DO_CONNECT, DO_SHUTDOWN,
       DO_COUNT };

static int g_where, g_what, g_fired, g_gone;
static PT_Peer *g_a, *g_b;

static void act(int where, PT_Peer *p)
{
    if (where != g_where || g_fired) return;
    g_fired = 1;
    if (g_what == DO_RESTART) PT_StopAnnouncing(ctx);
    if (g_what == DO_RESTART || g_what == DO_START) TAKEN(PT_StartDiscovery(ctx));
    if (g_what == DO_STOP) PT_StopAnnouncing(ctx);
    if (g_what == DO_DISCONNECT) {
        if (p) PT_Disconnect(ctx, p);
        else PT_DisconnectAll(ctx);
    }
    if (g_what == DO_CONNECT && p) TAKEN(PT_Connect(ctx, p));
    if (g_what == DO_SHUTDOWN) {
        g_gone = 1;
        PT_Shutdown(ctx);
    }
}

static void m_found(PT_Peer *p, void *u) { (void)u; act(IN_DISCOVERED, p); }
static void m_lost(PT_Peer *p, void *u) { (void)u; act(IN_LOST, p); }
static void m_conn(PT_Peer *p, void *u)
{
    char first[16];
    (void)u;
    pt_format_ip(PEER_IP, first);
    if (!strcmp(PT_GetPeerAddress(p), first)) g_a = p;
    else g_b = p;
    act(IN_CONNECTED, p);
}
static void m_disc(PT_Peer *p, PT_DisconnectReason r, void *u)
{ (void)r; (void)u; act(IN_DISCONNECTED, p); }
static void m_msg(PT_Peer *p, unsigned char type,
                  const void *d, size_t n, void *u)
{ (void)type; (void)d; (void)n; (void)u; act(IN_MESSAGE, p); }
static void m_err(PT_Peer *p, PT_Status e, const char *d, void *u)
{ (void)e; (void)d; (void)u; act(IN_ERROR, p); }

static void quiet_poll(int n)
{
    while (n-- > 0 && !g_gone) poll_n(1);
}

static int caller(unsigned long ip)
{
    int c = g_gone ? -1 : fake_incoming(ip);
    quiet_poll(3);
    return c;
}

/* 1 if a message to p goes out on connection c and not on other. */
static int goes_to(PT_Peer *p, int c, int other, const char *word)
{
    static unsigned char got[4096];
    size_t n;
    if (PT_Send(ctx, p, MSG_R, word, strlen(word)) != PT_OK) return 0;
    quiet_poll(3);
    n = fake_sent(c, got, sizeof(got));
    if (n < strlen(word) ||
        memcmp(got + n - strlen(word), word, strlen(word))) return 0;
    n = fake_sent(other, got, sizeof(got));
    return n < strlen(word) ||
           memcmp(got + n - strlen(word), word, strlen(word));
}

/* A found peer connects, talks, is replaced by a new link from the same
   address, a second peer joins, sends garbage, and the first leaves.  One
   callback along the way does one thing. */
static void story_opens(void)
{
    unsigned char one[16];
    int c1;

    start();
    PT_OnPeerDiscovered(ctx, m_found, NULL);
    PT_OnPeerLost(ctx, m_lost, NULL);
    PT_OnConnected(ctx, m_conn, NULL);
    PT_OnDisconnected(ctx, m_disc, NULL);
    PT_OnMessage(ctx, MSG_R, m_msg, NULL);
    PT_OnError(ctx, m_err, NULL);
    disc_pkt(PEER_IP);
    quiet_poll(2);
    c1 = caller(PEER_IP);
    if (c1 >= 0 && !g_gone) fake_feed(c1, one, frame(one, MSG_R, "m", 1));
    quiet_poll(3);
}

static void story_ends(int c3)
{
    static const unsigned char leave[] = {'P','T','L','K',3,1,1,'h','i',0};
    static const unsigned char bad[] = {0xFF, 0xF0, MSG_R, 0, 1, 2};

    if (c3 >= 0 && !g_gone) fake_feed(c3, bad, sizeof(bad));
    quiet_poll(3);
    if (!g_gone) fake_udp(7353, leave, sizeof(leave), PEER_IP);
    quiet_poll(3);
}

static void callback_story(void)
{
    int c2, c3;

    story_opens();
    fake_ticks += 4 * 60;       /* silent long enough to be a dead link */
    quiet_poll(1);
    c2 = caller(PEER_IP);
    c3 = caller(OTHER_IP);
    CHECK(g_gone || fake_dialed(PEER_IP) < 0, "no dial left behind");
    if (!g_gone && g_a && g_b &&
        PT_GetPeerState(g_a) == PT_PEER_CONNECTED &&
        PT_GetPeerState(g_b) == PT_PEER_CONNECTED && c2 >= 0 && c3 >= 0) {
        CHECK(goes_to(g_a, c2, c3, "to-the-first"), "first peer's link");
        CHECK(goes_to(g_b, c3, c2, "to-the-second"), "second peer's link");
    } else if (g_what <= DO_STOP && g_where != IN_ERROR &&
               g_where != IN_LOST) {
        CHECK(0, "both peers end up connected");
    }
    story_ends(c3);
    CHECK(g_fired || g_what == DO_CONNECT, "the callback ran");
    CHECK(fake_blocked == 0, "nothing blocked");
    if (!g_gone) PT_Shutdown(ctx);
    CHECK(fake_allocated == 0 && fake_open_handles() == 0, "nothing left over");
}

/* Each in a process of its own: the backends keep static state. */
static void t_callbacks(void)
{
    int bad = 0;
    for (g_where = 0; g_where < IN_COUNT; g_where++) {
        for (g_what = 0; g_what < DO_COUNT; g_what++) {
            int status = 0;
            pid_t pid = fork();
            if (pid == 0) {
                if (!freopen("/dev/null", "w", stdout)) _exit(2);
                callback_story();
                _exit(g_fail ? 1 : 0);
            }
            if (pid < 0 || waitpid(pid, &status, 0) != pid || status != 0) {
                printf("  callback %d, action %d: status %d\n",
                       g_where, g_what, status);
                bad++;
            }
        }
    }
    CHECK(bad == 0, "every action in every callback");
}

typedef struct { const char *name; void (*fn)(void); } Test;

static const Test tests[] = {
    {"send_buffer", t_send_buffer},
    {"before_start", t_before_start},
    {"many_closes", t_many_closes},
    {"backlog", t_backlog},
    {"backlog_then_close", t_backlog_then_close},
#ifdef PT_PLATFORM_OT
    {"oversize_datagram", t_oversize_datagram},
    {"one_byte_too_long", t_one_byte_too_long},
    {"freed_at_once", t_freed_at_once},
    {"taken_with_events", t_taken_with_events},
    {"caller_gave_up", t_caller_gave_up},
    {"named_failure_beside_hung", t_named_failure_beside_hung},
    {"timeout_takes_the_blame", t_timeout_takes_the_blame},
    {"blame_used_once", t_blame_used_once},
    {"accepts_keep_failing", t_accepts_keep_failing},
    {"refusal_meets_abort", t_refusal_meets_abort},
    {"restart_clears_listener", t_restart_clears_listener},
    {"udp_error_consumed", t_udp_error_consumed},
    {"bad_confirm", t_bad_confirm},
    {"send_in_pieces", t_send_in_pieces},
    {"listen_abort", t_listen_abort},
    {"listen_abort_alone", t_listen_abort_alone},
    {"no_endpoint", t_no_endpoint},
    {"no_endpoint_abort", t_no_endpoint_abort},
#else
    {"dial_takes_the_only", t_dial_takes_the_only},
#endif
    {"partial_send", t_partial_send},
    {"overflow", t_overflow},
    {"second_call", t_second_call},
    {"call_behind_goodbye", t_call_behind_goodbye},
    {"dial_answered_and_closed", t_dial_answered_and_closed},
    {"read_into_part_full", t_read_into_part_full},
#ifdef PT_PLATFORM_MACTCP
    {"quit_waits_a_while", t_quit_waits_a_while},
    {"quit_says_so_first", t_quit_says_so_first},
    {"quit_waits_for_a_message", t_quit_waits_for_a_message},
    {"udp_send_limits", t_udp_send_limits},
    {"two_sends", t_two_sends},
    {"send_fails_at_once", t_send_fails_at_once},
    {"stream_reused_clean", t_stream_reused_clean},
    {"stream_closes_twice", t_stream_closes_twice},
    {"close_waits_for_ack", t_close_waits_for_ack},
    {"stream_heals", t_stream_heals},
    {"restart_listeners", t_restart_listeners},
    {"udp_reopen", t_udp_reopen},
#ifndef PT_PLATFORM_OT
    {"udp_retry", t_udp_retry},
    {"copy_alike", t_copy_alike},
#endif
    {"udp_restart_waits", t_udp_restart_waits},
    {"listen_fails_once", t_listen_fails_once},
    {"dial_and_listener", t_dial_and_listener},
    {"callers_at_once", t_callers_at_once},
    {"dials_take_listeners", t_dials_take_listeners},
    {"dial_spares_a_close", t_dial_spares_a_close},
    {"shutdown_ends_listeners", t_shutdown_ends_listeners},
    {"dial_takes_listener", t_dial_takes_listener},
#ifndef PT_PLATFORM_OT
    {"slow_abort", t_slow_abort},
#endif
#endif
    {"is_closing", t_is_closing},
    {"wakes_the_program", t_wakes_the_program},
    {"read_all", t_read_all},
    {"read_bounded", t_read_bounded},
    {"closing_drains_bounded", t_closing_drains_bounded},
    {"one_round", t_one_round},
#ifdef PT_PLATFORM_OT
    {"noisy_listener", t_noisy_listener},
#else
    {"dial_in_one_round", t_dial_in_one_round},
#endif
    {"data_outlives_their_close", t_data_outlives_their_close},
    {"data_with_connect", t_data_with_connect},
    {"udp_burst", t_udp_burst},
#ifndef PT_PLATFORM_OT
    {"udp_burst_late", t_udp_burst_late},
#endif
    {"leave_then_end", t_leave_then_end},
    {"leave_mid_round", t_leave_mid_round},
    {"cancel_redial", t_cancel_redial},
    {"leave_frees_slot", t_leave_frees_slot},
    {"held_dial_incoming", t_held_dial_incoming},
    {"held_dial_no_drain", t_held_dial_no_drain},
    {"held_dial_disconnect", t_held_dial_disconnect},
    {"held_dial_fails", t_held_dial_fails},
#ifdef PT_PLATFORM_OT
    {"udp_error", t_udp_error},
    {"udp_flow", t_udp_flow},
    {"godata_race", t_godata_race},
    {"late_address", t_late_address},
    {"listen_across_restart", t_listen_across_restart},
#else
    {"stale_flag", t_stale_flag},
    {"dead_send", t_dead_send},
    {"asr_race", t_asr_race},
    {"stale_terminate", t_stale_terminate},
    {"restart_in_datagram", t_restart_in_datagram},
#endif
    {"second_init", t_second_init},
    {"send_then_disconnect", t_send_then_disconnect},
    {"disconnect_backlog", t_disconnect_backlog},
    {"disconnect_silent", t_disconnect_silent},
    {"redial_while_closing", t_redial_while_closing},
    {"connect_while_closing", t_connect_while_closing},
    {"disconnect_then_rediscover", t_disconnect_then_rediscover},
    {"no_orderly_release", t_no_orderly_release},
    {"refused_dial", t_refused_dial},
    {"full_then_reset", t_full_then_reset},
    {"discovery_restart", t_discovery_restart},
    {"double_connect", t_double_connect},
    {"timeout", t_timeout},
    {"oversize", t_oversize},
    {"remote_close", t_remote_close},
    {"shutdown", t_shutdown},
    {"forced_quit", t_forced_quit},
    {"quit_unwatches", t_quit_unwatches},
    {"quit_under_another_patch", t_quit_under_another_patch},
    {"after_a_gap", t_after_a_gap},
    {"dial_after_slow_callback", t_dial_after_slow_callback},
    {"gone_and_back_they_dialled", t_gone_and_back_they_dialled},
    {"gone_and_back_we_dialled", t_gone_and_back_we_dialled},
    {"gone_and_back_low", t_gone_and_back_low},
    {"gone_and_back_no_fin", t_gone_and_back_no_fin},
    {"no_stream_to_dial", t_no_stream_to_dial},
    {"send_fails", t_send_fails},
    {"send_fails_later", t_send_fails_later},
    {"udp_payload", t_udp_payload},
    {"udp_lengths", t_udp_lengths},
#ifndef PT_PLATFORM_OT
    {"late_asr_before_dial", t_late_asr_before_dial},
    {"udp_restart_no_write", t_udp_restart_no_write},
#else
    {"own_broadcast_is_nobody", t_own_broadcast_is_nobody},
    {"short_sender", t_short_sender},
#endif
    {"restart_announces", t_restart_announces},
    {"send_after_their_close", t_send_after_their_close},
#ifdef PT_PLATFORM_OT
    {"close_is_answered", t_close_is_answered},
    {"close_given_up", t_close_given_up},
    {"peer_closed_first", t_peer_closed_first},
    {"data_before_confirm", t_data_before_confirm},
    {"connect_call_fails", t_connect_call_fails},
    {"left_during_accept", t_left_during_accept},
    {"shutdown_resets", t_shutdown_resets},
    {"refusal_after_abort", t_refusal_after_abort},
    {"accept_refused_frees", t_accept_refused_frees},
    {"failure_settled_once", t_failure_settled_once},
#endif
    {"failed_init", t_failed_init},
    {"init_status", t_init_status},
    {"shutdown_in_poll", t_shutdown_in_poll},
    {"shutdown_begins_no_close", t_shutdown_begins_no_close},
    {"memory", t_memory},
    {"memory_huge", t_memory_huge},
    {"memory_floor", t_memory_floor},
    {"send_on_accept", t_send_on_accept},
    {"send_on_redial", t_send_on_redial},
#ifndef PT_PLATFORM_OT
    {"lent_while_sending", t_lent_while_sending},
    {"lent_after_sending", t_lent_after_sending},
    {"send_block_reused", t_send_block_reused},
    {"stream_buffer", t_stream_buffer},
#endif
    {"closed_twice", t_closed_twice},
    {"disconnect_on_accept", t_disconnect_on_accept},
    {"no_streams", t_no_streams},
    {"short_pool", t_short_pool},
    {"known_peers", t_known_peers},
    {"mesh_full", t_mesh_full},
    {"stranger_refused", t_stranger_refused},
    {"udp_backlog", t_udp_backlog},
    {"close_with_confirm", t_close_with_confirm},
    {"abort_with_confirm", t_abort_with_confirm},
    {"init_says_why", t_init_says_why},
    {"dial_reason", t_dial_reason},
    {"state_after_link", t_state_after_link},
    {"callbacks", t_callbacks},
#ifdef PT_PLATFORM_OT
    {"debug_line_past_udp_error", t_debug_line_past_udp_error},
    {"one_accept_of_two_fails", t_one_accept_of_two_fails},
    {"accept_fails", t_accept_fails},
    {"accept_fails_listener", t_accept_fails_listener},
    {"accept_fails_opaque", t_accept_fails_opaque},
    {"two_accepts", t_two_accepts},
    {"two_accepts_listener", t_two_accepts_listener},
    {"two_accepts_opaque", t_two_accepts_opaque},
    {"accept_fails_late", t_accept_fails_late},
    {"accept_fails_late_listener", t_accept_fails_late_listener},
    {"accept_fails_late_opaque", t_accept_fails_late_opaque},
    {"accept_across_wrap", t_accept_across_wrap},
    {"accept_never_fails", t_accept_never_fails},
    {"accept_never_fails_listener", t_accept_never_fails_listener},
    {"accept_never_fails_opaque", t_accept_never_fails_opaque},
    {"accept_refused_sync", t_accept_refused_sync},
    {"accept_bounded", t_accept_bounded},
    {"events_at_bind", t_events_at_bind},
    {"rebind_fails", t_rebind_fails},
    {"abort_keeps_pool", t_abort_keeps_pool},
#ifdef PT_PLATFORM_OT
    {"shutdown_resets_unread", t_shutdown_resets_unread},
#endif
#else
    {"close_unread_data", t_close_unread_data},
    {"peer_closed_first", t_peer_closed_first},
    {"udp_never_blocks", t_udp_never_blocks},
    {"udp_release", t_udp_release},
    {"udp_restart", t_udp_restart},
    {"listeners", t_listeners},
    {"streams_start_clean", t_streams_start_clean},
    {"udp_quit_stalled", t_udp_quit_stalled},
    {"udp_quit_no_answer", t_udp_quit_no_answer},
    {"udp_restart_stalled", t_udp_restart_stalled},
    {"recreate_fails", t_recreate_fails},
    {"udp_retry_quiet", t_udp_retry_quiet},
    {"udp_no_sys_heap", t_udp_no_sys_heap},
    {"udp_short_wait", t_udp_short_wait},
    {"udp_tight_sys_heap", t_udp_tight_sys_heap},
    {"udp_release_ours_waits", t_udp_release_ours_waits},
    {"udp_sys_heap_spare", t_udp_sys_heap_spare},
#endif

};

static int run_test(size_t i)
{
    printf("[%s]\n", tests[i].name);
    keep_log();
    tests[i].fn();
    CHECK(fake_bad_request == 0, "every request well formed");
    CHECK(g_bad_moves == 0, "every link moved as core allows");
    CHECK(fake_interrupt_calls == 0, "nothing forbidden at interrupt time");
    return g_fail ? 1 : 0;
}

/* Every test, each in its own process and stopping at the first that fails:
   one run of the program that says whether the backend passes, which is
   what mutation testing needs. */
static int run_all(void)
{
    size_t i;

    for (i = 0; i < sizeof(tests) / sizeof(tests[0]); i++) {
        int status = 0;
        pid_t child = fork();

        if (child == 0) {
            alarm(20);
            _exit(run_test(i));
        }
        if (child < 0 || waitpid(child, &status, 0) != child || status != 0)
            return 1;
    }
    return 0;
}

int main(int argc, char **argv)
{
    size_t i;

    setvbuf(stdout, NULL, _IONBF, 0);
    fake_callers_speak = 1;
    if (argc < 2) {
        for (i = 0; i < sizeof(tests) / sizeof(tests[0]); i++)
            printf("%s\n", tests[i].name);
        return 0;
    }
    if (strcmp(argv[1], "all") == 0) return run_all();
    for (i = 0; i < sizeof(tests) / sizeof(tests[0]); i++) {
        if (strcmp(argv[1], tests[i].name) == 0) return run_test(i);
    }
    return 2;
}
