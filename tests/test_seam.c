/*
 * test_seam.c -- White-box unit tests for the event-driven platform seam.
 *
 * The platform backends (POSIX / MacTCP / OT) no longer own connection
 * state: they emit PT_Events and core applies every transition in one
 * place -- pt_complete_connect(), pt_drain_disconnect(), and the PT_Poll
 * drain loop.  These tests drive that core logic directly with synthetic
 * events and a mock backend.  No sockets, no discovery, no real hardware.
 *
 * They cash in the testability the seam was built for, and lock down the
 * "goodbye is never dropped on close" behaviour that otherwise can only be
 * verified by running on a real Mac.  Because the transitions under test
 * are platform-independent, a PASS here covers all three backends.
 *
 * POSIX-only (C11), white-box: includes the internal header to reach the
 * core entry points and the context/peer structs.
 */

#define _DEFAULT_SOURCE 1
#define _GNU_SOURCE 1           /* RTLD_NEXT */

#include "peertalk.h"
#include "clog.h"
#include "../src/core/pt_internal.h"
#include "peertalk_server.h"

#include <stdio.h>
#include <stdlib.h>   /* malloc, free */
#include <string.h>
#include <unistd.h>   /* dup, close -- real fd for the no-room test */
#include <poll.h>
#include <stddef.h>   /* offsetof */
#include <dlfcn.h>
#include <ifaddrs.h>
#include <sys/types.h>
#include <sys/socket.h>   /* socketpair; before net/if.h on old Mac OS X */
#include <net/if.h>
#include <arpa/inet.h>   /* htonl */
#include <errno.h>
#include <sys/select.h>  /* FD_SETSIZE */
#include <sys/time.h>  /* gettimeofday */
#include <time.h>
#include <sys/resource.h> /* setrlimit -- allow fds beyond FD_SETSIZE */
#include <fcntl.h>    /* fcntl(F_GETFD) -- probe whether an fd is still open */

/* ------------------------------------------------------------------ */
/* Tiny assertion harness                                              */
/* ------------------------------------------------------------------ */

static int g_checks = 0;
static int g_failures = 0;

#define CHECK(cond, msg) do {                                       \
        g_checks++;                                                 \
        if (!(cond)) {                                              \
            g_failures++;                                           \
            printf("  FAIL: %s  (%s:%d)\n", (msg), __FILE__, __LINE__); \
        } else {                                                    \
            printf("  ok:   %s\n", (msg));                          \
        }                                                           \
    } while (0)

/* a call that must succeed; not one of the counted checks */
#define TAKEN(call) do {                                            \
        PT_Status taken_ = (call);                                  \
        if (taken_ != PT_OK) {                                      \
            g_failures++;                                           \
            printf("  FAIL: %s answered %d  (%s:%d)\n", #call,      \
                   (int)taken_, __FILE__, __LINE__);                \
        }                                                           \
    } while (0)

/* ------------------------------------------------------------------ */
/* Callback recorders                                                  */
/* ------------------------------------------------------------------ */

#define MSG_TYPE 10

static int                 g_connected;
static int                 g_disconnected;
static int                 g_messages;
static int                 g_disconnect_calls;   /* backend tcp_disconnect */
static int                 g_connect_calls;       /* backend tcp_connect */
static int                 g_errors;              /* on_error fired count */
static char                g_last_desc[64];
static int                 g_tcp_sends;           /* mock tcp_send call count */
static int                 g_tcp_send_fail;       /* mock link is broken */
static long                g_tcp_window = -1;     /* bytes it still takes */
static size_t              g_tcp_last_frame_len;  /* len passed to last tcp_send */
static unsigned char       g_tcp_last_frame[128];   /* first bytes (header) of it */
/* everything sent, while g_wire_on: room for a message and its headers */
static unsigned char       g_wire[PT_MAX_MESSAGE_SIZE + 256];
static size_t              g_wire_len;
static int                 g_wire_on;
static int                 g_discovered;          /* on_peer_discovered count */
static int                 g_lost;                /* on_peer_lost count */
static int                 g_udp_broadcasts;      /* mock udp_broadcast calls */
static size_t              g_udp_last_len;        /* len of the last one */
static char                g_udp_last[256];       /* and its first bytes */
static unsigned short      g_udp_last_port;
static PT_Status           g_last_error;
static PT_DisconnectReason g_last_reason;
static unsigned char       g_last_msg[PT_MAX_MESSAGE_SIZE];
static size_t              g_last_msg_len;
static unsigned char g_last_type;
static char                g_order[64];

static void rec_order(char c)
{
    size_t n = strlen(g_order);
    if (n + 1 < sizeof(g_order)) {
        g_order[n] = c;
        g_order[n + 1] = '\0';
    }
}

static void on_conn(PT_Peer *peer, void *ud)
{
    (void)peer; (void)ud;
    g_connected++;
    rec_order('C');
}

static void on_disc(PT_Peer *peer, PT_DisconnectReason reason, void *ud)
{
    (void)peer; (void)ud;
    g_disconnected++;
    g_last_reason = reason;
    rec_order('X');
}

static void on_msg(PT_Peer *peer, unsigned char type,
                   const void *data, size_t len, void *ud)
{
    (void)peer; (void)ud;
    g_messages++;
    g_last_type = type;
    g_last_msg_len = len;
    if (len <= sizeof(g_last_msg)) {
        memcpy(g_last_msg, data, len);
    }
    rec_order('M');
}

static int g_log_hits;
static const char *g_log_want;

static void count_log(const char *msg, int len, void *ud)
{
    (void)len; (void)ud;
    if (strstr(msg, g_log_want)) g_log_hits++;
}

static void (*g_backend_shutdown)(PT_Context_Internal *ctx);

/* A backend with something to report as it closes. */
static void noisy_shutdown(PT_Context_Internal *ctx)
{
    pt_fire_error(ctx, NULL, PT_ERR_NO_ROOM, "closing");
    g_backend_shutdown(ctx);
}

static void on_err(PT_Peer *peer, PT_Status error, const char *desc, void *ud)
{
    (void)peer; (void)ud;
    g_errors++;
    g_last_error = error;
    strncpy(g_last_desc, desc ? desc : "", sizeof(g_last_desc) - 1);
}

static int g_list_whole;
static const PT_Context_Internal *g_listed;

/* What the app sees of the peer list from inside PT_OnError. */
static void note_list(PT_Peer *peer, PT_Status error, const char *desc,
                      void *ud)
{
    const PT_Context_Internal *ctx;
    int i;
    int used = 0;

    on_err(peer, error, desc, ud);
    ctx = g_listed;
    for (i = 0; i < ctx->max_peers; i++) used += ctx->peers[i].in_use;
    g_list_whole = used == ctx->peer_count;
}

static void on_disc_found(PT_Peer *peer, void *ud)
{
    (void)peer; (void)ud;
    g_discovered++;
}

static void on_lost(PT_Peer *peer, void *ud)
{
    (void)peer; (void)ud;
    g_lost++;
}

static void reset_recorders(void)
{
    g_connected = 0;
    g_disconnected = 0;
    g_messages = 0;
    g_disconnect_calls = 0;
    g_connect_calls = 0;
    g_errors = 0;
    g_tcp_sends = 0;
    g_tcp_send_fail = 0;
    g_tcp_window = -1;
    g_tcp_last_frame_len = 0;
    memset(g_tcp_last_frame, 0, sizeof(g_tcp_last_frame));
    g_discovered = 0;
    g_lost = 0;
    g_udp_broadcasts = 0;
    g_udp_last_len = 0;
    g_last_error = PT_OK;
    g_last_reason = (PT_DisconnectReason)-1;
    g_last_msg_len = 0;
    memset(g_last_msg, 0, sizeof(g_last_msg));
    g_order[0] = '\0';
}

/* ------------------------------------------------------------------ */
/* Peer / frame helpers                                                */
/* ------------------------------------------------------------------ */

static PT_Context_Internal *g_ctx;

/* A peer as a dial made at that second left it; 0 for no dial. */
static void dial_at(PT_Peer_Internal *p, unsigned long stamp)
{
    p->connect_start = stamp;
    p->dial = stamp ? PT_DIAL_PENDING : PT_DIAL_IDLE;
}

/* Reuse the pre-allocated slot 0 (keeps its buffer pointers), reset the
   lifecycle fields to a known starting state.  tcp_fd = -1 makes the
   POSIX tcp_disconnect a harmless no-op. */
static PT_Peer_Internal *fresh_peer(PT_PeerState state)
{
    PT_Peer_Internal *p = &g_ctx->peers[0];

    p->in_use = 1;
    p->linked = (state == PT_PEER_CONNECTED);
    p->reported = 1;
    p->backoff = 0;
    p->state = state;
    /* a dial only just begun, unless connected */
    dial_at(p, (state == PT_PEER_CONNECTED) ? 0 :
               g_ctx->current_time ? g_ctx->current_time : 1);
    p->tcp_recv_len = 0;
    p->reassembly_total = 0;
    p->reassembly_received = 0;
    p->platform_peer.tcp_fd = -1;
    strcpy(p->name, "mock");
    return p;
}

/* Append a raw byte string to a peer's TCP receive buffer, exactly as a
   backend's next_event would before reporting DATA/CLOSED. */
static void stage_bytes(PT_Peer_Internal *p, const unsigned char *b, size_t n)
{
    memcpy(p->tcp_recv_buf + p->tcp_recv_len, b, n);
    p->tcp_recv_len += n;
}

/* Return every peer slot to the free/idle state (in_use=0) so a test that
   relies on pt_alloc_peer()/discovery/rank starts from an empty roster.
   Buffer pointers are preserved (pt_alloc_peer never touches them). */
static void reset_all_peers(void)
{
    int i;
    for (i = 0; i < g_ctx->max_peers; i++) {
        PT_Peer_Internal *p = &g_ctx->peers[i];
        p->in_use = 0;
        p->state = PT_PEER_DISCONNECTED;
        p->ip_addr = 0;
        p->name[0] = '\0';
        p->last_seen = 0;
        dial_at(p, 0);
        p->txq_holder = NULL;
        p->linked = 0;
        p->auto_dial = 0;
        p->held = 0;
        p->inbound = 0;
        p->mesh_wait = 0;
        p->dial_why = PT_WHY_UNKNOWN;
        p->dial_warned = 0;
        p->tcp_recv_len = 0;
        p->reassembly_total = 0;
        p->reassembly_received = 0;
        p->txq_head = 0;
        p->txq_len = 0;
        p->tx_failed = 0;
        p->platform_peer.tcp_fd = -1;
    }
    g_ctx->peer_count = 0;
}

/* Build a v2 discovery packet (6-byte header + name + NUL) into buf and
   return its length.  flags is PT_DISCOVERY_FLAG_ANNOUNCE / _LEAVE. */
static size_t build_discovery(unsigned char *buf, unsigned char version,
                              unsigned char flags, const char *name)
{
    size_t namelen = strlen(name);
    buf[0] = PT_MAGIC_0;
    buf[1] = PT_MAGIC_1;
    buf[2] = PT_MAGIC_2;
    buf[3] = PT_MAGIC_3;
    buf[4] = version;
    buf[5] = flags;
    buf[PT_DISCOVERY_RUN] = 1;
    memcpy(buf + PT_DISCOVERY_HEADER, name, namelen);
    buf[PT_DISCOVERY_HEADER + namelen] = '\0';
    return PT_DISCOVERY_HEADER + namelen + 1;
}

static const unsigned char GOODBYE[4] = { 0x00, 0x00, PT_MSG_TYPE_GOODBYE, 0x00 };
/* MSG_TYPE frame, 2-byte payload "hi" */
static const unsigned char MSG_HI[6] = { 0x00, 0x02, MSG_TYPE, 0x00, 'h', 'i' };

/* An empty keep-alive: enough for a caller nobody heard to be told of. */
static const unsigned char ALIVE[4] = { 0x00, 0x00, PT_MSG_TYPE_KEEPALIVE, 0x00 };

/* A packet or a call as it arrives once discovery has started.  Most tests
   keep it unstarted, so that nothing times out under them. */
static void heard(const void *data, size_t len, unsigned long ip)
{
    int was = g_ctx->discovery_listening;

    g_ctx->discovery_listening = 1;
    pt_discovery_receive(g_ctx, data, len, ip);
    g_ctx->discovery_listening = was;
}

static PT_Peer_Internal *incoming_from(unsigned long ip,
                                       const PT_PlatformPeer *ppeer)
{
    int was = g_ctx->discovery_listening;
    PT_Peer_Internal *peer;

    g_ctx->discovery_listening = 1;
    peer = pt_handle_incoming_connection(g_ctx, ip, ppeer);
    g_ctx->discovery_listening = was;
    return peer;
}

/* ------------------------------------------------------------------ */
/* Direct transition tests (no PT_Poll)                                */
/* ------------------------------------------------------------------ */

static void he_speaks(PT_Peer_Internal *p);

static void test_connect_success(void)
{
    PT_Peer_Internal *p = fresh_peer(PT_PEER_DISCONNECTED);
    printf("[connect_success]\n");
    dial_at(p, 1); /* mid-connect */
    reset_recorders();

    pt_complete_connect(g_ctx, p, 1);

    CHECK(p->state == PT_PEER_CONNECTED, "peer state -> CONNECTED");
    CHECK(g_connected == 0, "told only once he is heard");
    he_speaks(p);
    CHECK(g_connected == 1, "on_connected fired once");
    CHECK(p->dial != PT_DIAL_PENDING, "the dial is over");
    CHECK(g_disconnected == 0, "no disconnect on success");
}

static void test_connect_failure(void)
{
    PT_Peer_Internal *p = fresh_peer(PT_PEER_DISCONNECTED);
    printf("[connect_failure]\n");
    dial_at(p, 1);
    reset_recorders();

    pt_complete_connect(g_ctx, p, 0);

    CHECK(p->state == PT_PEER_DISCONNECTED, "peer state -> DISCONNECTED");
    CHECK(g_connected == 0, "on_connected NOT fired on failure");
    CHECK(p->dial != PT_DIAL_PENDING, "the dial is over");
}

static void test_close_clean_goodbye(void)
{
    PT_Peer_Internal *p = fresh_peer(PT_PEER_CONNECTED);
    printf("[close_clean_goodbye]\n");
    stage_bytes(p, GOODBYE, sizeof(GOODBYE));
    reset_recorders();

    pt_drain_disconnect(g_ctx, p);

    CHECK(g_disconnected == 1, "on_disconnected fired once");
    CHECK(g_last_reason == PT_QUIT, "reason is QUIT (goodbye parsed)");
    CHECK(p->state == PT_PEER_DISCONNECTED, "peer state -> DISCONNECTED");
}

static void test_close_abrupt(void)
{
    PT_Peer_Internal *p = fresh_peer(PT_PEER_CONNECTED);
    printf("[close_abrupt]\n");
    /* no buffered goodbye */
    reset_recorders();

    pt_drain_disconnect(g_ctx, p);

    CHECK(g_disconnected == 1, "on_disconnected fired once");
    CHECK(g_last_reason == PT_DISCONNECT_ERROR,
          "reason is ERROR (no goodbye)");
    CHECK(p->state == PT_PEER_DISCONNECTED, "peer state -> DISCONNECTED");
}

/* The headline property: a message buffered together with the goodbye in
   the final read must BOTH be delivered -- message callback, then a clean
   QUIT.  This is what collapsing DATA+close into one CLOSED guarantees. */
static void test_close_message_then_goodbye(void)
{
    PT_Peer_Internal *p = fresh_peer(PT_PEER_CONNECTED);
    printf("[close_message_then_goodbye]\n");
    stage_bytes(p, MSG_HI, sizeof(MSG_HI));
    stage_bytes(p, GOODBYE, sizeof(GOODBYE));
    reset_recorders();

    pt_drain_disconnect(g_ctx, p);

    CHECK(g_messages == 1, "buffered message delivered");
    CHECK(g_last_msg_len == 2 && memcmp(g_last_msg, "hi", 2) == 0,
          "message payload intact");
    CHECK(g_disconnected == 1, "on_disconnected fired once");
    CHECK(g_last_reason == PT_QUIT, "reason is QUIT");
    CHECK(strcmp(g_order, "MX") == 0, "order: message before disconnect");
}

/* ------------------------------------------------------------------ */
/* Mock backend -- exercises the PT_Poll next_event() drain loop        */
/* ------------------------------------------------------------------ */

typedef struct {
    PT_EventType        type;
    PT_Peer_Internal   *peer;
    int                 ok;
    const unsigned char *bytes;  /* staged into recv buf before the event */
    size_t              len;
} ScriptStep;

static ScriptStep   g_script[8];
static int          g_script_n;
static int          g_script_cursor;

static int mock_next_event(PT_Context_Internal *ctx, PT_Event *out)
{
    ScriptStep *s;
    (void)ctx;

    if (g_script_cursor >= g_script_n) {
        out->type = PT_EVT_NONE;
        out->peer = NULL;
        return 0;
    }

    s = &g_script[g_script_cursor++];
    if (s->bytes && s->len > 0) {
        stage_bytes(s->peer, s->bytes, s->len);
    }
    out->type = s->type;
    out->peer = s->peer;
    out->ok = s->ok;
    return 1;
}

static PT_Status mock_udp_broadcast(PT_Context_Internal *c, unsigned short p,
                                    const void *d, size_t l)
{
    (void)c;
    g_udp_last_port = p;
    memcpy(g_udp_last, d, l < sizeof(g_udp_last) ? l : sizeof(g_udp_last));
    g_udp_broadcasts++;
    g_udp_last_len = l;
    return PT_OK;
}

static unsigned g_leaves_straight;      /* the slots a leave was sent to */
static int g_udp_sends;                 /* datagrams sent to one machine */

static PT_Status mock_udp_send(PT_Context_Internal *c,
                               const PT_Peer_Internal *pe,
                               unsigned short p, const void *d, size_t l)
{
    memcpy(g_udp_last, d, l < sizeof(g_udp_last) ? l : sizeof(g_udp_last));
    g_udp_last_len = l;
    g_udp_sends++;
    if (p == PT_DISCOVERY_PORT && l > 5 &&
        ((const unsigned char *)d)[5] == PT_DISCOVERY_FLAG_LEAVE) {
        g_leaves_straight |= 1u << (pe - c->peers);
    }
    return PT_OK;
}

/* Counts calls and captures the bytes of the last one so tests can assert
   what was sent (keepalive frames, chunk seq/total).  g_tcp_window limits
   how much is taken (-1 = all); g_tcp_send_fail makes the link broken. */
static long mock_tcp_send(PT_Context_Internal *c, PT_Peer_Internal *pe,
                          const void *d, size_t l)
{
    size_t n;
    (void)c; (void)pe;
    g_tcp_sends++;
    if (g_tcp_send_fail) return -1;
    if (g_tcp_window >= 0 && (long)l > g_tcp_window) l = (size_t)g_tcp_window;
    if (g_tcp_window >= 0) g_tcp_window -= (long)l;
    n = l < sizeof(g_tcp_last_frame) ? l : sizeof(g_tcp_last_frame);
    g_tcp_last_frame_len = l;
    memcpy(g_tcp_last_frame, d, n);
    if (g_wire_on && g_wire_len + l <= sizeof(g_wire)) {
        memcpy(g_wire + g_wire_len, d, l);
        g_wire_len += l;
    }
    return (long)l;
}

static void mock_tcp_disconnect(PT_Context_Internal *c, PT_Peer_Internal *pe)
{ (void)c; g_disconnect_calls++; pe->platform_peer.tcp_fd = -1; }

/* Records auto-mesh / manual dials.  Returns PT_OK so PT_Connect sets
   connect_start (marking a dial in flight), exactly like a real backend.
   tcp_fd stands in for the live transport the dial opens. */
static PT_Status mock_tcp_connect(PT_Context_Internal *c, PT_Peer_Internal *pe)
{ (void)c; pe->platform_peer.tcp_fd = 78; g_connect_calls++; return PT_OK; }

static PT_Status mock_udp_broadcast_fails(PT_Context_Internal *c,
                                          unsigned short p,
                                          const void *d, size_t l)
{ (void)c; (void)p; (void)d; (void)l; return PT_ERR_SEND_FAILED; }

static PT_Status mock_tcp_connect_fails(PT_Context_Internal *c,
                                        PT_Peer_Internal *pe)
{ (void)c; (void)pe; return PT_ERR_DIAL_FAILED; }

/* Install a fully-wired mock backend (all no-ops) and return the ops that
   were in place, so the caller can restore them. */
static long mock_tcp_read(PT_Context_Internal *ctx, PT_Peer_Internal *peer)
{
    (void)ctx; (void)peer;
    return 0;   /* nothing waiting */
}

static PT_PlatformOps g_mock_ops;
static PT_PlatformOps *install_mock_ops(void)
{
    PT_PlatformOps *saved = g_ctx->platform_ops;
    memset(&g_mock_ops, 0, sizeof(g_mock_ops));
    g_mock_ops.udp_broadcast  = mock_udp_broadcast;
    g_mock_ops.udp_send       = mock_udp_send;
    g_mock_ops.tcp_send       = mock_tcp_send;
    g_mock_ops.tcp_connect    = mock_tcp_connect;
    g_mock_ops.tcp_disconnect = mock_tcp_disconnect;
    g_mock_ops.tcp_read       = mock_tcp_read;
    g_mock_ops.next_event     = mock_next_event;
    g_ctx->platform_ops = &g_mock_ops;
    return saved;
}

static void test_poll_drain_order(void)
{
    PT_PlatformOps mock;
    PT_PlatformOps *saved;
    PT_Peer_Internal *p;

    printf("[poll_drain_order]\n");

    /* Mock ops: real init/shutdown unused during poll; everything the
       drain loop can touch is a safe no-op. */
    memset(&mock, 0, sizeof(mock));
    mock.udp_broadcast  = mock_udp_broadcast;
    mock.udp_send       = mock_udp_send;
    mock.tcp_send       = mock_tcp_send;
    mock.tcp_disconnect = mock_tcp_disconnect;
    mock.tcp_read       = mock_tcp_read;
    mock.next_event     = mock_next_event;

    p = fresh_peer(PT_PEER_DISCONNECTED);
    dial_at(p, 1);
    reset_recorders();

    g_script_n = 0;
    g_script_cursor = 0;
    g_script[g_script_n].type = PT_EVT_CONNECTED;
    g_script[g_script_n].peer = p;
    g_script[g_script_n].ok = 1;
    g_script_n++;
    g_script[g_script_n].type = PT_EVT_DATA;
    g_script[g_script_n].peer = p;
    g_script[g_script_n].bytes = MSG_HI;
    g_script[g_script_n].len = sizeof(MSG_HI);
    g_script_n++;
    g_script[g_script_n].type = PT_EVT_CLOSED;
    g_script[g_script_n].peer = p;
    g_script[g_script_n].bytes = GOODBYE;
    g_script[g_script_n].len = sizeof(GOODBYE);
    g_script_n++;

    saved = g_ctx->platform_ops;
    g_ctx->platform_ops = &mock;
    PT_Poll((PT_Context *)g_ctx);
    g_ctx->platform_ops = saved;

    CHECK(g_connected == 1, "drain: connected once");
    CHECK(g_messages == 1, "drain: message delivered");
    CHECK(g_disconnected == 1, "drain: disconnected once");
    CHECK(g_last_reason == PT_QUIT, "drain: reason QUIT");
    CHECK(strcmp(g_order, "CMX") == 0,
          "drain order: connect, message, disconnect");
}

/* ------------------------------------------------------------------ */
/* Simultaneous-connect tiebreaker (pt_handle_incoming_connection)      */
/*                                                                      */
/* Deterministic rule: the connection dialed by the LOWER-IP peer wins. */
/* The classic tiebreaker only fires while our outbound is still        */
/* pending; these cover the race where our own outbound COMPLETED first */
/* (peer already CONNECTED) and the remote's incoming then arrives --   */
/* the exact window that looped the Mac SE ~16x in test_multi.          */
/* ------------------------------------------------------------------ */

/* We are the HIGHER-IP peer, already connected via our own outbound.
   The remote (lower IP) will keep its outbound and drop ours, so we
   must swap to the incoming -- silently, since the app already saw a
   connect.  Blindly rejecting here is what caused both sides to hold a
   different connection and both abort ~200ms later.

   This is the ONLY tiebreak test that FAILS on the pre-fix code (which
   returned early, rejecting the incoming).  The other two land in the
   reject branch on both old and new code -- they are regression guards
   for behaviour the fix must preserve, not validators of the fix. */
static void test_tiebreak_swap_outbound_for_incoming(void)
{
    PT_PlatformOps *saved;
    PT_PlatformPeer incoming;
    PT_Peer_Internal *p = fresh_peer(PT_PEER_CONNECTED);

    printf("[tiebreak_swap_outbound_for_incoming]\n");
    p->ip_addr = 0x0A000001UL;          /* remote = lower IP */
    p->inbound = 0;                     /* connected via our own dial */
    p->platform_peer.tcp_fd = 7;        /* our outbound socket */
    g_ctx->local_ip = 0x0A000002UL;     /* us = higher IP */
    reset_recorders();

    saved = install_mock_ops();
    memset(&incoming, 0, sizeof(incoming));
    incoming.tcp_fd = 42;               /* accepted incoming socket */
    incoming_from(p->ip_addr, &incoming);
    g_ctx->platform_ops = saved;

    CHECK(g_disconnect_calls == 1, "old outbound transport closed");
    CHECK(p->platform_peer.tcp_fd == 42, "incoming socket adopted");
    CHECK(p->inbound == 1, "peer now marked inbound");
    CHECK(p->state == PT_PEER_CONNECTED, "CONNECTED on the new link");
    /* anything queued on the old link is gone, so the app must hear of it */
    CHECK(g_disconnected == 1, "loss of the old link reported");
    CHECK(g_connected == 1, "new link reported");

    /* Fabricated fds are not real sockets -- clear so PT_Shutdown's
       disconnect sweep does not close() an unrelated descriptor. */
    p->platform_peer.tcp_fd = -1;
    p->state = PT_PEER_DISCONNECTED;
}

/* The peer's records cleared, and a second call from it, on fd 42. */
static void second_call(PT_Peer_Internal *p)
{
    PT_PlatformOps *saved = install_mock_ops();
    PT_PlatformPeer incoming;

    reset_recorders();
    memset(&incoming, 0, sizeof(incoming));
    incoming.tcp_fd = 42;
    incoming_from(p->ip_addr, &incoming);
    g_ctx->platform_ops = saved;
}

/* We are the LOWER-IP peer, connected via our own outbound.  We keep it
   and reject the higher peer's incoming (which they will abandon). */
static void test_tiebreak_lower_keeps_outbound(void)
{
    PT_Peer_Internal *p = fresh_peer(PT_PEER_CONNECTED);

    printf("[tiebreak_lower_keeps_outbound]\n");
    p->ip_addr = 0x0A000002UL;          /* remote = higher IP */
    p->inbound = 0;                     /* connected via our own dial */
    p->platform_peer.tcp_fd = 7;
    g_ctx->local_ip = 0x0A000001UL;     /* us = lower IP */
    second_call(p);

    CHECK(g_disconnect_calls == 0, "our outbound left intact");
    CHECK(p->platform_peer.tcp_fd == 7, "incoming rejected, fd unchanged");
    CHECK(p->inbound == 0, "still outbound");
    CHECK(p->state == PT_PEER_CONNECTED, "still CONNECTED");

    p->platform_peer.tcp_fd = -1;
    p->state = PT_PEER_DISCONNECTED;
}

/* We already hold the AGREED inbound connection.  A further incoming from
   the same peer is a true duplicate and must be rejected even though we
   are the higher IP -- no swap, no flap. */
static void test_tiebreak_true_duplicate_rejected(void)
{
    PT_Peer_Internal *p = fresh_peer(PT_PEER_CONNECTED);

    printf("[tiebreak_true_duplicate_rejected]\n");
    p->ip_addr = 0x0A000001UL;          /* remote = lower IP */
    p->inbound = 1;                     /* already the accepted connection */
    p->platform_peer.tcp_fd = 7;
    g_ctx->local_ip = 0x0A000002UL;     /* us = higher IP */
    second_call(p);

    CHECK(g_disconnect_calls == 0, "agreed connection left intact");
    CHECK(p->platform_peer.tcp_fd == 7, "duplicate rejected, fd unchanged");
    CHECK(p->state == PT_PEER_CONNECTED, "still CONNECTED");
    CHECK(g_disconnected == 0, "no disconnect on duplicate reject");

    p->platform_peer.tcp_fd = -1;
    p->state = PT_PEER_DISCONNECTED;
}

/* ------------------------------------------------------------------ */
/* Incoming-connection adoption: who owns the accepted transport?       */
/*                                                                      */
/* After pt_handle_incoming_connection every backend must decide whether */
/* to keep or tear down the transport it just accepted, i.e. whether a   */
/* peer slot adopted it.  These pin that outcome for each branch, both   */
/* by scanning the slots (what the backends used to do) and via the      */
/* function's return value.                                              */
/* ------------------------------------------------------------------ */

static PT_Peer_Internal *adopter_of_fd(int fd)
{
    int i;
    for (i = 0; i < g_ctx->max_peers; i++) {
        if (g_ctx->peers[i].in_use &&
            g_ctx->peers[i].platform_peer.tcp_fd == fd) {
            return &g_ctx->peers[i];
        }
    }
    return NULL;
}

static void test_incoming_adoption(void)
{
    PT_PlatformOps *saved;
    PT_PlatformPeer incoming;
    PT_Peer_Internal *p, *r;
    int i;

    printf("[incoming_adoption]\n");
    saved = install_mock_ops();
    memset(&incoming, 0, sizeof(incoming));
    incoming.tcp_fd = 42;
    g_ctx->local_ip = 0x0A000002UL;

    /* unknown peer, room available: a fresh slot adopts */
    reset_all_peers();
    reset_recorders();
    r = incoming_from(0x0A000009UL, &incoming);
    p = adopter_of_fd(42);
    CHECK(p != NULL && p->ip_addr == 0x0A000009UL, "new peer: slot adopts fd");
    CHECK(r == p, "new peer: returns the adopting slot");
    if (p) { p->platform_peer.tcp_fd = -1; p->state = PT_PEER_DISCONNECTED; }

    /* pending outbound, we are higher IP: cancel ours, adopt incoming */
    reset_all_peers();
    reset_recorders();
    p = fresh_peer(PT_PEER_DISCOVERED);
    p->ip_addr = 0x0A000001UL;
    p->platform_peer.tcp_fd = 7;
    r = incoming_from(p->ip_addr, &incoming);
    CHECK(adopter_of_fd(42) == p, "pending outbound, higher IP: incoming adopted");
    CHECK(r == p, "pending outbound, higher IP: returns the slot");
    p->platform_peer.tcp_fd = -1; p->state = PT_PEER_DISCONNECTED;

    /* pending outbound, we are lower IP: incoming rejected */
    reset_all_peers();
    reset_recorders();
    g_ctx->local_ip = 0x0A000001UL;
    p = fresh_peer(PT_PEER_DISCOVERED);
    p->ip_addr = 0x0A000002UL;
    p->platform_peer.tcp_fd = 7;
    r = incoming_from(p->ip_addr, &incoming);
    CHECK(adopter_of_fd(42) == NULL, "pending outbound, lower IP: not adopted");
    CHECK(r == NULL, "pending outbound, lower IP: returns NULL");
    p->platform_peer.tcp_fd = -1; p->state = PT_PEER_DISCONNECTED;
    dial_at(p, 0);

    /* connected duplicate: rejected */
    reset_all_peers();
    reset_recorders();
    g_ctx->local_ip = 0x0A000002UL;
    p = fresh_peer(PT_PEER_CONNECTED);
    p->ip_addr = 0x0A000001UL;
    p->inbound = 1;
    p->platform_peer.tcp_fd = 7;
    r = incoming_from(p->ip_addr, &incoming);
    CHECK(adopter_of_fd(42) == NULL, "duplicate: not adopted");
    CHECK(r == NULL, "duplicate: returns NULL");
    p->platform_peer.tcp_fd = -1; p->state = PT_PEER_DISCONNECTED;

    /* connected outbound, we are higher IP: swap -> existing slot adopts */
    reset_all_peers();
    reset_recorders();
    g_ctx->local_ip = 0x0A000002UL;
    p = fresh_peer(PT_PEER_CONNECTED);
    p->ip_addr = 0x0A000001UL;
    p->inbound = 0;
    p->platform_peer.tcp_fd = 7;
    r = incoming_from(p->ip_addr, &incoming);
    CHECK(adopter_of_fd(42) == p, "swap: existing slot adopts incoming");
    CHECK(r == p, "swap: returns the existing slot");
    p->platform_peer.tcp_fd = -1; p->state = PT_PEER_DISCONNECTED;

    /* no room: not adopted */
    reset_all_peers();
    reset_recorders();
    for (i = 0; i < g_ctx->max_peers; i++) {
        g_ctx->peers[i].in_use = 1;
        g_ctx->peers[i].ip_addr = 0;
    }
    r = incoming_from(0x0A000063UL, &incoming);
    CHECK(adopter_of_fd(42) == NULL, "no room: not adopted");
    CHECK(r == NULL, "no room: returns NULL");
    for (i = 0; i < g_ctx->max_peers; i++) {
        g_ctx->peers[i].in_use = 0;
        g_ctx->peers[i].platform_peer.tcp_fd = -1;
        g_ctx->peers[i].state = PT_PEER_DISCONNECTED;
    }

    g_ctx->platform_ops = saved;
    reset_all_peers();
}

/* Re-entrant on_connected: during the accept, the app disconnects the
   peer that just adopted the transport and dials a different one.  Core
   must hand back the (now transport-less) adopter and leave the new dial
   alone; backends then must not tear down the handle the dial now owns. */
static PT_Peer_Internal *g_reent_a, *g_reent_b;
static void on_conn_reentrant(PT_Peer *peer, void *ud)
{
    (void)peer; (void)ud;
    PT_Disconnect((PT_Context *)g_ctx, (PT_Peer *)g_reent_a);
    TAKEN(PT_Connect((PT_Context *)g_ctx, (PT_Peer *)g_reent_b));
}

static void test_incoming_reentrant_dial(void)
{
    PT_PlatformOps *saved;
    PT_PlatformPeer incoming;
    PT_Peer_Internal *r;

    printf("[incoming_reentrant_dial]\n");
    saved = install_mock_ops();
    reset_all_peers();
    reset_recorders();
    g_ctx->local_ip = 0x0A000002UL;
    g_reent_a = &g_ctx->peers[0];
    g_reent_b = &g_ctx->peers[1];
    g_reent_a->in_use = 1; g_reent_a->state = PT_PEER_DISCOVERED;
    g_reent_a->ip_addr = 0x0A000001UL; g_reent_a->platform_peer.tcp_fd = -1;
    strcpy(g_reent_a->name, "a");   /* heard: told of at once */
    g_reent_b->in_use = 1; g_reent_b->state = PT_PEER_DISCOVERED;
    g_reent_b->ip_addr = 0x0A000003UL; g_reent_b->platform_peer.tcp_fd = -1;
    g_ctx->peer_count = 2;
    memset(&incoming, 0, sizeof(incoming));
    incoming.tcp_fd = 42;

    PT_OnConnected((PT_Context *)g_ctx, on_conn_reentrant, NULL);
    r = incoming_from(g_reent_a->ip_addr, &incoming);
    PT_OnConnected((PT_Context *)g_ctx, on_conn, NULL);

    CHECK(r == g_reent_a, "reentrant: returns the adopting slot");
    CHECK(r->platform_peer.tcp_fd != 42, "reentrant: adopter released the handle");
    CHECK(g_reent_b->dial == PT_DIAL_PENDING, "reentrant: second dial in flight");
    CHECK(g_reent_b->platform_peer.tcp_fd == 78, "reentrant: second dial keeps its transport");

    g_reent_b->platform_peer.tcp_fd = -1; dial_at(g_reent_b, 0);
    g_ctx->platform_ops = saved;
    reset_all_peers();
}

/* Waits are on the condition, bounded: nothing here depends on how fast the
   host is. */
#define WAIT_MS 5000

static unsigned long now_ms(void)
{
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return (unsigned long)tv.tv_sec * 1000UL + (unsigned long)tv.tv_usec / 1000;
}

/* As on_conn_reentrant, on a link that has just failed: such a link is closed
   at once, not in the background, so its number is free for the new dial. */
static void on_conn_reentrant_failed(PT_Peer *peer, void *ud)
{
    g_reent_a->tx_failed = 1;
    on_conn_reentrant(peer, ud);
}

/* POSIX accept path with a real socket: a re-entrant on_connected closes
   the accepted fd (PT_Disconnect) and dials another peer, whose socket()
   reuses that fd number.  The accept code must not close that live dial. */
static void test_posix_accept_fd_reuse(void)
{
    PT_Peer_Internal *a = &g_ctx->peers[0], *b = &g_ctx->peers[1];
    struct sockaddr_in sa;
    unsigned long end;
    int client;

    printf("[posix_accept_fd_reuse]\n");
    reset_all_peers();
    reset_recorders();
    g_ctx->discovery_listening = 1;   /* callers are accepted */
    g_ctx->local_ip = htonl(0x0A000001UL);
    if (g_ctx->platform_ops->tcp_listen(g_ctx) != PT_OK) {
        CHECK(0, "tcp_listen for fd-reuse test");
        g_ctx->discovery_listening = 0;
        return;
    }
    a->in_use = 1; a->state = PT_PEER_DISCOVERED;
    a->ip_addr = htonl(0x7F000001UL); a->platform_peer.tcp_fd = -1;
    strcpy(a->name, "a");
    b->in_use = 1; b->state = PT_PEER_DISCOVERED;
    b->ip_addr = htonl(0x7F000002UL); b->platform_peer.tcp_fd = -1;
    g_ctx->peer_count = 2;
    g_reent_a = a; g_reent_b = b;

    client = socket(AF_INET, SOCK_STREAM, 0);
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_port = htons(PT_TCP_PORT);
    sa.sin_addr.s_addr = htonl(0x7F000001UL);
    CHECK(connect(client, (struct sockaddr *)&sa, sizeof(sa)) == 0,
          "client connects to listener");

    PT_OnConnected((PT_Context *)g_ctx, on_conn_reentrant_failed, NULL);
    /* macOS may show the caller a moment after connect() returns */
    end = now_ms() + WAIT_MS;
    while (b->dial != PT_DIAL_PENDING && now_ms() < end)
        PT_Poll((PT_Context *)g_ctx);
    PT_OnConnected((PT_Context *)g_ctx, on_conn, NULL);

    CHECK(b->dial == PT_DIAL_PENDING, "fd-reuse: second dial started");
    CHECK(b->platform_peer.tcp_fd >= 0 &&
          fcntl(b->platform_peer.tcp_fd, F_GETFD) != -1,
          "fd-reuse: second dial's socket not closed by accept path");

    if (b->platform_peer.tcp_fd >= 0) close(b->platform_peer.tcp_fd);
    close(client);
    reset_all_peers();
    g_ctx->discovery_listening = 0;
}

/* ------------------------------------------------------------------ */
/* No-room incoming connection (pt_handle_incoming_connection)          */
/*                                                                      */
/* When every peer slot is full, an unknown peer's incoming transport   */
/* cannot be adopted.  Core must fire PT_ERR_NO_ROOM and return WITHOUT  */
/* closing the transport -- the platform layer that accepted it owns the */
/* teardown (POSIX's accept guard closes the fd once when it sees no     */
/* peer took it).  The old code close()d the fd here too, so the fd was  */
/* closed twice: a latent double-close / fd-reuse hazard.               */
/*                                                                      */
/* This FAILS on the pre-fix code: we hand core a REAL fd (dup of        */
/* stdout); the old core would close() it, so the post-call F_GETFD      */
/* probe would report it gone.  The fix leaves it open. */
static void test_no_room_leaves_fd_to_platform(void)
{
    PT_PlatformOps *saved;
    PT_PlatformPeer incoming;
    int realfd;
    int i;

    printf("[no_room_leaves_fd_to_platform]\n");

    realfd = dup(1);   /* a genuine open descriptor core must not touch */
    if (realfd < 0) {
        CHECK(0, "dup(1) for real-fd probe");
        return;
    }

    /* Fill every slot so pt_alloc_peer() fails for an unknown peer. */
    for (i = 0; i < g_ctx->max_peers; i++) {
        g_ctx->peers[i].in_use = 1;
        g_ctx->peers[i].ip_addr = 0;   /* none match the probe IP below */
    }
    reset_recorders();

    saved = install_mock_ops();
    memset(&incoming, 0, sizeof(incoming));
    incoming.tcp_fd = realfd;
    /* 0x0A000063 matches no slot (all ip_addr == 0) -> unknown peer path. */
    incoming_from(0x0A000063UL, &incoming);
    g_ctx->platform_ops = saved;

    CHECK(g_errors == 1, "PT_ERR_NO_ROOM error fired");
    CHECK(g_last_error == PT_ERR_NO_ROOM, "error code is NO_ROOM");
    CHECK(g_disconnect_calls == 0, "core did not call tcp_disconnect");
    CHECK(fcntl(realfd, F_GETFD) != -1,
          "core left the fd open (no double-close)");

    close(realfd);
    /* Release the slots we commandeered so later state stays clean. */
    for (i = 0; i < g_ctx->max_peers; i++) {
        g_ctx->peers[i].in_use = 0;
        g_ctx->peers[i].platform_peer.tcp_fd = -1;
        g_ctx->peers[i].state = PT_PEER_DISCONNECTED;
    }
}

/* ------------------------------------------------------------------ */
/* Auto-mesh dial sweep (pt_mesh_dial_sweep)                            */
/*                                                                      */
/* The topology layer: when enabled, keep a dial open to every          */
/* discovered peer THIS node is the designated initiator for            */
/* (local_ip < peer ip), throttled by a retry timer, self-healing after */
/* a drop, and never dialing a pair from both sides.                    */
/* ------------------------------------------------------------------ */

static void test_auto_mesh_sweep(void)
{
    PT_PlatformOps *saved;
    PT_Peer_Internal *hi, *lo;

    printf("[auto_mesh_sweep]\n");
    reset_all_peers();
    reset_recorders();
    saved = install_mock_ops();

    g_ctx->local_ip = 0x0A000002UL;             /* us */

    hi = &g_ctx->peers[0];                      /* higher IP -> we dial it  */
    hi->in_use = 1; hi->state = PT_PEER_DISCOVERED;
    hi->ip_addr = 0x0A000003UL; dial_at(hi, 0);
    strcpy(hi->name, "hi");

    lo = &g_ctx->peers[1];                      /* lower IP -> it dials us  */
    lo->in_use = 1; lo->state = PT_PEER_DISCOVERED;
    lo->ip_addr = 0x0A000001UL; dial_at(lo, 0);
    strcpy(lo->name, "lo");

    g_ctx->peer_count = 2;
    g_ctx->current_time = 100;

    /* Disabled: the sweep is a pure no-op regardless of dialable peers. */
    g_ctx->auto_mesh = 0;
    g_ctx->mesh_dial_timer = 0;
    pt_mesh_dial_sweep(g_ctx);
    CHECK(g_connect_calls == 0, "auto-mesh off: no dials");

    /* Enabled: dials only the higher-IP peer -- each pair from one side. */
    g_ctx->auto_mesh = 1;
    g_ctx->mesh_dial_timer = 0;
    pt_mesh_dial_sweep(g_ctx);
    CHECK(g_connect_calls == 1, "auto-mesh: exactly one dial this sweep");
    CHECK(hi->dial == PT_DIAL_PENDING, "higher-IP peer dialed (in flight)");
    CHECK(lo->dial != PT_DIAL_PENDING, "lower-IP peer not dialed (it dials us)");

    /* Retry timer: a sweep before the interval elapses does nothing. */
    pt_mesh_dial_sweep(g_ctx);
    CHECK(g_connect_calls == 1, "within retry interval: no extra dials");

    /* Even once the timer elapses, a dial still in flight is not repeated. */
    g_ctx->current_time += PT_MESH_RETRY_INTERVAL;
    pt_mesh_dial_sweep(g_ctx);
    CHECK(g_connect_calls == 1, "in-flight dial not repeated");

    /* The dial fails: peer back to DISCONNECTED, the dial is over.
       The next sweep after the interval re-dials it (self-heal). */
    dial_at(hi, 0);
    hi->state = PT_PEER_DISCONNECTED;
    g_ctx->current_time += PT_MESH_RETRY_INTERVAL;
    pt_mesh_dial_sweep(g_ctx);
    CHECK(g_connect_calls == 2, "dropped peer re-dialed on next sweep");

    /* A connected peer is left alone. */
    hi->state = PT_PEER_CONNECTED; dial_at(hi, 0);
    hi->linked = 1;
    g_ctx->current_time += PT_MESH_RETRY_INTERVAL;
    pt_mesh_dial_sweep(g_ctx);
    CHECK(g_connect_calls == 2, "connected peer not re-dialed");

    g_ctx->platform_ops = saved;
    reset_all_peers();
    g_ctx->auto_mesh = 0;
}

/* The higher IP accepts but cannot be dialled (its firewall): after a
   grace period it dials, and the lower takes that over its stuck dial. */
/* A sweep a while later: how many peers auto-mesh dials. */
static int mesh_dials(void)
{
    g_connect_calls = 0;
    g_ctx->current_time += PT_MESH_FALLBACK + PT_MESH_RETRY_INTERVAL;
    pt_mesh_dial_sweep(g_ctx);
    g_ctx->current_time += PT_MESH_FALLBACK + PT_MESH_RETRY_INTERVAL;
    pt_mesh_dial_sweep(g_ctx);
    return g_connect_calls;
}

/* A connected peer we are the one to dial. */
static PT_Peer_Internal *meshed_peer(void)
{
    PT_Peer_Internal *p;

    reset_all_peers();
    reset_recorders();
    p = fresh_peer(PT_PEER_CONNECTED);
    p->held = 0;
    p->ip_addr = 0x0A000003UL;
    g_ctx->local_ip = 0x0A000002UL;
    return p;
}

/* What the sweep leaves alone: a dial of the app's, a retry not yet due,
   the same address as ours, and a free slot's old dial. */
static void test_mesh_sweep_skips(void)
{
    PT_Context *pub = (PT_Context *)g_ctx;
    PT_PlatformOps *saved = install_mock_ops();
    PT_Peer_Internal *p;
    unsigned long now = g_ctx->current_time;
    unsigned long local = g_ctx->local_ip;

    printf("[mesh_sweep_skips]\n");
    PT_EnableAutoMesh(pub, 1);
    p = meshed_peer();
    p->state = PT_PEER_DISCOVERED;
    dial_at(p, 0);
    p->auto_dial = 0;
    TAKEN(PT_Connect(pub, (PT_Peer *)p));
    mesh_dials();
    CHECK(!p->auto_dial, "the app's dial stays the app's");

    g_mock_ops.tcp_connect = mock_tcp_connect_fails;
    dial_at(p, 0);
    g_errors = 0;
    g_ctx->current_time = 5000;
    g_ctx->mesh_dial_timer = 0;
    p->dial_warned = 0;
    pt_mesh_dial_sweep(g_ctx);
    p->dial_warned = 0;
    pt_mesh_dial_sweep(g_ctx);
    CHECK(g_errors == 1, "a failed dial is not retried at once");

    g_mock_ops.tcp_connect = mock_tcp_connect;
    p->ip_addr = g_ctx->local_ip;
    p->mesh_wait = 0;
    CHECK(mesh_dials() == 0, "nobody at our own address is dialled late");

    p->in_use = 0;
    dial_at(p, 1);
    g_errors = 0;
    g_ctx->current_time = 5000 + PT_CONNECT_TIMEOUT;
    pt_check_peer_timeouts(g_ctx);
    CHECK(g_errors == 0, "a lost peer's dial does not time out");

    PT_EnableAutoMesh(pub, 0);
    g_ctx->current_time = now;
    g_ctx->local_ip = local;
    reset_all_peers();
    g_ctx->platform_ops = saved;
}

static void test_disconnect_holds_mesh(void)
{
    static const unsigned char BYE[4] = {0, 0, PT_MSG_TYPE_GOODBYE, 0};
    PT_Context *pub = (PT_Context *)g_ctx;
    PT_PlatformOps *saved = install_mock_ops();
    PT_PlatformPeer incoming;
    PT_Peer_Internal *p;
    unsigned long now = g_ctx->current_time;
    unsigned long local = g_ctx->local_ip;
    int listening = g_ctx->discovery_listening;

    printf("[disconnect_holds_mesh]\n");
    PT_EnableAutoMesh(pub, 1);

    p = meshed_peer();
    PT_Disconnect(pub, (PT_Peer *)p);
    CHECK(mesh_dials() == 0, "after PT_Disconnect auto-mesh leaves it alone");
    PT_EnableAutoMesh(pub, 1);
    CHECK(mesh_dials() == 1, "until auto-mesh is turned on again");

    p = meshed_peer();
    PT_DisconnectAll(pub);
    CHECK(mesh_dials() == 0, "after PT_DisconnectAll too");
    TAKEN(PT_Connect(pub, (PT_Peer *)p));
    dial_at(p, 0);
    CHECK(mesh_dials() == 1, "until the app calls PT_Connect");

    p = meshed_peer();
    stage_bytes(p, BYE, sizeof(BYE));
    pt_messaging_process_tcp_data(g_ctx, p);
    CHECK(p->state == PT_PEER_DISCONNECTED, "their goodbye ends the link");
    CHECK(mesh_dials() == 0, "and we do not dial straight back");
    memset(&incoming, 0, sizeof(incoming));
    g_ctx->discovery_listening = 1;
    CHECK(pt_handle_incoming_connection(g_ctx, p->ip_addr, &incoming) == p,
          "but take their call");
    g_ctx->discovery_listening = listening;
    pt_handle_peer_disconnect(g_ctx, p, PT_DISCONNECT_ERROR);
    CHECK(mesh_dials() == 1, "and after it, mesh them as before");

    p = meshed_peer();
    PT_Disconnect(pub, (PT_Peer *)p);
    pt_remove_peer(g_ctx, p);
    p = pt_alloc_peer(g_ctx);
    p->ip_addr = 0x0A000003UL;
    p->state = PT_PEER_DISCOVERED;
    CHECK(mesh_dials() == 1, "a peer lost and found again is meshed");

    PT_EnableAutoMesh(pub, 0);
    g_ctx->current_time = now;
    g_ctx->local_ip = local;
    reset_all_peers();
    g_ctx->platform_ops = saved;
}

/* PT_Init says no, and leaves no context behind. */
static void init_refuses(void)
{
    PT_Context *out = (PT_Context *)g_ctx;
    char longer[PT_NAME_MAX + 2];

    memset(longer, 'n', sizeof(longer) - 1);
    longer[sizeof(longer) - 1] = '\0';
    CHECK(PT_Init(NULL, "x") == PT_ERR_INVALID_ARG, "no place for a context");
    CHECK(PT_Init(&out, NULL) == PT_ERR_INVALID_ARG && !out, "no name");
    out = (PT_Context *)g_ctx;
    g_log_want = "Name too long";
    g_log_hits = 0;
    clog_set_network_sink(count_log, NULL);
    CHECK(PT_Init(&out, longer) == PT_ERR_INVALID_ARG && !out,
          "a name longer than a peer can hold");
    CHECK(PT_SetName((PT_Context *)g_ctx, longer) == PT_ERR_INVALID_ARG &&
          g_log_hits == 2, "and each refusal is logged");
    clog_set_network_sink(NULL, NULL);
}

/* A NULL context is ignored by every call that takes one. */
static void null_context(void)
{
    PT_Peer *peer = (PT_Peer *)&g_ctx->peers[0];

    PT_Shutdown(NULL);
    CHECK(PT_SetAppID(NULL, "x") == PT_ERR_INVALID_ARG, "PT_SetAppID");
    CHECK(PT_StartDiscovery(NULL) == PT_ERR_INVALID_ARG, "PT_StartDiscovery");
    PT_StopAnnouncing(NULL);
    CHECK(PT_Connect(NULL, peer) == PT_ERR_INVALID_ARG, "PT_Connect");
    PT_Disconnect(NULL, peer);
    PT_DisconnectAll(NULL);
    PT_RegisterMessage(NULL, MSG_TYPE, PT_FAST);
    PT_Poll(NULL);
}

static void null_context_callbacks(void)
{
    PT_OnPeerDiscovered(NULL, NULL, NULL);
    PT_OnPeerLost(NULL, NULL, NULL);
    PT_OnConnected(NULL, NULL, NULL);
    PT_OnDisconnected(NULL, NULL, NULL);
    PT_OnMessage(NULL, MSG_TYPE, NULL, NULL);
    PT_OnError(NULL, NULL, NULL);
    PT_EnableAutoMesh(NULL, 1);
    PT_StopDebugBroadcast(NULL);
    PT_DebugSend(NULL, "x", 1);
    CHECK(PT_StartDebugBroadcast(NULL, 0) == PT_ERR_INVALID_ARG &&
          PT_SetName(NULL, "x") == PT_ERR_INVALID_ARG,
          "setters say so");
    CHECK(PT_GetPeerCount(NULL) == 0 && !PT_GetPeer(NULL, 0) &&
          PT_GetPeerRank(NULL, NULL) == -1 &&
          PT_GetLocalAddress(NULL)[0] == '\0', "getters give nothing");
}

/* The list of peers, their details, and arguments refused. */
static void test_accessors(void)
{
    PT_Context *pub = (PT_Context *)g_ctx;
    PT_Peer_Internal *p, *q;
    char longer[PT_NAME_MAX + 2], name[PT_NAME_MAX + 1];
    unsigned long now_local;

    printf("[accessors]\n");
    null_context_callbacks();
    reset_all_peers();
    p = fresh_peer(PT_PEER_CONNECTED);
    q = &g_ctx->peers[2];
    q->in_use = 1;
    q->state = PT_PEER_DISCOVERED;
    CHECK(PT_GetPeer(pub, 0) == (PT_Peer *)p &&
          PT_GetPeer(pub, 1) == (PT_Peer *)q, "the peers, in turn");
    CHECK(!PT_GetPeer(pub, 2) && !PT_GetPeer(pub, -1), "and no others");
    CHECK(PT_GetPeerName(NULL)[0] == '\0' && PT_GetPeerAddress(NULL)[0] == '\0',
          "no peer, no name or address");
    CHECK(!PT_ShouldInitiate(pub, NULL) && !PT_ShouldInitiate(NULL, NULL),
          "nobody to dial");

    memset(longer, 'n', sizeof(longer) - 1);
    longer[sizeof(longer) - 1] = '\0';
    strcpy(name, g_ctx->name);
    CHECK(PT_SetName(pub, longer) == PT_ERR_INVALID_ARG &&
          PT_SetName(pub, NULL) == PT_ERR_INVALID_ARG &&
          strcmp(g_ctx->name, name) == 0, "a bad name changes nothing");

    p->ip_addr = htonl(0x0A0102FEUL);
    pt_format_ip(p->ip_addr, p->addr_str);
    CHECK(PT_GetPeerIP((PT_Peer *)p) == 0x0A0102FEUL &&
          strcmp(PT_GetPeerAddress((PT_Peer *)p), "10.1.2.254") == 0,
          "a peer's address as a number, first part highest");
    now_local = g_ctx->local_ip;
    g_ctx->local_ip = htonl(0xC0000207UL);
    p->in_use = q->in_use = 0;
    CHECK(PT_GetLocalIP(pub, NULL) == 0xC0000207UL &&
          strcmp(PT_GetLocalAddress(pub), "192.0.2.7") == 0, "and this one's");
    CHECK(PT_GetPeerIP(NULL) == 0, "no peer, no address");
    p->in_use = q->in_use = 1;
    g_ctx->local_ip = now_local;

    /* only links count towards a rank */
    p->ip_addr = 0x0A000005UL;
    q->ip_addr = 0x0A000001UL;
    g_ctx->local_ip = 0x0A000003UL;
    CHECK(PT_GetPeerRank(pub, NULL) == 0 &&
          PT_GetPeerRank(pub, (PT_Peer *)p) == 1 &&
          PT_GetPeerRank(pub, (PT_Peer *)q) == -1,
          "a peer not connected has no rank and takes none");
    q->in_use = 0;
    q->state = PT_PEER_CONNECTED;
    q->linked = 1;
    CHECK(PT_GetPeerRank(pub, NULL) == 0, "nor does a free slot");
    reset_all_peers();
}

/* The app's own pointer lives as long as the peer does. */
static void test_peer_data(void)
{
    static int mine;
    PT_Peer_Internal *p;
    PT_Peer *pub;

    printf("[peer_data]\n");
    reset_all_peers();
    p = pt_alloc_peer(g_ctx);
    pub = (PT_Peer *)p;
    CHECK(PT_GetPeerData(pub) == NULL && PT_GetPeerData(NULL) == NULL,
          "NULL for a new peer and for none");
    PT_SetPeerData(pub, &mine);
    PT_SetPeerData(NULL, &mine);
    p->state = PT_PEER_CONNECTED;
    p->linked = 1;
    pt_handle_peer_disconnect(g_ctx, p, PT_QUIT);
    CHECK(PT_GetPeerData(pub) == &mine, "it stays through a disconnect");
    pt_remove_peer(g_ctx, p);
    CHECK(pt_alloc_peer(g_ctx) == p && PT_GetPeerData(pub) == NULL,
          "and does not pass to the slot's next peer");
    reset_all_peers();
}

/* Calls the header rules out change nothing. */
static void test_refused_calls(void)
{
    PT_Context *pub = (PT_Context *)g_ctx;
    PT_PlatformOps *saved = install_mock_ops();
    PT_Peer_Internal *p;
    unsigned char goodbye = g_ctx->message_types[PT_MSG_TYPE_GOODBYE];
    unsigned char keepalive = g_ctx->message_types[PT_MSG_TYPE_KEEPALIVE];
    int listening = g_ctx->discovery_listening;

    printf("[refused_calls]\n");
    init_refuses();
    reset_all_peers();
    reset_recorders();
    null_context();

    g_ctx->discovery_listening = 1;
    CHECK(PT_SetAppID(pub, "late") == PT_ERR_INVALID_ARG &&
          strcmp(g_ctx->app_id, "late") != 0,
          "no new identity once discovery has started");
    g_ctx->discovery_listening = listening;

    p = fresh_peer(PT_PEER_DISCOVERED);
    p->held = 0;
    g_connect_calls = 0;
    CHECK(PT_Connect(pub, (PT_Peer *)p) == PT_OK && g_connect_calls == 0,
          "a dial under way is not made again");
    dial_at(p, 0);
    PT_Disconnect(pub, (PT_Peer *)p);
    PT_Disconnect(pub, NULL);
    CHECK(p->state == PT_PEER_DISCOVERED && !p->held && g_disconnected == 0,
          "PT_Disconnect without a link does nothing");
    p->in_use = 0;
    g_connect_calls = 0;
    CHECK(PT_Connect(pub, (PT_Peer *)p) == PT_ERR_INVALID_ARG &&
          g_connect_calls == 0, "a lost peer is not dialled");
    CHECK(PT_Connect(pub, NULL) == PT_ERR_INVALID_ARG, "nor is NULL");

    PT_RegisterMessage(pub, PT_MSG_TYPE_GOODBYE, PT_FAST);
    PT_RegisterMessage(pub, PT_MSG_TYPE_KEEPALIVE, PT_FAST);
    CHECK(g_ctx->message_types[PT_MSG_TYPE_GOODBYE] == goodbye &&
          g_ctx->message_types[PT_MSG_TYPE_KEEPALIVE] == keepalive,
          "reserved types are not registered");
    reset_all_peers();
    g_ctx->platform_ops = saved;
}

static void test_auto_mesh_fallback(void)
{
    PT_PlatformOps *saved;
    PT_PlatformPeer incoming;
    PT_Peer_Internal *p;
    unsigned long t;

    printf("[auto_mesh_fallback]\n");
    reset_all_peers();
    reset_recorders();
    saved = install_mock_ops();
    memset(&incoming, 0, sizeof(incoming));
    incoming.tcp_fd = 42;

    g_ctx->local_ip = 0x0A000002UL;
    p = fresh_peer(PT_PEER_DISCOVERED);
    p->ip_addr = 0x0A000001UL;                  /* lower: it should dial */
    dial_at(p, 0);
    g_ctx->peer_count = 1;
    g_ctx->auto_mesh = 1;
    for (t = 100; t < 100 + PT_MESH_FALLBACK; t += PT_MESH_RETRY_INTERVAL) {
        g_ctx->current_time = t;
        pt_mesh_dial_sweep(g_ctx);
    }
    CHECK(g_connect_calls == 0, "lower IP is given its turn first");
    g_ctx->current_time = t;
    pt_mesh_dial_sweep(g_ctx);
    CHECK(g_connect_calls == 1, "higher IP dials when nothing came");

    dial_at(p, 0);                       /* that failed too */
    p->state = PT_PEER_DISCONNECTED;
    g_ctx->current_time = t + PT_MESH_RETRY_INTERVAL;
    pt_mesh_dial_sweep(g_ctx);
    CHECK(g_connect_calls == 1, "and waits again before the next");
    g_ctx->auto_mesh = 0;

    /* the lower side, its own dial pending */
    g_ctx->local_ip = 0x0A000001UL;
    p = fresh_peer(PT_PEER_DISCOVERED);
    p->ip_addr = 0x0A000002UL;
    dial_at(p, 200);
    g_ctx->current_time = 200 + PT_DIAL_STUCK - 1;
    CHECK(incoming_from(p->ip_addr, &incoming) == NULL,
          "a young dial still wins the tie");
    g_ctx->current_time = 200 + PT_DIAL_STUCK;
    CHECK(incoming_from(p->ip_addr, &incoming) == p &&
          p->state == PT_PEER_CONNECTED && p->dial != PT_DIAL_PENDING,
          "a stuck dial gives way to theirs");

    g_ctx->platform_ops = saved;
    reset_all_peers();
}

/* His call answers what either side was still waiting to dial for. */
static void test_their_call_ends_the_wait(void)
{
    PT_PlatformOps *saved;
    PT_PlatformPeer incoming;
    PT_Peer_Internal *p;
    unsigned long t;

    printf("[their_call_ends_the_wait]\n");
    reset_all_peers();
    reset_recorders();
    saved = install_mock_ops();
    memset(&incoming, 0, sizeof(incoming));
    incoming.tcp_fd = 42;

    /* a dial PT_Connect holds back, their call, the link gone again */
    p = fresh_peer(PT_PEER_DISCOVERED);
    p->ip_addr = 0x0A000001UL;
    dial_at(p, 0);
    p->dial = PT_DIAL_WAITING;
    CHECK(incoming_from(p->ip_addr, &incoming) == p, "he calls");
    pt_handle_peer_disconnect(g_ctx, p, PT_DISCONNECT_ERROR);
    CHECK(p->dial != PT_DIAL_WAITING, "the held dial is not made afterwards");

    /* the higher address, part way through giving him his turn */
    g_ctx->local_ip = 0x0A000002UL;
    g_ctx->peer_count = 1;
    g_ctx->auto_mesh = 1;
    g_ctx->mesh_dial_timer = 0;
    p->dial = PT_DIAL_IDLE;
    p->state = PT_PEER_DISCOVERED;
    g_ctx->current_time = 100;
    pt_mesh_dial_sweep(g_ctx);
    CHECK(incoming_from(p->ip_addr, &incoming) == p, "he calls");
    t = 100 + PT_MESH_FALLBACK;
    g_ctx->current_time = t;
    pt_handle_peer_disconnect(g_ctx, p, PT_DISCONNECT_ERROR);
    pt_mesh_dial_sweep(g_ctx);
    CHECK(g_connect_calls == 0, "when it drops his turn is whole again");

    g_ctx->auto_mesh = 0;
    g_ctx->platform_ops = saved;
    reset_all_peers();
}

/* ------------------------------------------------------------------ */
/* TCP frame parsing / reassembly (pt_messaging_process_tcp_data)       */
/*                                                                      */
/* Pure buffer-in -> callback-out logic, the core of the wire protocol. */
/* Each test stages raw bytes exactly as a backend would and asserts    */
/* the parser's observable effects (callbacks + how much it consumed).  */
/* ------------------------------------------------------------------ */

static void test_frame_single(void)
{
    PT_Peer_Internal *p = fresh_peer(PT_PEER_CONNECTED);
    printf("[frame_single]\n");
    stage_bytes(p, MSG_HI, sizeof(MSG_HI));
    reset_recorders();

    pt_messaging_process_tcp_data(g_ctx, p);

    CHECK(g_messages == 1 && g_last_type == MSG_TYPE,
          "single frame delivered once, with its type");
    CHECK(g_last_msg_len == 2 && memcmp(g_last_msg, "hi", 2) == 0,
          "payload intact");
    CHECK(p->tcp_recv_len == 0, "buffer fully consumed");
}

/* A frame split across two reads must not be delivered until complete,
   and the partial bytes must survive in the buffer for the next read. */
static void test_frame_partial_then_rest(void)
{
    PT_Peer_Internal *p = fresh_peer(PT_PEER_CONNECTED);
    printf("[frame_partial_then_rest]\n");
    reset_recorders();

    /* Header only (declares 2-byte payload, none present yet). */
    stage_bytes(p, MSG_HI, PT_TCP_HEADER_SIZE);
    pt_messaging_process_tcp_data(g_ctx, p);
    CHECK(g_messages == 0, "incomplete frame not delivered");
    CHECK(p->tcp_recv_len == PT_TCP_HEADER_SIZE, "partial bytes retained");

    /* The rest arrives. */
    stage_bytes(p, MSG_HI + PT_TCP_HEADER_SIZE,
                sizeof(MSG_HI) - PT_TCP_HEADER_SIZE);
    pt_messaging_process_tcp_data(g_ctx, p);
    CHECK(g_messages == 1, "frame delivered once complete");
    CHECK(g_last_msg_len == 2 && memcmp(g_last_msg, "hi", 2) == 0,
          "reassembled payload intact");
    CHECK(p->tcp_recv_len == 0, "buffer drained");
}

/* Two frames concatenated in one read: the while-loop must dispatch both. */
static void test_frame_two_back_to_back(void)
{
    PT_Peer_Internal *p = fresh_peer(PT_PEER_CONNECTED);
    printf("[frame_two_back_to_back]\n");
    stage_bytes(p, MSG_HI, sizeof(MSG_HI));
    stage_bytes(p, MSG_HI, sizeof(MSG_HI));
    reset_recorders();

    pt_messaging_process_tcp_data(g_ctx, p);

    CHECK(g_messages == 2, "both frames delivered");
    CHECK(p->tcp_recv_len == 0, "buffer fully consumed");
}

/* Frames of every length, read at once: each is delivered whole, and on a
   4-byte boundary, which a 68000 needs of whatever the game lays over it. */
static int g_batch_ok;

static void on_msg_batch(PT_Peer *peer, unsigned char type,
                         const void *data, size_t len, void *ud)
{
    const unsigned char *d = (const unsigned char *)data;
    size_t i;

    on_msg(peer, type, data, len, ud);
    if (((size_t)data & 3) != 0 || len != (size_t)g_messages) g_batch_ok = 0;
    for (i = 0; i < len; i++) {
        if (d[i] != (unsigned char)(len * 16 + i)) g_batch_ok = 0;
    }
}

static void test_frame_batch(void)
{
    PT_Peer_Internal *p = fresh_peer(PT_PEER_CONNECTED);
    unsigned char frame[4 + 9];
    size_t len, i;

    printf("[frame_batch]\n");
    reset_recorders();
    for (len = 1; len <= 9; len++) {
        frame[0] = 0;
        frame[1] = (unsigned char)len;
        frame[2] = MSG_TYPE;
        frame[3] = 0;
        for (i = 0; i < len; i++) frame[4 + i] = (unsigned char)(len * 16 + i);
        stage_bytes(p, frame, 4 + len);
    }
    stage_bytes(p, MSG_HI, 3);              /* and the start of one more */
    g_batch_ok = 1;
    PT_OnMessage((PT_Context *)g_ctx, MSG_TYPE, on_msg_batch, NULL);
    pt_messaging_process_tcp_data(g_ctx, p);
    PT_OnMessage((PT_Context *)g_ctx, MSG_TYPE, on_msg, NULL);
    CHECK(g_messages == 9, "nine frames from one read, nine messages");
    CHECK(g_batch_ok, "each in order, intact and aligned");
    CHECK(p->tcp_recv_len == 3 && memcmp(p->tcp_recv_buf, MSG_HI, 3) == 0,
          "the unfinished one is kept, at the front");
}

/* Rule: messages of any lengths, however the reads cut them, arrive in
   order, whole and on a 4-byte boundary.  From fixed seeds. */
static unsigned rnd(unsigned long *state, unsigned below);
static int g_cuts_ok;

static void on_msg_cuts(PT_Peer *peer, unsigned char type,
                        const void *data, size_t len, void *ud)
{
    const unsigned char *d = (const unsigned char *)data;
    size_t i;

    (void)peer; (void)type; (void)ud;
    g_messages++;
    if (((size_t)data & 3) != 0) g_cuts_ok = 0;
    for (i = 0; i < len; i++) {
        if (d[i] != (unsigned char)(g_messages + i)) g_cuts_ok = 0;
    }
}

static size_t cut_stream(unsigned char *s, unsigned long *r, int frames)
{
    size_t n = 0, i, len;
    int f;

    for (f = 1; f <= frames; f++) {
        len = rnd(r, 30);
        s[n] = 0;
        s[n + 1] = (unsigned char)len;
        s[n + 2] = MSG_TYPE;
        s[n + 3] = 0;
        for (i = 0; i < len; i++) s[n + 4 + i] = (unsigned char)((size_t)f + i);
        n += 4 + len;
    }
    return n;
}

static void test_frames_in_any_reads(void)
{
    static unsigned char stream[34 * 20];
    unsigned long seed;

    printf("[frames_in_any_reads]\n");
    PT_OnMessage((PT_Context *)g_ctx, MSG_TYPE, on_msg_cuts, NULL);
    for (seed = 1; seed <= 200; seed++) {
        unsigned long r = seed;
        PT_Peer_Internal *p = fresh_peer(PT_PEER_CONNECTED);
        int frames = 2 + (int)rnd(&r, 18);
        size_t total = cut_stream(stream, &r, frames), at = 0, some;

        g_messages = 0;
        g_cuts_ok = 1;
        while (at < total) {
            some = 1 + rnd(&r, 90);
            if (some > total - at) some = total - at;
            stage_bytes(p, stream + at, some);
            at += some;
            pt_messaging_process_tcp_data(g_ctx, p);
        }
        if (!g_cuts_ok || g_messages != frames || p->tcp_recv_len != 0) {
            printf("  seed %lu: %d messages of %d, %lu left\n", seed,
                   g_messages, frames, (unsigned long)p->tcp_recv_len);
            break;
        }
    }
    CHECK(seed > 200, "in order, whole and aligned, however they are cut");
    PT_OnMessage((PT_Context *)g_ctx, MSG_TYPE, on_msg, NULL);
}

/* A frame in two pieces is two sends, and MacTCP takes the second only when
   the first is done: a queue with nothing in it starts again at its front. */
static void test_empty_queue_starts_at_front(void)
{
    PT_PlatformOps *saved = install_mock_ops();
    PT_Peer_Internal *p = fresh_peer(PT_PEER_CONNECTED);
    static const unsigned char body[100];
    size_t i, n;
    int whole = 1;

    printf("[empty_queue_starts_at_front]\n");
    reset_recorders();
    p->txq_head = p->txq_len = 0;
    n = p->txq_size / sizeof(body) + 2;     /* past the end of the ring */
    for (i = 0; i < n; i++) {
        int before = g_tcp_sends;

        TAKEN(PT_Send((PT_Context *)g_ctx, (PT_Peer *)p, MSG_TYPE, body,
                   sizeof(body)));
        if (g_tcp_sends != before + 1 ||
            g_tcp_last_frame_len != sizeof(body) + PT_TCP_HEADER_SIZE) {
            whole = 0;
        }
    }
    CHECK(whole, "every message handed over in one piece");
    g_ctx->platform_ops = saved;
}

/* What the transport would not take, the next poll offers again: with no
   further send, and after a poll that found it still full. */
static void test_poll_sends_what_is_queued(void)
{
    PT_PlatformOps *saved = install_mock_ops();
    PT_Context *pub = (PT_Context *)g_ctx;
    PT_Peer_Internal *p = fresh_peer(PT_PEER_CONNECTED);

    printf("[poll_sends_what_is_queued]\n");
    reset_recorders();
    p->txq_head = p->txq_len = 0;
    p->last_seen = p->last_tcp_activity = p->last_tcp_send = pt_platform_time();
    g_tcp_window = 0;
    TAKEN(PT_Send(pub, (PT_Peer *)p, MSG_TYPE, "x", 1));
    PT_Poll(pub);
    CHECK(p->txq_len == 1 + PT_TCP_HEADER_SIZE, "a full link: still queued");
    g_tcp_window = -1;
    PT_Poll(pub);
    CHECK(p->txq_len == 0, "room again: the poll sends it");
    g_ctx->platform_ops = saved;
    reset_all_peers();
}

/* A keepalive (type 254, zero payload) has no callback and must be
   consumed silently -- and consuming exactly 4 bytes is what lets the
   real frame right behind it still parse. */
static void test_frame_keepalive_consumed(void)
{
    static const unsigned char KA[4] =
        { 0x00, 0x00, PT_MSG_TYPE_KEEPALIVE, 0x00 };
    PT_Peer_Internal *p = fresh_peer(PT_PEER_CONNECTED);
    printf("[frame_keepalive_consumed]\n");
    stage_bytes(p, KA, sizeof(KA));
    stage_bytes(p, MSG_HI, sizeof(MSG_HI));
    reset_recorders();

    pt_messaging_process_tcp_data(g_ctx, p);

    CHECK(g_messages == 1, "keepalive fired no callback; only real msg did");
    CHECK(g_last_msg_len == 2 && memcmp(g_last_msg, "hi", 2) == 0,
          "trailing frame parsed after keepalive consumed");
    CHECK(p->tcp_recv_len == 0, "buffer fully consumed");
}

/* Two-chunk reassembly: stride comes from chunk 0's payload length, the
   final size is (total-1)*stride + last_chunk.  One message callback with
   the concatenated payload. */
static void test_chunked_reassembly(void)
{
    /* chunk 0: len=4 type=10 flags=CHUNK seq=0 total=2 "AAAA" */
    static const unsigned char C0[12] = {
        0x00, 0x04, MSG_TYPE, PT_CHUNK_FLAG, 0x00, 0x00, 0x00, 0x02,
        'A', 'A', 'A', 'A' };
    /* chunk 1: len=2 type=10 flags=CHUNK seq=1 total=2 "BB" */
    static const unsigned char C1[10] = {
        0x00, 0x02, MSG_TYPE, PT_CHUNK_FLAG, 0x00, 0x01, 0x00, 0x02,
        'B', 'B' };
    PT_Peer_Internal *p = fresh_peer(PT_PEER_CONNECTED);
    printf("[chunked_reassembly]\n");
    stage_bytes(p, C0, sizeof(C0));
    stage_bytes(p, C1, sizeof(C1));
    reset_recorders();

    pt_messaging_process_tcp_data(g_ctx, p);

    CHECK(g_messages == 1 && g_last_type == MSG_TYPE,
          "reassembled message delivered once, with its type");
    CHECK(g_last_msg_len == 6, "total length = stride*(N-1)+last");
    CHECK(memcmp(g_last_msg, "AAAABB", 6) == 0, "chunks concatenated in order");
    CHECK(p->reassembly_total == 0, "reassembly state cleared after delivery");
}

/* Stage one chunk frame (8-byte header + payload) for MSG_TYPE. */
static void stage_chunk(PT_Peer_Internal *p, unsigned seq, unsigned total,
                        const char *payload)
{
    unsigned char hdr[8];
    size_t n = strlen(payload);
    hdr[0] = 0x00; hdr[1] = (unsigned char)n;
    hdr[2] = MSG_TYPE; hdr[3] = PT_CHUNK_FLAG;
    hdr[4] = 0x00; hdr[5] = (unsigned char)seq;
    hdr[6] = 0x00; hdr[7] = (unsigned char)total;
    stage_bytes(p, hdr, sizeof(hdr));
    stage_bytes(p, (const unsigned char *)payload, n);
}

/* Message of 4 chunks with a short last chunk: the final length is
   (total-1)*stride + last, and every middle chunk must be accepted. */
static void test_chunked_many(void)
{
    PT_Peer_Internal *p = fresh_peer(PT_PEER_CONNECTED);
    printf("[chunked_many]\n");
    stage_chunk(p, 0, 4, "AAA");
    stage_chunk(p, 1, 4, "BBB");
    stage_chunk(p, 2, 4, "CCC");
    stage_chunk(p, 3, 4, "DD");
    reset_recorders();
    pt_messaging_process_tcp_data(g_ctx, p);
    CHECK(g_messages == 1, "4-chunk message delivered once");
    CHECK(g_last_msg_len == 11 &&
          memcmp(g_last_msg, "AAABBBCCCDD", 11) == 0,
          "4 chunks concatenated, short tail");
    CHECK(g_errors == 0 && p->reassembly_total == 0, "clean, state cleared");
}

/* Last chunk exactly one stride long (message length is a multiple of
   the stride) must be accepted, not mistaken for an oversize chunk. */
static void test_chunk_last_full_stride(void)
{
    PT_Peer_Internal *p = fresh_peer(PT_PEER_CONNECTED);
    printf("[chunk_last_full_stride]\n");
    stage_chunk(p, 0, 3, "AA");
    stage_chunk(p, 1, 3, "BB");
    stage_chunk(p, 2, 3, "CC");
    reset_recorders();
    pt_messaging_process_tcp_data(g_ctx, p);
    CHECK(g_messages == 1, "full-stride last chunk: message delivered");
    CHECK(g_last_msg_len == 6 && memcmp(g_last_msg, "AABBCC", 6) == 0,
          "full-stride last chunk: payload intact");
}

/* A degenerate single-chunk "chunked" message (total == 1) completes on
   its first chunk. */
static void test_chunk_total_one(void)
{
    PT_Peer_Internal *p = fresh_peer(PT_PEER_CONNECTED);
    printf("[chunk_total_one]\n");
    stage_chunk(p, 0, 1, "Z");
    reset_recorders();
    pt_messaging_process_tcp_data(g_ctx, p);
    CHECK(g_messages == 1, "total=1: delivered");
    CHECK(g_last_msg_len == 1 && g_last_msg[0] == 'Z', "total=1: payload");
    CHECK(p->reassembly_total == 0, "total=1: state cleared");
}

/* A stranger whose first frame is no frame of ours was never connected. */
static void (*g_then)(PT_Context_Internal *ctx, PT_Peer *peer);

static void then_disconnect(PT_Context_Internal *ctx, PT_Peer *peer)
{
    PT_Disconnect((PT_Context *)ctx, peer);
}

static void found_then(PT_Peer *peer, void *ud)
{
    (void)ud;
    g_discovered++;
    rec_order('F');
    if (g_then) g_then(g_ctx, peer);
}

static void lost_noted(PT_Peer *peer, void *ud)
{
    on_lost(peer, ud);
    rec_order('L');
}

/* A machine we have not heard calls us, and has said nothing yet. */
static PT_Peer_Internal *unheard_caller(void)
{
    PT_PlatformPeer incoming;

    reset_all_peers();
    reset_recorders();
    memset(&incoming, 0, sizeof(incoming));
    incoming.tcp_fd = 42;
    return incoming_from(0x0A000009UL, &incoming);
}

static void its_first_frame(PT_Peer_Internal *p, const unsigned char *frame,
                            size_t len)
{
    stage_bytes(p, frame, len);
    pt_messaging_process_tcp_data(g_ctx, p);
}

static void test_found_before_connected(void)
{
    static const unsigned char HELLO[PT_TCP_HEADER_SIZE + PT_NAME_MAX + 1] = {
        0, PT_NAME_MAX + 1, PT_MSG_TYPE_KEEPALIVE, 0, 'B', 'o', 'b' };
    static const unsigned char TEXT[PT_TCP_HEADER_SIZE + 1] = {
        0, 1, MSG_TYPE, 0, 'x' };
    PT_PlatformOps *saved = install_mock_ops();
    PT_Context *pub = (PT_Context *)g_ctx;
    unsigned char pkt[64];
    size_t len = build_discovery(pkt, PT_WIRE_VERSION,
                                 PT_DISCOVERY_FLAG_ANNOUNCE, "Bob");
    PT_Peer_Internal *p;

    printf("[found_before_connected]\n");
    PT_OnPeerDiscovered(pub, found_then, NULL);
    PT_OnPeerLost(pub, lost_noted, NULL);

    p = unheard_caller();
    its_first_frame(p, HELLO, sizeof(HELLO));
    CHECK(!strcmp(g_order, "FC"), "a caller not heard is found, then there");
    heard(pkt, len, p->ip_addr);
    CHECK(g_discovered == 1, "and hearing him is no second find");

    p = unheard_caller();
    its_first_frame(p, TEXT, sizeof(TEXT));
    CHECK(!strcmp(g_order, "FCM"), "also one whose first frame is no hello");

    p = unheard_caller();
    heard(pkt, len, p->ip_addr);
    its_first_frame(p, HELLO, sizeof(HELLO));
    CHECK(!strcmp(g_order, "FC"), "heard before his hello: found once");

    p = unheard_caller();
    heard(pkt, len, p->ip_addr);
    pt_remove_peer(g_ctx, p);
    CHECK(g_lost == g_discovered, "gone before it: lost only if found");

    p = unheard_caller();
    pt_remove_peer(g_ctx, p);
    CHECK(g_discovered == 0 && g_lost == 0, "a silent one is neither");

    p = unheard_caller();
    g_then = then_disconnect;
    its_first_frame(p, HELLO, sizeof(HELLO));
    CHECK(!strcmp(g_order, "F") && p->state == PT_PEER_DISCONNECTED,
          "disconnected when found: no link is told of");
    g_then = NULL;
    pt_remove_peer(g_ctx, p);
    CHECK(!strcmp(g_order, "FL"), "and he is lost as any other");

    PT_OnPeerDiscovered(pub, on_disc_found, NULL);
    PT_OnPeerLost(pub, on_lost, NULL);
    g_ctx->platform_ops = saved;
    reset_all_peers();
}

static void test_stranger_largest_first_frame(void)
{
    static const unsigned char HDR[PT_TCP_HEADER_SIZE] = {
        PT_MAX_MESSAGE_SIZE >> 8, PT_MAX_MESSAGE_SIZE & 0xFF, MSG_TYPE, 0 };
    static const unsigned char body[PT_MAX_MESSAGE_SIZE];
    PT_PlatformOps *saved = install_mock_ops();
    PT_PlatformPeer incoming;
    PT_Peer_Internal *p;
    printf("[stranger_largest_first_frame]\n");

    reset_all_peers();
    memset(&incoming, 0, sizeof(incoming));
    p = incoming_from(0x0A000063UL, &incoming);
    stage_bytes(p, HDR, sizeof(HDR));
    stage_bytes(p, body, sizeof(body));
    reset_recorders();

    pt_messaging_process_tcp_data(g_ctx, p);

    CHECK(g_connected == 1 && g_messages == 1 && g_errors == 0 &&
          p->state == PT_PEER_CONNECTED, "the largest message is taken");
    g_ctx->platform_ops = saved;
    reset_all_peers();
}

static void test_stranger_oversize_first_frame(void)
{
    static const unsigned char HDR[PT_TCP_HEADER_SIZE] = {
        0x13, 0x88, MSG_TYPE, 0 };          /* 5000 bytes */
    static const unsigned char body[5000];
    PT_PlatformOps *saved = install_mock_ops();
    PT_PlatformPeer incoming;
    PT_Peer_Internal *p;
    printf("[stranger_oversize_first_frame]\n");

    reset_all_peers();
    memset(&incoming, 0, sizeof(incoming));
    p = incoming_from(0x0A000063UL, &incoming);
    stage_bytes(p, HDR, sizeof(HDR));
    stage_bytes(p, body, sizeof(body));
    reset_recorders();

    pt_messaging_process_tcp_data(g_ctx, p);

    CHECK(g_connected == 0 && g_disconnected == 0,
          "the application is told of no link");
    CHECK(g_errors == 1, "but of the frame");
    CHECK(p->state != PT_PEER_CONNECTED, "and the link is closed");
    g_ctx->platform_ops = saved;
}

/* A chunk whose offset+payload exceeds the reassembly buffer must fire
   PT_ERR_TOO_LONG and drop that message only -- never overrun the buffer,
   and never drop the link (the app would redial and be sent it again). */
static void test_chunk_oversize_rejected(void)
{
    static const unsigned char C0[12] = {
        0x00, 0x04, MSG_TYPE, PT_CHUNK_FLAG, 0x00, 0x00, 0x00, 0x02,
        'A', 'A', 'A', 'A' };
    static const unsigned char C1[12] = {
        0x00, 0x04, MSG_TYPE, PT_CHUNK_FLAG, 0x00, 0x01, 0x00, 0x02,
        'B', 'B', 'B', 'B' };
    PT_Peer_Internal *p = fresh_peer(PT_PEER_CONNECTED);
    size_t saved_size = p->reassembly_buf_size;
    printf("[chunk_oversize_rejected]\n");

    /* Shrink the bound so chunk 1 (offset = stride 4) overflows. */
    p->reassembly_buf_size = 4;
    stage_bytes(p, C0, sizeof(C0));
    stage_bytes(p, C1, sizeof(C1));
    reset_recorders();

    pt_messaging_process_tcp_data(g_ctx, p);

    CHECK(g_errors == 1, "oversize chunk fired one error");
    CHECK(g_last_error == PT_ERR_TOO_LONG, "error code is TOO_LONG");
    CHECK(g_messages == 0, "no message delivered");
    CHECK(p->reassembly_total == 0, "reassembly aborted");
    CHECK(p->state == PT_PEER_CONNECTED, "link kept");

    p->reassembly_buf_size = saved_size;
    stage_bytes(p, MSG_HI, sizeof(MSG_HI));
    pt_messaging_process_tcp_data(g_ctx, p);
    CHECK(g_messages == 1, "the next message still arrives");
}

/* One size limit for every peer: what PT_Send takes, any peer can receive. */
static void test_message_size_limit(void)
{
    static unsigned char big[PT_MAX_MESSAGE_SIZE + 1];
    PT_Peer_Internal *p;
    PT_PlatformOps *saved;
    int i;

    printf("[message_size_limit]\n");
    saved = install_mock_ops();
    reset_all_peers();
    p = fresh_peer(PT_PEER_CONNECTED);
    g_ctx->peer_count = 1;
    g_ctx->message_types[MSG_TYPE] = PT_RELIABLE;
    reset_recorders();

    CHECK(PT_Send((PT_Context *)g_ctx, (PT_Peer *)p, MSG_TYPE, big,
                  PT_MAX_MESSAGE_SIZE + 1) == PT_ERR_TOO_LONG,
          "one byte too many is refused");
    CHECK(g_tcp_sends == 0 && p->txq_len == 0, "nothing queued");
    CHECK(PT_Send((PT_Context *)g_ctx, (PT_Peer *)p, MSG_TYPE, big,
                  PT_MAX_MESSAGE_SIZE) == PT_OK, "the limit itself is sent");
    for (i = 0; i < g_ctx->max_peers; i++)
        if (g_ctx->peers[i].reassembly_buf_size != PT_MAX_MESSAGE_SIZE) break;
    CHECK(i == g_ctx->max_peers, "every peer can take exactly that");
    CHECK(p->state == PT_PEER_CONNECTED, "link unaffected");

    g_ctx->platform_ops = saved;
    reset_all_peers();
}

/* A plain frame over the limit is refused even where the receive buffer
   would hold it, as on a Mac whose buffer would not. */
static void test_incoming_size_limit(void)
{
    static unsigned char frame[PT_TCP_HEADER_SIZE + PT_MAX_MESSAGE_SIZE + 1];
    PT_Peer_Internal *p;
    size_t over;

    printf("[incoming_size_limit]\n");
    for (over = 0; over < 2; over++) {
        size_t n = PT_MAX_MESSAGE_SIZE + over;
        reset_all_peers();
        p = fresh_peer(PT_PEER_CONNECTED);
        g_ctx->peer_count = 1;
        reset_recorders();
        frame[0] = (unsigned char)(n >> 8);
        frame[1] = (unsigned char)(n & 0xFF);
        frame[2] = MSG_TYPE;
        stage_bytes(p, frame, PT_TCP_HEADER_SIZE + n);
        CHECK(p->tcp_recv_size > PT_TCP_HEADER_SIZE + n, "it would fit");
        pt_messaging_process_tcp_data(g_ctx, p);
        if (!over) {
            CHECK(g_messages == 1 && p->state == PT_PEER_CONNECTED,
                  "4096 bytes are delivered");
        } else {
            CHECK(g_messages == 0 && g_last_error == PT_ERR_TOO_LONG &&
                  p->state == PT_PEER_DISCONNECTED,
                  "4097 bytes are refused and the link dropped");
        }
    }
    reset_all_peers();
}

static void test_fast_size_limit(void)
{
    static unsigned char big[PT_MAX_FAST_SIZE + 1];
    PT_Peer_Internal *p;
    PT_PlatformOps *saved;

    printf("[fast_size_limit]\n");
    saved = install_mock_ops();
    reset_all_peers();
    p = fresh_peer(PT_PEER_CONNECTED);
    g_ctx->message_types[MSG_TYPE] = PT_FAST;

    CHECK(PT_Send((PT_Context *)g_ctx, (PT_Peer *)p, MSG_TYPE, big,
                  PT_MAX_FAST_SIZE + 1) == PT_ERR_TOO_LONG,
          "fast: one byte too many is refused");
    CHECK(PT_Send((PT_Context *)g_ctx, (PT_Peer *)p, MSG_TYPE, big,
                  PT_MAX_FAST_SIZE) == PT_OK, "fast: the limit itself is sent");

    g_ctx->message_types[MSG_TYPE] = PT_RELIABLE;
    g_ctx->platform_ops = saved;
    reset_all_peers();
}

/* To everybody is a PT_Send to each: a peer who cannot take it is told, and
   holds up nobody */
static void test_send_to_each(void)
{
    PT_Context *pub = (PT_Context *)g_ctx;
    PT_Peer_Internal *p, *q;
    PT_PlatformOps *saved = install_mock_ops();

    printf("[send_to_each]\n");
    reset_all_peers();
    reset_recorders();
    g_ctx->message_types[MSG_TYPE] = PT_RELIABLE;
    p = fresh_peer(PT_PEER_CONNECTED);
    q = &g_ctx->peers[1];
    q->in_use = 1;
    q->state = PT_PEER_CONNECTED;
    q->linked = 1;
    g_ctx->peer_top = 2;
    g_tcp_send_fail = 1;
    CHECK(PT_Send(pub, (PT_Peer *)p, MSG_TYPE, "hi", 2) == PT_ERR_SEND_FAILED &&
          p->in_use, "a send that fails is said, and the peer still listed");
    g_tcp_send_fail = 0;

    reset_all_peers();
    p = fresh_peer(PT_PEER_CONNECTED);
    q->in_use = 1;
    q->state = PT_PEER_CONNECTED;
    q->linked = 1;
    g_ctx->peer_top = 2;
    q->txq_len = q->txq_size;
    g_tcp_window = 0;
    CHECK(PT_Send(pub, (PT_Peer *)p, MSG_TYPE, "hi", 2) == PT_OK &&
          PT_Send(pub, (PT_Peer *)q, MSG_TYPE, "hi", 2) ==
          PT_ERR_QUEUE_FULL && p->txq_len > 0 && !q->tx_failed,
          "one full: the other is given it, and he is told");
    g_tcp_window = -1;
    p->txq_len = q->txq_len = 0;

    g_ctx->message_types[MSG_TYPE] = PT_FAST;
    g_ctx->current_time = 1000;
    p->last_fast = q->last_fast = 0;
    CHECK(PT_Send(pub, (PT_Peer *)p, MSG_TYPE, "hi", 2) == PT_OK &&
          g_udp_last_len == PT_UDP_HEADER_SIZE + 2 &&
          memcmp(g_udp_last + PT_UDP_HEADER_SIZE, "hi", 2) == 0,
          "the datagram is what was given");
    CHECK(p->last_fast == 1000 && q->last_fast == 0, "sent to the one named");

    g_ctx->message_types[MSG_TYPE] = PT_RELIABLE;
    g_ctx->platform_ops = saved;
    reset_all_peers();
}

/* Chunk reassembly must accept only the next expected chunk of the SAME
   message.  A forged total in a later chunk, or a duplicated chunk, used to
   deliver a message with a bad length or a hole; now it must be dropped and
   the reassembly reset. */
static void feed_bytes(PT_Peer_Internal *p, const unsigned char *b, size_t n)
{
    stage_bytes(p, b, n);
    pt_messaging_process_tcp_data(g_ctx, p);
}

/* A chunk may arrive a few bytes at a time, and a frame the receive buffer
   cannot hold ends the link rather than stalling it. */
static void test_frame_bounds(void)
{
    static const unsigned char CHUNK[12] = {
        0x00, 0x04, MSG_TYPE, PT_CHUNK_FLAG, 0x00, 0x00, 0x00, 0x01,
        'A', 'B', 'C', 'D' };
    static const unsigned char HUGE_FRAME[4] = { 0x00, 0x64, MSG_TYPE, 0 };
    static const unsigned char HUGE_CHUNK[8] = {
        0x00, 0x64, MSG_TYPE, PT_CHUNK_FLAG, 0x00, 0x00, 0x00, 0x01 };
    PT_Peer_Internal *p = fresh_peer(PT_PEER_CONNECTED);
    size_t i, size;

    printf("[frame_bounds]\n");
    reset_recorders();
    p->tcp_recv_len = 0;
    memset(p->tcp_recv_buf + 4, 0xFF, 8);  /* what a hasty parser would read */
    for (i = 0; i + 1 < sizeof(CHUNK); i++) {
        feed_bytes(p, CHUNK + i, 1);
    }
    CHECK(g_messages == 0 && p->tcp_recv_len == sizeof(CHUNK) - 1,
          "part of a chunk is kept, not read");
    feed_bytes(p, CHUNK + i, 1);
    CHECK(g_messages == 1 && g_errors == 0 && p->tcp_recv_len == 0,
          "delivered when complete");

    size = p->tcp_recv_size;
    p->tcp_recv_size = 64;          /* smaller than the 100 bytes declared */
    feed_bytes(p, HUGE_FRAME, sizeof(HUGE_FRAME));
    CHECK(p->state == PT_PEER_DISCONNECTED && g_errors == 1,
          "a frame too large ends the link");
    p = fresh_peer(PT_PEER_CONNECTED);
    reset_recorders();
    feed_bytes(p, HUGE_CHUNK, sizeof(HUGE_CHUNK));
    CHECK(p->state == PT_PEER_DISCONNECTED && g_errors == 1,
          "a chunk too large too");
    p->tcp_recv_size = size;
    reset_all_peers();
}

/* What a send is refused for, and a queue that a peer has stopped reading. */
static void test_send_refused(void)
{
    static unsigned char big[PT_MAX_MESSAGE_SIZE];
    PT_Context *pub = (PT_Context *)g_ctx;
    PT_PlatformOps *saved = install_mock_ops();
    PT_Peer_Internal *p;
    PT_Status st = PT_OK;
    size_t queued;
    int i;

    printf("[send_refused]\n");
    reset_all_peers();
    g_ctx->message_types[MSG_TYPE] = PT_RELIABLE;
    p = fresh_peer(PT_PEER_DISCOVERED);
    reset_recorders();
    CHECK(PT_Send(pub, (PT_Peer *)p, MSG_TYPE, "x", 1) ==
          PT_ERR_NOT_CONNECTED && g_tcp_sends == 0 && p->txq_len == 0,
          "nothing is sent without a link");
    CHECK(PT_Send(pub, NULL, MSG_TYPE, "x", 1) == PT_ERR_INVALID_ARG &&
          PT_Send(NULL, (PT_Peer *)p, MSG_TYPE, "x", 1) ==
          PT_ERR_INVALID_ARG,
          "no context, no peer");

    p = fresh_peer(PT_PEER_CONNECTED);
    g_tcp_window = 0;               /* the peer reads nothing */
    CHECK(PT_Send(pub, (PT_Peer *)p, MSG_TYPE, "x", 1) == PT_OK, "queued");
    queued = p->txq_len;
    pt_messaging_send_keepalive(g_ctx, p);
    CHECK(p->txq_len == queued, "no keepalive behind queued data");
    for (i = 0; i < 10000 && st == PT_OK; i++) {
        st = PT_Send(pub, (PT_Peer *)p, MSG_TYPE, big, 512);
    }
    CHECK(st == PT_ERR_QUEUE_FULL && !p->tx_failed &&
          p->txq_len <= p->txq_size, "a full queue: try later");
    queued = p->txq_len;
    CHECK(PT_Send(pub, (PT_Peer *)p, MSG_TYPE, big, 512) ==
          PT_ERR_QUEUE_FULL && p->txq_len == queued, "nothing of it is queued");
    g_tcp_window = -1;
    CHECK(PT_Send(pub, (PT_Peer *)p, MSG_TYPE, big, 512) == PT_OK &&
          p->txq_len == 0, "and taken once the peer reads again");

    g_tcp_window = 0;
    p->tx_failed = 1;
    g_tcp_sends = 0;
    CHECK(PT_Send(pub, (PT_Peer *)p, MSG_TYPE, "x", 1) ==
          PT_ERR_SEND_FAILED && g_tcp_sends == 0, "a broken link stays so");
    g_tcp_window = -1;

    g_ctx->platform_ops = saved;
    reset_all_peers();
}

static void test_chunk_forged_total(void)
{
    static const unsigned char C0[12] = {
        0x00, 0x04, MSG_TYPE, PT_CHUNK_FLAG, 0x00, 0x00, 0x00, 0x02,
        'A', 'A', 'A', 'A' };
    /* seq=1 but total forged to 60000.  A full chunk, so that only the
       total is wrong. */
    static const unsigned char C1[12] = {
        0x00, 0x04, MSG_TYPE, PT_CHUNK_FLAG, 0x00, 0x01, 0xEA, 0x60,
        'B', 'B', 'B', 'B' };
    PT_Peer_Internal *p = fresh_peer(PT_PEER_CONNECTED);
    printf("[chunk_forged_total]\n");
    reset_recorders();
    feed_bytes(p, C0, sizeof(C0));
    feed_bytes(p, C1, sizeof(C1));
    CHECK(g_messages == 0, "chunk with changed total not delivered");
    CHECK(p->reassembly_total == 0, "reassembly reset on total mismatch");
}

static void test_chunk_duplicate(void)
{
    static const unsigned char C0[10] = {
        0x00, 0x02, MSG_TYPE, PT_CHUNK_FLAG, 0x00, 0x00, 0x00, 0x03,
        'A', 'A' };
    static const unsigned char C1[10] = {
        0x00, 0x02, MSG_TYPE, PT_CHUNK_FLAG, 0x00, 0x01, 0x00, 0x03,
        'B', 'B' };
    PT_Peer_Internal *p = fresh_peer(PT_PEER_CONNECTED);
    printf("[chunk_duplicate]\n");
    reset_recorders();
    feed_bytes(p, C0, sizeof(C0));
    feed_bytes(p, C1, sizeof(C1));
    feed_bytes(p, C1, sizeof(C1));   /* duplicate: chunk 2 never arrived */
    CHECK(g_messages == 0, "message with a missing chunk not delivered");
    CHECK(p->reassembly_total == 0, "reassembly reset on duplicate chunk");
}

static void test_chunk_out_of_order(void)
{
    static const unsigned char C0[10] = {
        0x00, 0x02, MSG_TYPE, PT_CHUNK_FLAG, 0x00, 0x00, 0x00, 0x03,
        'A', 'A' };
    static const unsigned char C2[10] = {
        0x00, 0x02, MSG_TYPE, PT_CHUNK_FLAG, 0x00, 0x02, 0x00, 0x03,
        'C', 'C' };
    static const unsigned char C1[10] = {
        0x00, 0x02, MSG_TYPE, PT_CHUNK_FLAG, 0x00, 0x01, 0x00, 0x03,
        'B', 'B' };
    PT_Peer_Internal *p = fresh_peer(PT_PEER_CONNECTED);
    printf("[chunk_out_of_order]\n");
    reset_recorders();
    feed_bytes(p, C0, sizeof(C0));
    feed_bytes(p, C2, sizeof(C2));   /* skips chunk 1 */
    feed_bytes(p, C1, sizeof(C1));
    CHECK(g_messages == 0, "out-of-order chunks not delivered");
}

/* A non-final chunk whose length differs from the stride would corrupt the
   offset math; reject it. */
static void test_chunk_stride_mismatch(void)
{
    static const unsigned char C0[10] = {
        0x00, 0x02, MSG_TYPE, PT_CHUNK_FLAG, 0x00, 0x00, 0x00, 0x03,
        'A', 'A' };
    static const unsigned char C1[9] = {
        0x00, 0x01, MSG_TYPE, PT_CHUNK_FLAG, 0x00, 0x01, 0x00, 0x03, 'B' };
    PT_Peer_Internal *p = fresh_peer(PT_PEER_CONNECTED);
    printf("[chunk_stride_mismatch]\n");
    reset_recorders();
    feed_bytes(p, C0, sizeof(C0));
    feed_bytes(p, C1, sizeof(C1));   /* short, but not the last chunk */
    CHECK(p->reassembly_total == 0, "short non-final chunk resets reassembly");
    CHECK(g_messages == 0, "no message delivered");
}

/* A keepalive is defined as zero-length, but a non-zero declared length
   must still be consumed whole so the stream stays framed. */
static void test_keepalive_with_payload(void)
{
    static const unsigned char KA[6] = {
        0x00, 0x02, PT_MSG_TYPE_KEEPALIVE, 0x00, 'h', 'i' };
    PT_Peer_Internal *p = fresh_peer(PT_PEER_CONNECTED);
    printf("[keepalive_with_payload]\n");
    reset_recorders();
    feed_bytes(p, KA, sizeof(KA));
    feed_bytes(p, MSG_HI, sizeof(MSG_HI));
    CHECK(g_messages == 1, "message after a keepalive-with-payload delivered");
    CHECK(p->tcp_recv_len == 0, "stream fully consumed");
}

/* PT_Disconnect() called from inside on_message zeroes tcp_recv_len; the
   parser must not then subtract the frame size from it (size_t underflow
   -> huge memmove) nor keep dispatching buffered frames. */
static int g_cb_disconnects;
static void on_msg_disconnect(PT_Peer *peer, unsigned char type,
                              const void *d, size_t l, void *ud)
{
    (void)d; (void)l; (void)ud; (void)type;
    g_messages++;
    g_cb_disconnects++;
    PT_Disconnect((PT_Context *)g_ctx, peer);
}

static void test_disconnect_inside_callback(void)
{
    PT_Peer_Internal *p = fresh_peer(PT_PEER_CONNECTED);
    PT_PlatformOps *saved = install_mock_ops();
    printf("[disconnect_inside_callback]\n");
    reset_recorders();
    g_cb_disconnects = 0;
    PT_OnMessage((PT_Context *)g_ctx, MSG_TYPE, on_msg_disconnect, NULL);
    stage_bytes(p, MSG_HI, sizeof(MSG_HI));
    stage_bytes(p, MSG_HI, sizeof(MSG_HI));   /* a second queued frame */
    pt_messaging_process_tcp_data(g_ctx, p);
    PT_OnMessage((PT_Context *)g_ctx, MSG_TYPE, on_msg, NULL);
    CHECK(g_messages == 1, "no frames dispatched after the callback disconnected");
    CHECK(p->tcp_recv_len == 0, "receive buffer stays empty (no underflow)");
    CHECK(p->state == PT_PEER_DISCONNECTED, "peer disconnected");
    g_ctx->platform_ops = saved;
}

/* Disconnects at the message it is told to, and counts any after. */
static int g_stop_at;

static void on_msg_stop_at(PT_Peer *peer, unsigned char type,
                           const void *d, size_t l, void *ud)
{
    (void)d; (void)l; (void)ud; (void)type;
    if (++g_messages == g_stop_at) {
        PT_Disconnect((PT_Context *)g_ctx, peer);
    }
}

static unsigned rnd(unsigned long *state, unsigned below)
{
    *state = *state * 1103515245UL + 12345UL;
    return (unsigned)((*state >> 16) % below);
}

/* Every status has one plain sentence of its own, and no other number does. */
static void test_error_strings(void)
{
    static const char *const unknown = "Unknown error";
    int a, b;

    printf("[error_strings]\n");
    for (a = PT_OK; a <= PT_ERR_TOO_LONG; a++) {
        const char *said = PT_ErrorString((PT_Status)a);

        CHECK(said && said[0] && strcmp(said, unknown) != 0, "one each");
        for (b = PT_OK; b < a; b++) {
            CHECK(strcmp(said, PT_ErrorString((PT_Status)b)) != 0,
                   "no two alike");
        }
    }
    CHECK(!strcmp(PT_ErrorString((PT_Status)-1), unknown), "below");
    CHECK(!strcmp(PT_ErrorString((PT_Status)(PT_ERR_TOO_LONG + 1)),
                   unknown), "above");
}

/* Rule: after a callback disconnects, nothing more of that read is handed
   over and the buffer is left empty, whatever the sizes of the messages.
   One read of several frames, from a fixed seed. */
static void test_disconnect_in_any_read(void)
{
    PT_PlatformOps *saved = install_mock_ops();
    unsigned long seed;
    printf("[disconnect_in_any_read]\n");
    PT_OnMessage((PT_Context *)g_ctx, MSG_TYPE, on_msg_stop_at, NULL);
    for (seed = 1; seed <= 200; seed++) {
        unsigned long r = seed;
        PT_Peer_Internal *p = fresh_peer(PT_PEER_CONNECTED);
        int frames = 2 + (int)rnd(&r, 5), i;
        for (i = 0; i < frames; i++) {
            unsigned char f[PT_TCP_HEADER_SIZE + 12] = {0, 0, MSG_TYPE, 0};
            f[1] = (unsigned char)rnd(&r, 13);
            stage_bytes(p, f, PT_TCP_HEADER_SIZE + (size_t)f[1]);
        }
        g_stop_at = 1 + (int)rnd(&r, (unsigned)(frames - 1));
        g_messages = 0;
        pt_messaging_process_tcp_data(g_ctx, p);
        if (g_messages != g_stop_at || p->tcp_recv_len != 0) {
            printf("  seed %lu: %d messages of %d, stop at %d, %lu left\n",
                   seed, g_messages, frames, g_stop_at,
                   (unsigned long)p->tcp_recv_len);
            break;
        }
    }
    CHECK(seed > 200, "a disconnect ends the read, for any sizes");
    PT_OnMessage((PT_Context *)g_ctx, MSG_TYPE, on_msg, NULL);
    g_ctx->platform_ops = saved;
}

/* What one thing that can happen to a peer may make of its dial: a mask of
   PT_DIAL_* bits for each dial it had before (WAITING, IDLE, PENDING). */
#define AT(dial) ((dial) - PT_DIAL_WAITING)     /* the states from 0 */
#define D(x) (1 << AT(PT_DIAL_##x))
#define STAYS { D(WAITING), D(IDLE), D(PENDING) }

enum { EV_CONNECT, EV_DISCONNECT, EV_CALLED, EV_ANSWER, EV_TIME, EV_HOLD,
       EV_POLL, EV_COUNT };

static const unsigned char g_dial_may[EV_COUNT][3] = {
    /* Connect */    { D(WAITING), D(IDLE) | D(WAITING) | D(PENDING),
                       D(PENDING) },
    /* Disconnect */ STAYS,
    /* Called */     { D(IDLE) | D(WAITING), D(IDLE), D(IDLE) | D(PENDING) },
    /* Answer */     { D(WAITING), D(IDLE), D(IDLE) },
    /* Time */       { D(WAITING), D(IDLE), D(IDLE) | D(PENDING) },
    /* Hold */       STAYS,
    /* Poll */       { D(WAITING) | D(PENDING) | D(IDLE),
                       D(IDLE) | D(WAITING) | D(PENDING),
                       D(IDLE) | D(PENDING) }
};

static void dial_event(PT_Peer_Internal *p, int event, unsigned long *r)
{
    static const char holder = 0;
    PT_Context *pub = (PT_Context *)g_ctx;
    PT_PlatformPeer incoming;

    switch (event) {
    case EV_CONNECT:    TAKEN(PT_Connect(pub, (PT_Peer *)p)); break;
    case EV_DISCONNECT: PT_Disconnect(pub, (PT_Peer *)p); break;
    case EV_CALLED:
        memset(&incoming, 0, sizeof(incoming));
        incoming.tcp_fd = 79;
        g_ctx->local_ip = rnd(r, 2) ? 0x0A000001UL : 0x0A000009UL;
        g_ctx->discovery_listening = 1;     /* or calls are ignored */
        pt_handle_incoming_connection(g_ctx, p->ip_addr, &incoming);
        g_ctx->discovery_listening = 0;
        break;
    case EV_ANSWER:
        if (p->dial == PT_DIAL_PENDING) {
            pt_complete_connect(g_ctx, p, (int)rnd(r, 2));
        }
        break;
    case EV_TIME:
        g_ctx->current_time += rnd(r, PT_CONNECT_TIMEOUT);
        pt_check_peer_timeouts(g_ctx);
        break;
    case EV_HOLD:       p->txq_holder = rnd(r, 2) ? &holder : NULL; break;
    default:
        g_ctx->auto_mesh = (int)rnd(r, 2);
        g_ctx->mesh_dial_timer = 0;
        PT_Poll(pub);
        break;
    }
}

/* 1 if what the peer holds fits what is said of its dial. */
static int dial_fits(const PT_Peer_Internal *p)
{
    int link = p->platform_peer.tcp_fd >= 0;

    if (p->state == PT_PEER_CONNECTED) return p->dial == PT_DIAL_IDLE && link;
    return link == (p->dial == PT_DIAL_PENDING);
}

/* What must hold besides, after that event took the dial from `was`. */
static int dial_wrong(const PT_Peer_Internal *p, int event, int was)
{
    if (!(g_dial_may[event][AT(was)] & (1 << AT(p->dial))) || !dial_fits(p)) {
        return 1;
    }
    if (p->dial == PT_DIAL_PENDING && was != PT_DIAL_PENDING &&
        PT_ELAPSED(pt_platform_time(), p->connect_start) > 1) return 1;
    if (event == EV_TIME && p->dial == PT_DIAL_PENDING &&
        PT_ELAPSED(g_ctx->current_time, p->connect_start) >=
            PT_CONNECT_TIMEOUT) return 1;
    if (event != EV_POLL) return 0;
    /* a poll makes a waiting dial once nothing holds the queue, and not
       before */
    if (p->txq_holder) return was == PT_DIAL_WAITING && p->dial != was;
    return p->dial == PT_DIAL_WAITING;
}

static void test_dial_changes(void)
{
    PT_PlatformOps *saved = install_mock_ops();
    unsigned long seed, local = g_ctx->local_ip;
    int step = 0, mesh = g_ctx->auto_mesh, bad = 0;

    printf("[dial_changes]\n");
    g_script_n = g_script_cursor = 0;
    for (seed = 1; seed <= 200 && !bad; seed++) {
        unsigned long r = seed;
        PT_Peer_Internal *p;

        reset_all_peers();
        reset_recorders();
        g_ctx->current_time = pt_platform_time();
        p = fresh_peer(PT_PEER_DISCOVERED);
        dial_at(p, 0);
        p->txq_holder = NULL;
        p->ip_addr = 0x0A000005UL;
        g_ctx->peer_count = 1;
        g_ctx->peer_top = 1;
        for (step = 0; step < 100 && !bad; step++) {
            int event = (int)rnd(&r, EV_COUNT);
            int was = p->dial;

            dial_event(p, event, &r);
            bad = dial_wrong(p, event, was);
            if (bad) {
                printf("  seed %lu, step %d: event %d took dial %d to %d\n",
                       seed, step, event, was, p->dial);
            }
        }
    }
    CHECK(!bad, "a dial changes only as it may, and holds what it says");
    reset_all_peers();
    g_ctx->local_ip = local;
    g_ctx->auto_mesh = mesh;
    g_ctx->platform_ops = saved;
}

#undef D
#undef STAYS
#undef AT

/* ------------------------------------------------------------------ */
/* UDP fast-message processing (pt_messaging_process_udp_data)          */
/* ------------------------------------------------------------------ */

static void test_udp_message(void)
{
    /* [len=2][type=10]"hi" */
    static const unsigned char PKT[5] = { 0x00, 0x02, MSG_TYPE, 'h', 'i' };
    PT_Peer_Internal *p;
    printf("[udp_message]\n");

    reset_all_peers();
    p = &g_ctx->peers[0];
    p->in_use = 1;
    p->state = PT_PEER_CONNECTED;
    p->linked = 1;
    p->ip_addr = 0x0A000005UL;
    p->linked = 0;

    reset_recorders();
    pt_messaging_process_udp_data(g_ctx, PKT, sizeof(PKT), 0x0A000005UL);
    CHECK(g_messages == 0, "none before the application is told of him");
    p->linked = 1;
    pt_messaging_process_udp_data(g_ctx, PKT, sizeof(PKT), 0x0A000005UL);
    CHECK(g_messages == 1 && g_last_type == MSG_TYPE,
          "valid UDP message dispatched, with its type");
    CHECK(g_last_msg_len == 2 && memcmp(g_last_msg, "hi", 2) == 0,
          "UDP payload intact");

    reset_recorders();
    pt_messaging_process_udp_data(g_ctx, PKT, 2, 0x0A000005UL);
    CHECK(g_messages == 0, "packet shorter than header ignored");

    reset_recorders();
    pt_messaging_process_udp_data(g_ctx, PKT, sizeof(PKT), 0x0A0000FFUL);
    CHECK(g_messages == 0, "message from unknown peer ignored");

    reset_recorders();
    {   /* declares 100-byte payload but only 5 bytes present */
        static const unsigned char BAD[5] =
            { 0x00, 0x64, MSG_TYPE, 'h', 'i' };
        pt_messaging_process_udp_data(g_ctx, BAD, sizeof(BAD), 0x0A000005UL);
    }
    CHECK(g_messages == 0, "declared length past packet end ignored");

    reset_all_peers();
}

/* ------------------------------------------------------------------ */
/* Discovery parse (pt_discovery_receive) -- v2 6-byte header           */
/* ------------------------------------------------------------------ */

static void test_discovery_announce(void)
{
    unsigned char pkt[PT_DISCOVERY_MAX];
    size_t len;
    PT_Peer_Internal *found;
    printf("[discovery_announce]\n");

    reset_all_peers();
    g_ctx->local_ip = 0x0A000001UL;
    len = build_discovery(pkt, PT_WIRE_VERSION,
                          PT_DISCOVERY_FLAG_ANNOUNCE, "Bob");
    reset_recorders();

    heard(pkt, len, 0x0A000009UL);

    CHECK(g_discovered == 1, "on_peer_discovered fired once");
    found = pt_find_peer_by_ip(g_ctx, 0x0A000009UL);
    CHECK(found != NULL, "peer slot allocated");
    CHECK(found && strcmp(found->name, "Bob") == 0, "peer name parsed");
    CHECK(found && found->state == PT_PEER_DISCOVERED, "state DISCOVERED");

    reset_all_peers();
}

/* Every malformed / non-matching packet must be dropped with no slot
   allocated and no callback -- these guard the validation ladder. */
/* what a later release may add is not a reason to drop an announcement */
static void test_discovery_more_after_name(void)
{
    unsigned char pkt[PT_DISCOVERY_MAX];
    size_t len;
    printf("[discovery_more_after_name]\n");

    reset_all_peers();
    g_ctx->local_ip = 0x0A000001UL;
    len = build_discovery(pkt, PT_WIRE_VERSION,
                          PT_DISCOVERY_FLAG_ANNOUNCE, "Bob");
    memcpy(pkt + len, "more", 4);
    reset_recorders();
    heard(pkt, len + 4, 0x0A000009UL);
    CHECK(g_discovered == 1 && g_ctx->peer_count == 1 &&
          strcmp(g_ctx->peers[0].name, "Bob") == 0,
          "bytes after the name are ignored");
}

static void test_discovery_rejects(void)
{
    unsigned char pkt[PT_DISCOVERY_MAX];
    size_t len;
    printf("[discovery_rejects]\n");

    reset_all_peers();
    g_ctx->local_ip = 0x0A000001UL;

    /* Bad magic */
    len = build_discovery(pkt, PT_WIRE_VERSION,
                          PT_DISCOVERY_FLAG_ANNOUNCE, "Bob");
    pkt[0] = 0xFF;
    reset_recorders();
    heard(pkt, len, 0x0A000009UL);
    CHECK(g_discovered == 0 && g_ctx->peer_count == 0, "bad magic dropped");

    /* Wrong wire version */
    len = build_discovery(pkt, PT_WIRE_VERSION + 1,
                          PT_DISCOVERY_FLAG_ANNOUNCE, "Bob");
    reset_recorders();
    heard(pkt, len, 0x0A000009UL);
    CHECK(g_discovered == 0 && g_ctx->peer_count == 0, "wrong version dropped");

    /* A name one longer than a peer slot holds */
    {
        unsigned char big[PT_DISCOVERY_HEADER + PT_NAME_MAX + 2];
        char name[PT_NAME_MAX + 2];
        memset(name, 'n', PT_NAME_MAX + 1);
        name[PT_NAME_MAX + 1] = '\0';
        len = build_discovery(big, PT_WIRE_VERSION,
                              PT_DISCOVERY_FLAG_ANNOUNCE, name);
        reset_recorders();
        heard(big, len, 0x0A000009UL);
        CHECK(g_discovered == 0 && g_ctx->peer_count == 0,
              "over-long name dropped");
    }

    /* Too short (header only, no name/nul) */
    len = build_discovery(pkt, PT_WIRE_VERSION,
                          PT_DISCOVERY_FLAG_ANNOUNCE, "Bob");
    reset_recorders();
    heard(pkt, PT_DISCOVERY_HEADER, 0x0A000009UL);
    CHECK(g_discovered == 0 && g_ctx->peer_count == 0, "short packet dropped");

    /* Name with no NUL terminator inside the received region */
    len = build_discovery(pkt, PT_WIRE_VERSION,
                          PT_DISCOVERY_FLAG_ANNOUNCE, "Bob");
    reset_recorders();
    heard(pkt, len - 1, 0x0A000009UL); /* chop the NUL */
    CHECK(g_discovered == 0 && g_ctx->peer_count == 0,
          "unterminated name dropped");

    /* Cut to less than any announcement holds, with a whole one behind it:
       nothing past the length may be read */
    memcpy(pkt, "PTLK", 4);
    pkt[4] = PT_WIRE_VERSION;
    memset(pkt + 5, 0, sizeof(pkt) - 5);
    pkt[PT_DISCOVERY_HEADER + 1] = 'x';          /* identity "x" */
    memcpy(pkt + PT_DISCOVERY_HEADER + 3, "Bob", 3);
    strcpy(g_ctx->app_id, "x");
    reset_recorders();
    heard(pkt, PT_DISCOVERY_HEADER, 0x0A000009UL);
    heard(pkt, PT_DISCOVERY_HEADER + 1, 0x0A000009UL);
    CHECK(g_discovered == 0 && g_ctx->peer_count == 0,
          "nothing read past a short packet");
    g_ctx->app_id[0] = '\0';

    /* each in a buffer of exactly its size, for the sanitiser */
    {
        static const unsigned char NO_NAME[7] =
            { 'P', 'T', 'L', 'K', PT_WIRE_VERSION, 0, 1 };
        static const unsigned char NO_IDENTITY[10] =
            { 'P', 'T', 'L', 'K', PT_WIRE_VERSION, 0, 1, 0, 0, 0 };
        reset_recorders();
        heard(NO_NAME, sizeof(NO_NAME), 0x0A000009UL);
        heard(NO_IDENTITY, sizeof(NO_IDENTITY), 0x0A000009UL);
        CHECK(g_discovered == 0 && g_ctx->peer_count == 0,
              "no name, or an empty identity: dropped");
    }

    /* Our own broadcast (source_ip == local_ip) */
    len = build_discovery(pkt, PT_WIRE_VERSION,
                          PT_DISCOVERY_FLAG_ANNOUNCE, "Me");
    reset_recorders();
    heard(pkt, len, g_ctx->local_ip);
    CHECK(g_discovered == 0 && g_ctx->peer_count == 0, "own IP filtered");

    reset_all_peers();
}

static int g_version_warnings;

static void count_version_warnings(const char *msg, int len, void *ud)
{
    (void)len; (void)ud;
    if (strstr(msg, "wire version")) g_version_warnings++;
}

/* An old release on the LAN is logged, but not at each announcement. */
static void test_discovery_version_warning(void)
{
    unsigned char pkt[PT_DISCOVERY_MAX];
    unsigned long saved_time = g_ctx->current_time;
    size_t len;
    printf("[discovery_version_warning]\n");

    reset_all_peers();
    g_ctx->local_ip = 0x0A000001UL;
    g_ctx->version_warned = 0;
    g_ctx->current_time = 1000;
    g_version_warnings = 0;
    len = build_discovery(pkt, PT_WIRE_VERSION + 1,
                          PT_DISCOVERY_FLAG_ANNOUNCE, "Old");
    clog_set_network_sink(count_version_warnings, NULL);

    heard(pkt, len, 0x0A000001UL);
    CHECK(g_version_warnings == 0, "our own packet is not reported");
    heard(pkt, len, 0x0A000009UL);
    CHECK(g_version_warnings == 1, "another wire version is logged");
    g_ctx->current_time += PT_WARN_INTERVAL - 1;
    heard(pkt, len, 0x0A000009UL);
    heard(pkt, len, 0x0A000008UL);
    CHECK(g_version_warnings == 1, "not again within the interval");
    g_ctx->current_time += 1;
    heard(pkt, len, 0x0A000009UL);
    CHECK(g_version_warnings == 2, "again after it");

    clog_set_network_sink(NULL, NULL);
    g_ctx->current_time = saved_time;
    g_ctx->version_warned = 0;
}

/* A LEAVE packet (v2 flag 0x01) removes a known peer immediately and
   fires on_peer_lost -- the v1.11.0 fast-quit path. */
static void hear_from(const char *ip)
{
    unsigned char pkt[64];
    size_t len = build_discovery(pkt, PT_WIRE_VERSION,
                                 PT_DISCOVERY_FLAG_ANNOUNCE, "Bob");
    heard(pkt, len, inet_addr(ip));
}

/* No peer at no address, at loopback, at a
   broadcast address or at any of our own, also once the address changes. */
static void test_discovery_own_address(void)
{
    PT_PlatformOps *saved;
    unsigned long local = g_ctx->local_ip;
    PT_PlatformPeer ppeer;

    printf("[discovery_own_address]\n");
    reset_all_peers();
    reset_recorders();
    g_ctx->discovery_listening = 1;
    g_ctx->loopback_peers = 0;    /* as in any program */
    saved = install_mock_ops();

    g_ctx->local_ip = 0;
    g_ctx->own_count = 0;
    hear_from("0.0.0.0");
    hear_from("127.0.0.1");
    hear_from("224.0.0.1");
    hear_from("255.255.255.255");
    CHECK(g_ctx->peer_count == 0, "no peer from an address nobody has");
    memset(&ppeer, 0, sizeof(ppeer));
    CHECK(pt_handle_incoming_connection(g_ctx, 0, &ppeer) == NULL &&
          pt_handle_incoming_connection(g_ctx, inet_addr("127.0.0.1"),
                                        &ppeer) == NULL &&
          g_ctx->peer_count == 0, "nor a caller");

    g_ctx->local_ip = inet_addr("10.0.0.2");
    hear_from("10.0.0.2");
    hear_from("0.0.0.0");
    hear_from("127.0.0.1");
    CHECK(g_ctx->peer_count == 0, "which is not a peer");

    /* a second interface with a /24, a third with a /31 */
    g_ctx->own_ip[0] = inet_addr("10.1.0.2");
    g_ctx->own_mask[0] = inet_addr("255.255.255.0");
    g_ctx->own_ip[1] = inet_addr("10.2.0.2");
    g_ctx->own_mask[1] = inet_addr("255.255.255.254");
    g_ctx->own_count = 2;
    hear_from("10.1.0.2");
    hear_from("10.2.0.2");
    hear_from("10.1.0.255");
    CHECK(g_ctx->peer_count == 0, "nor any other of ours, or a broadcast");
    hear_from("10.2.0.3");
    CHECK(g_ctx->peer_count == 1, "the other end of a /31 is a peer");
    reset_all_peers();

    hear_from("10.0.0.7");
    CHECK(g_ctx->peer_count == 1, "another machine");
    g_ctx->local_ip = inet_addr("10.0.0.7");   /* the address is now ours */
    pt_discovery_broadcast(g_ctx);
    CHECK(g_ctx->peer_count == 0, "a peer at our new address was ourselves");
    hear_from("10.0.0.2");
    CHECK(g_ctx->peer_count == 1, "and the old one may be another's");
    reset_all_peers();

    /* Several programs on one machine, each given a loopback address of its
       own in place of a network (PeerChess's loopnet) */
    g_ctx->local_ip = inet_addr("127.0.0.2");
    g_ctx->own_ip[0] = g_ctx->local_ip;
    g_ctx->own_mask[0] = inet_addr("255.255.255.0");
    g_ctx->own_count = 1;
    hear_from("127.0.0.2");
    hear_from("127.0.0.255");
    CHECK(g_ctx->peer_count == 0, "not itself there either");
    hear_from("127.0.0.3");
    CHECK(g_ctx->peer_count == 1, "but its neighbour");
    reset_all_peers();

    /* what lies past the end of the list is nobody's */
    g_ctx->local_ip = inet_addr("10.0.0.2");
    g_ctx->own_ip[0] = g_ctx->local_ip;
    g_ctx->own_ip[1] = inet_addr("127.0.0.1");
    g_ctx->own_mask[1] = inet_addr("255.255.255.0");
    hear_from("127.0.0.3");
    CHECK(g_ctx->peer_count == 0, "no loopback address of ours in the list");
    g_ctx->own_ip[1] = inet_addr("10.9.0.1");
    hear_from("10.9.0.255");
    CHECK(g_ctx->peer_count == 1, "nor its broadcast address");

    g_ctx->platform_ops = saved;
    g_ctx->local_ip = local;
    g_ctx->own_count = 0;
    g_ctx->loopback_peers = 1;
    g_ctx->discovery_listening = 0;
    reset_all_peers();
}

static void test_discovery_leave(void)
{
    unsigned char pkt[PT_DISCOVERY_MAX];
    size_t len;
    printf("[discovery_leave]\n");

    reset_all_peers();
    g_ctx->local_ip = 0x0A000001UL;

    /* Announce first so there is a peer to lose. */
    len = build_discovery(pkt, PT_WIRE_VERSION,
                          PT_DISCOVERY_FLAG_ANNOUNCE, "Bob");
    reset_recorders();
    heard(pkt, len, 0x0A000009UL);
    CHECK(g_discovered == 1 && g_ctx->peer_count == 1, "peer present");

    /* Now the leave broadcast. */
    len = build_discovery(pkt, PT_WIRE_VERSION,
                          PT_DISCOVERY_FLAG_LEAVE, "Bob");
    reset_recorders();
    heard(pkt, len, 0x0A000009UL);
    CHECK(g_lost == 1, "on_peer_lost fired on leave");
    CHECK(pt_find_peer_by_ip(g_ctx, 0x0A000009UL) == NULL, "peer slot freed");
    CHECK(g_ctx->peer_count == 0, "peer_count decremented");

    reset_all_peers();
}

/* A LEAVE for a peer that still owns a transport must not just free the
   slot: a CONNECTED peer is disconnected (on_disconnected, QUIT) and a mid-dial peer has its dial
   released.  Otherwise the socket/endpoint leaks and the app never hears
   the connection end. */
static void test_discovery_leave_connected(void)
{
    unsigned char pkt[PT_DISCOVERY_MAX];
    size_t len;
    PT_Peer_Internal *p;
    PT_PlatformOps *saved = install_mock_ops();
    printf("[discovery_leave_connected]\n");

    reset_all_peers();
    g_ctx->local_ip = 0x0A000001UL;
    p = &g_ctx->peers[0];
    p->in_use = 1;
    p->state = PT_PEER_CONNECTED;
    p->linked = 1;
    p->linked = 1;
    p->ip_addr = 0x0A000009UL;
    strcpy(p->name, "Bob");
    g_ctx->peer_count = 1;

    len = build_discovery(pkt, PT_WIRE_VERSION, PT_DISCOVERY_FLAG_LEAVE, "Bob");
    reset_recorders();
    heard(pkt, len, 0x0A000009UL);
    CHECK(g_disconnect_calls == 1, "transport released on leave");
    CHECK(g_disconnected == 1, "on_disconnected fired");
    CHECK(g_last_reason == PT_QUIT, "reason is QUIT: it said it was leaving");
    CHECK(g_lost == 1, "on_peer_lost fired");
    CHECK(strcmp(g_order, "X") == 0, "disconnect reported before peer_lost");
    CHECK(p->in_use == 0 && g_ctx->peer_count == 0, "slot freed");

    /* A leave comes twice, straight and by broadcast: the second, late, is
       of nobody.  The one who quit is then heard again and kept. */
    reset_recorders();
    heard(pkt, len, 0x0A000009UL);
    CHECK(g_disconnected == 0 && g_lost == 0, "the second leave says nothing");
    len = build_discovery(pkt, PT_WIRE_VERSION,
                          PT_DISCOVERY_FLAG_ANNOUNCE, "Bob");
    heard(pkt, len, 0x0A000009UL);
    CHECK(g_discovered == 1 && g_ctx->peer_count == 1, "and he is found anew");
    len = build_discovery(pkt, PT_WIRE_VERSION, PT_DISCOVERY_FLAG_LEAVE, "Bob");

    /* Mid-dial: state DISCOVERED, connect_start set. */
    reset_all_peers();
    p = &g_ctx->peers[0];
    p->in_use = 1;
    p->state = PT_PEER_DISCOVERED;
    p->ip_addr = 0x0A000009UL;
    dial_at(p, 5);
    strcpy(p->name, "Bob");
    g_ctx->peer_count = 1;
    reset_recorders();
    heard(pkt, len, 0x0A000009UL);
    CHECK(g_disconnect_calls == 1, "in-flight dial released on leave");
    CHECK(g_disconnected == 0, "no on_disconnected for an unconnected dial");
    CHECK(g_lost == 1 && p->in_use == 0, "peer lost, slot freed");

    g_ctx->platform_ops = saved;
    reset_all_peers();
}

/* A dial started while current_time is 0 (just after boot / a TickCount
   wrap) must still count as in flight: connect_start == 0 means "no dial",
   so PT_Connect must never store 0. */
/* An on_disconnected / on_peer_lost callback may call PT_Connect on the
   peer being removed.  That dial must not survive on the slot being freed
   (leaked fd on POSIX, stale owner pointer on MacTCP/OT). */
static int g_reconnect_on_disc;
static int g_reconnect_on_lost;

static void on_disc_reconnect(PT_Peer *peer, PT_DisconnectReason reason, void *ud)
{
    (void)reason; (void)ud;
    if (g_reconnect_on_disc) TAKEN(PT_Connect((PT_Context *)g_ctx, peer));
}

static void on_lost_reconnect(PT_Peer *peer, void *ud)
{
    (void)ud;
    g_lost++;
    if (g_reconnect_on_lost) TAKEN(PT_Connect((PT_Context *)g_ctx, peer));
}

static void test_removal_callback_reconnect(void)
{
    unsigned char pkt[PT_DISCOVERY_MAX];
    size_t len;
    PT_Peer_Internal *p;
    PT_PlatformOps *saved = install_mock_ops();
    PT_DisconnectCallback old_disc = g_ctx->callbacks.on_disconnected;
    PT_PeerCallback old_lost = g_ctx->callbacks.on_peer_lost;
    int phase;
    printf("[removal_callback_reconnect]\n");

    g_ctx->callbacks.on_disconnected = on_disc_reconnect;
    g_ctx->callbacks.on_peer_lost = on_lost_reconnect;
    g_ctx->local_ip = 0x0A000001UL;
    g_ctx->current_time = 50;
    len = build_discovery(pkt, PT_WIRE_VERSION, PT_DISCOVERY_FLAG_LEAVE, "Bob");

    /* phase 0: leave of a connected peer, reconnect from on_disconnected;
       phase 1: leave of a dialing peer, reconnect from on_peer_lost;
       phase 2: discovery timeout, reconnect from on_peer_lost. */
    for (phase = 0; phase < 3; phase++) {
        reset_all_peers();
        reset_recorders();
        g_reconnect_on_disc = (phase == 0);
        g_reconnect_on_lost = (phase != 0);
        p = &g_ctx->peers[0];
        p->in_use = 1;
        p->state = (phase == 0) ? PT_PEER_CONNECTED : PT_PEER_DISCOVERED;
        p->linked = (phase == 0);
        p->connect_start = (phase == 0) ? 0 : 5;
        p->ip_addr = 0x0A000009UL;
        p->last_seen = 1;
        p->platform_peer.tcp_fd = 77;      /* mock marks a live transport */
        strcpy(p->name, "Bob");
        g_ctx->peer_count = 1;

        if (phase == 2) {
            g_ctx->discovery_listening = 1;
            pt_discovery_check_timeouts(g_ctx);
            g_ctx->discovery_listening = 0;
        } else {
            heard(pkt, len, 0x0A000009UL);
        }
        CHECK(g_connect_calls == 1, "callback's PT_Connect ran");
        CHECK(p->in_use == 0 && g_ctx->peer_count == 0, "slot freed");
        CHECK(p->platform_peer.tcp_fd == -1 && p->dial != PT_DIAL_PENDING,
              "no live transport left on the freed slot");
    }

    g_reconnect_on_disc = g_reconnect_on_lost = 0;
    g_ctx->callbacks.on_disconnected = old_disc;
    g_ctx->callbacks.on_peer_lost = old_lost;
    g_ctx->platform_ops = saved;
    reset_all_peers();
}

static void test_dial_at_time_zero(void)
{
    unsigned char pkt[PT_DISCOVERY_MAX];
    size_t len;
    PT_Peer_Internal *p;
    PT_PlatformOps *saved = install_mock_ops();
    printf("[dial_at_time_zero]\n");

    reset_all_peers();
    reset_recorders();
    g_ctx->local_ip = 0x0A000001UL;
    p = &g_ctx->peers[0];
    p->in_use = 1;
    p->state = PT_PEER_DISCOVERED;
    p->ip_addr = 0x0A000009UL;
    strcpy(p->name, "Bob");
    g_ctx->peer_count = 1;
    g_ctx->current_time = 0;

    CHECK(PT_Connect((PT_Context *)g_ctx, (PT_Peer *)p) == PT_OK,
          "connect at time 0 started");
    CHECK(p->dial == PT_DIAL_PENDING, "a dial at clock 0 is still one in flight");

    len = build_discovery(pkt, PT_WIRE_VERSION, PT_DISCOVERY_FLAG_LEAVE, "Bob");
    heard(pkt, len, 0x0A000009UL);
    CHECK(g_disconnect_calls == 1, "dial begun at time 0 is aborted on leave");

    g_ctx->platform_ops = saved;
    reset_all_peers();
}

static void test_discovery_timeout_dialing(void)
{
    PT_Peer_Internal *p;
    PT_PlatformOps *saved = install_mock_ops();
    printf("[discovery_timeout_dialing]\n");

    reset_all_peers();
    g_ctx->discovery_listening = 1;
    p = &g_ctx->peers[0];
    p->in_use = 1;
    p->state = PT_PEER_DISCOVERED;
    p->ip_addr = 0x0A000009UL;
    p->last_seen = 100;
    dial_at(p, 100);
    strcpy(p->name, "slow");
    g_ctx->peer_count = 1;

    reset_recorders();
    g_ctx->current_time = 100 + PT_DISCOVERY_TIMEOUT;
    pt_discovery_check_timeouts(g_ctx);
    CHECK(g_lost == 1 && p->in_use == 0, "timed-out peer freed");
    CHECK(g_disconnect_calls == 1, "in-flight dial released on timeout");

    reset_all_peers();
    g_ctx->discovery_listening = 0;
    g_ctx->platform_ops = saved;
}

/* ------------------------------------------------------------------ */
/* Peer ranking (PT_GetPeerRank) -- deterministic IP sort incl. self    */
/* ------------------------------------------------------------------ */

static void test_peer_rank(void)
{
    PT_Peer_Internal *lo, *hi;
    printf("[peer_rank]\n");

    reset_all_peers();
    g_ctx->local_ip = 0x0A000002UL;         /* us: middle IP */

    lo = &g_ctx->peers[0];
    lo->in_use = 1; lo->state = PT_PEER_CONNECTED; lo->ip_addr = 0x0A000001UL;
    lo->linked = 1;
    hi = &g_ctx->peers[1];
    hi->in_use = 1; hi->state = PT_PEER_CONNECTED; hi->ip_addr = 0x0A000003UL;
    hi->linked = 1;

    /* Sorted by IP: lo(.1)=0, self(.2)=1, hi(.3)=2 */
    CHECK(PT_GetPeerRank((PT_Context *)g_ctx, NULL) == 1,
          "self ranks between the two peers");
    CHECK(PT_GetPeerRank((PT_Context *)g_ctx, (PT_Peer *)lo) == 0,
          "lowest IP ranks 0");
    CHECK(PT_GetPeerRank((PT_Context *)g_ctx, (PT_Peer *)hi) == 2,
          "highest IP ranks 2");

    /* A non-connected peer has no rank. */
    hi->state = PT_PEER_DISCOVERED;
    CHECK(PT_GetPeerRank((PT_Context *)g_ctx, (PT_Peer *)hi) == -1,
          "unconnected peer ranks -1");

    reset_all_peers();
}

/* ------------------------------------------------------------------ */
/* IP ordering is byte-wise (network order), not native-integer         */
/* ------------------------------------------------------------------ */

/* Build ip_addr the way the backends do: the four octets as bytes in
   memory (POSIX s_addr / MacTCP ip_addr / OT InetHost), NOT as a native
   integer.  On a little-endian host a native compare would see the LAST
   octet as most significant, so 192.168.1.20 vs 192.168.2.10 disagrees
   with the big-endian Mac. */
static unsigned long ip_from_bytes(unsigned a, unsigned b, unsigned c,
                                   unsigned d)
{
    unsigned char o[4];
    unsigned long ip = 0;
    o[0] = (unsigned char)a; o[1] = (unsigned char)b;
    o[2] = (unsigned char)c; o[3] = (unsigned char)d;
    memcpy(&ip, o, 4);
    return ip;
}

/* From `local`'s point of view, with `remote` as the peer, record:
   *init   = PT_ShouldInitiate
   *dials  = auto-mesh sweep dialed it
   *cancel = tiebreaker (outbound pending) cancelled our outbound
   *swap   = tiebreaker (outbound already connected) adopted the incoming
   *rself, *rpeer = PT_GetPeerRank of self / of the peer */
typedef struct {
    int init, dials, cancel, swap, rself, rpeer;
} IpView;

static void ip_view(unsigned long local, unsigned long remote, IpView *v)
{
    PT_PlatformOps *saved;
    PT_PlatformPeer incoming;
    PT_Peer_Internal *p;

    reset_all_peers();
    g_ctx->local_ip = local;

    p = fresh_peer(PT_PEER_CONNECTED);
    p->ip_addr = remote;
    p->inbound = 0;
    p->platform_peer.tcp_fd = 7;
    g_ctx->peer_count = 1;
    p->last_tcp_activity = g_ctx->current_time; /* a live link */
    v->init = PT_ShouldInitiate((PT_Context *)g_ctx, (PT_Peer *)p) ? 1 : 0;
    v->rself = PT_GetPeerRank((PT_Context *)g_ctx, NULL);
    v->rpeer = PT_GetPeerRank((PT_Context *)g_ctx, (PT_Peer *)p);

    /* Tiebreaker, our outbound already completed. */
    reset_recorders();
    saved = install_mock_ops();
    memset(&incoming, 0, sizeof(incoming));
    incoming.tcp_fd = 42;
    incoming_from(remote, &incoming);
    g_ctx->platform_ops = saved;
    v->swap = (g_disconnect_calls == 1);

    /* Tiebreaker, our outbound still pending. */
    p = fresh_peer(PT_PEER_DISCOVERED);
    p->ip_addr = remote;
    p->inbound = 0;
    reset_recorders();
    saved = install_mock_ops();
    incoming_from(remote, &incoming);
    g_ctx->platform_ops = saved;
    v->cancel = (g_disconnect_calls == 1);

    /* Auto-mesh sweep. */
    p = fresh_peer(PT_PEER_DISCOVERED);
    p->ip_addr = remote;
    dial_at(p, 0);
    p->inbound = 0;
    reset_recorders();
    saved = install_mock_ops();
    g_ctx->auto_mesh = 1;
    g_ctx->mesh_dial_timer = 0;
    g_ctx->current_time = 100;
    pt_mesh_dial_sweep(g_ctx);
    g_ctx->auto_mesh = 0;
    g_ctx->platform_ops = saved;
    v->dials = (g_connect_calls == 1);

    reset_all_peers();
}

static void check_ip_pair(const char *tag, unsigned long lo_ip,
                          unsigned long hi_ip)
{
    IpView l, h;   /* from the lower-IP host, from the higher */
    char m[96];

    ip_view(lo_ip, hi_ip, &l);
    ip_view(hi_ip, lo_ip, &h);

    sprintf(m, "%s: lower IP is the initiator, higher is not", tag);
    CHECK(l.init == 1 && h.init == 0, m);
    sprintf(m, "%s: exactly one side dials in auto-mesh", tag);
    CHECK(l.dials == 1 && h.dials == 0, m);
    sprintf(m, "%s: tiebreaker cancels/swaps only on the higher IP", tag);
    CHECK(l.cancel == 0 && h.cancel == 1 && l.swap == 0 && h.swap == 1, m);
    sprintf(m, "%s: tiebreaker agrees with PT_ShouldInitiate", tag);
    CHECK(l.cancel == !l.init && h.cancel == !h.init && l.swap == !l.init && h.swap == !h.init, m);
    sprintf(m, "%s: ranks strictly ordered (lower 0, higher 1)", tag);
    CHECK(l.rself == 0 && l.rpeer == 1 && h.rself == 1 && h.rpeer == 0, m);
    sprintf(m, "%s: both hosts agree on each address's rank", tag);
    CHECK(l.rself == h.rpeer && l.rpeer == h.rself, m);
}

static void test_ip_byte_order(void)
{
    printf("[ip_byte_order]\n");
    check_ip_pair("192.168.1.20 < 192.168.2.10",
                  ip_from_bytes(192, 168, 1, 20),
                  ip_from_bytes(192, 168, 2, 10));
    /* First differing octet (2nd: 0 < 88) orders opposite to the last
       (15 > 10): native-integer compare gets this backwards on little-endian. */
    check_ip_pair("10.0.2.15 < 10.88.0.10",
                  ip_from_bytes(10, 0, 2, 15),
                  ip_from_bytes(10, 88, 0, 10));
}

/* Identical IPs (loopback / same host): nobody initiates and the auto-mesh
   sweep must not dial -- the pre-PT_ShouldInitiate inline check was
   local_ip >= peer ip -> skip. */
static void test_ip_equal(void)
{
    IpView v;
    unsigned long ip = ip_from_bytes(10, 0, 2, 15);
    printf("[ip_equal]\n");

    ip_view(ip, ip, &v);
    CHECK(v.init == 0, "equal IP: PT_ShouldInitiate is false");
    CHECK(v.dials == 0, "equal IP: auto-mesh sweep does not dial");
    CHECK(v.rself == v.rpeer, "equal IP: self and peer share a rank");
}

/* pt_alloc_peer must hand out every slot then return NULL at capacity. */
static void test_alloc_peer_exhaustion(void)
{
    int i;
    int got = 0;
    printf("[alloc_peer_exhaustion]\n");

    reset_all_peers();
    for (i = 0; i < g_ctx->max_peers; i++) {
        if (pt_alloc_peer(g_ctx) != NULL) got++;
    }
    CHECK(got == g_ctx->max_peers, "every slot allocated");
    CHECK(pt_alloc_peer(g_ctx) == NULL, "further alloc returns NULL");

    reset_all_peers();
}

/* ------------------------------------------------------------------ */
/* Timeout sweeps (driven by setting ctx->current_time directly)        */
/* ------------------------------------------------------------------ */

/* A stall the link survives (under 8 s) must not cost the message: over a
   stream there is nothing to give up on while the link is alive. */
static void test_stall_keeps_message(void)
{
    static const unsigned char C0[12] = {
        0x00, 0x04, MSG_TYPE, PT_CHUNK_FLAG, 0x00, 0x00, 0x00, 0x02,
        'A', 'A', 'A', 'A' };
    static const unsigned char C1[12] = {
        0x00, 0x04, MSG_TYPE, PT_CHUNK_FLAG, 0x00, 0x01, 0x00, 0x02,
        'B', 'B', 'B', 'B' };
    PT_PlatformOps *saved;
    PT_Peer_Internal *p;

    printf("[stall_keeps_message]\n");
    saved = install_mock_ops();
    reset_all_peers();
    p = fresh_peer(PT_PEER_CONNECTED);
    reset_recorders();
    PT_Poll((PT_Context *)g_ctx);
    g_ctx->current_time -= PT_TCP_TIMEOUT - 1;
    stage_bytes(p, C0, sizeof(C0));
    pt_messaging_process_tcp_data(g_ctx, p);

    p->last_tcp_activity = p->last_tcp_send = g_ctx->current_time + 2;
    g_script_n = g_script_cursor = 0;
    PT_Poll((PT_Context *)g_ctx);
    stage_bytes(p, C1, sizeof(C1));
    pt_messaging_process_tcp_data(g_ctx, p);
    CHECK(g_messages == 1, "delivered after a 7 s stall");

    g_ctx->platform_ops = saved;
    reset_all_peers();
}

static void on_msg_polls(PT_Peer *peer, unsigned char type,
                         const void *data, size_t len, void *ud)
{
    on_msg(peer, type, data, len, ud);
    PT_Poll((PT_Context *)g_ctx);
}

static void on_disc_polls(PT_Peer *peer, PT_DisconnectReason reason, void *ud)
{
    on_disc(peer, reason, ud);
    PT_Poll((PT_Context *)g_ctx);
}

/* PT_Poll from inside a callback does nothing: no message is delivered
   twice and no event is taken early. */
static void test_nested_poll_refused(void)
{
    PT_Context *pub = (PT_Context *)g_ctx;
    PT_PlatformOps *saved;
    PT_Peer_Internal *p;
    int i;

    printf("[nested_poll_refused]\n");
    saved = install_mock_ops();
    reset_all_peers();
    p = fresh_peer(PT_PEER_CONNECTED);
    reset_recorders();
    g_script_n = g_script_cursor = 0;
    for (i = 0; i < 2; i++) {
        g_script[g_script_n].type = PT_EVT_DATA;
        g_script[g_script_n].peer = p;
        g_script[g_script_n].bytes = MSG_HI;
        g_script[g_script_n].len = sizeof(MSG_HI);
        g_script_n++;
    }
    g_ctx->nest_warned = 0;
    g_log_want = "PT_Poll called from inside a callback";
    g_log_hits = 0;
    clog_set_network_sink(count_log, NULL);
    PT_OnMessage(pub, MSG_TYPE, on_msg_polls, NULL);
    PT_Poll(pub);
    PT_OnMessage(pub, MSG_TYPE, on_msg, NULL);
    CHECK(g_messages == 2, "two messages, each once");
    CHECK(g_log_hits == 1, "and one line saying why");

    PT_OnDisconnected(pub, on_disc_polls, NULL);
    g_script_n = g_script_cursor = 0;
    g_script[0].type = PT_EVT_DATA;
    g_script[0].peer = p;
    g_script[0].bytes = MSG_HI;
    g_script[0].len = sizeof(MSG_HI);
    g_script_n = 1;
    PT_Disconnect(pub, (PT_Peer *)p);
    PT_OnDisconnected(pub, on_disc, NULL);
    CHECK(g_script_cursor == 0, "nor inside PT_Disconnect");
    clog_set_network_sink(NULL, NULL);

    g_script_n = g_script_cursor = 0;
    g_ctx->platform_ops = saved;
    reset_all_peers();
}

/* A peer that connected before it was announced has no name: log lines give
   its address. */
static void test_log_names_unannounced_peer(void)
{
    PT_PlatformOps *saved;
    PT_Peer_Internal *p;

    printf("[log_names_unannounced_peer]\n");
    saved = install_mock_ops();
    reset_all_peers();
    p = fresh_peer(PT_PEER_CONNECTED);
    p->name[0] = '\0';
    strcpy(p->addr_str, "10.0.0.9");
    p->last_tcp_activity = p->last_udp = 1000;
    g_ctx->current_time = 1000 + PT_TCP_TIMEOUT + 1;
    g_log_want = "TCP timeout for 10.0.0.9";
    g_log_hits = 0;
    clog_set_network_sink(count_log, NULL);
    pt_check_peer_timeouts(g_ctx);
    clog_set_network_sink(NULL, NULL);
    CHECK(g_log_hits == 1, "the timeout names the address");
    g_ctx->platform_ops = saved;
    reset_all_peers();
}

/* Discovery is often stopped once a game starts, so nobody has been heard
   from for minutes: a dropped peer still gets redialled. */
static void test_redial_after_quiet_discovery(void)
{
    PT_PlatformOps *saved;
    PT_Peer_Internal *p;

    printf("[redial_after_quiet_discovery]\n");
    saved = install_mock_ops();
    reset_all_peers();
    reset_recorders();
    g_ctx->local_ip = 0x0A000001UL;
    p = fresh_peer(PT_PEER_CONNECTED);
    p->ip_addr = 0x0A000002UL;
    g_ctx->peer_count = 1;
    g_ctx->discovery_listening = 1;
    g_ctx->auto_mesh = 1;
    g_ctx->mesh_dial_timer = 0;
    g_ctx->current_time = 1000;
    p->last_seen = 1000 - 10 * PT_DISCOVERY_TIMEOUT;

    pt_handle_peer_disconnect(g_ctx, p, PT_TIMEOUT);
    pt_discovery_check_timeouts(g_ctx);
    CHECK(p->in_use && g_lost == 0, "not dropped from the list at once");
    pt_mesh_dial_sweep(g_ctx);
    CHECK(g_connect_calls == 1, "redialled");

    dial_at(p, 0);
    g_ctx->current_time += PT_DISCOVERY_TIMEOUT;
    pt_discovery_check_timeouts(g_ctx);
    CHECK(!p->in_use && g_lost == 1, "lost if it stays unheard of");

    g_ctx->auto_mesh = 0;
    g_ctx->discovery_listening = 0;
    g_ctx->platform_ops = saved;
    reset_all_peers();
}

static void test_discovery_timeout(void)
{
    PT_Peer_Internal *stale, *live;
    printf("[discovery_timeout]\n");

    reset_all_peers();
    g_ctx->discovery_listening = 1;

    stale = &g_ctx->peers[0];
    stale->in_use = 1;
    stale->state = PT_PEER_DISCOVERED;
    stale->ip_addr = 0x0A000009UL;
    strcpy(stale->name, "gone");
    stale->last_seen = 100;

    /* A CONNECTED peer must never be timed out by discovery. */
    live = &g_ctx->peers[1];
    live->in_use = 1;
    live->state = PT_PEER_CONNECTED;
    live->linked = 1;
    live->ip_addr = 0x0A00000AUL;
    live->last_seen = 100;

    /* one that called us and never announced has no time to run out */
    g_ctx->peers[2].in_use = 1;
    g_ctx->peers[2].state = PT_PEER_DISCOVERED;
    g_ctx->peers[2].ip_addr = 0x0A00000BUL;
    g_ctx->peers[2].last_seen = 0;

    reset_recorders();
    g_ctx->current_time = 100 + PT_DISCOVERY_TIMEOUT; /* 115 */
    pt_discovery_check_timeouts(g_ctx);
    CHECK(g_ctx->peers[2].in_use == 1, "never announced: not forgotten");

    CHECK(g_lost == 1, "on_peer_lost fired once");
    CHECK(stale->in_use == 0, "timed-out peer slot freed");
    CHECK(live->in_use == 1, "connected peer not timed out");

    reset_all_peers();
    g_ctx->discovery_listening = 0;
}

/* ------------------------------------------------------------------ */
/* Per-peer timeout sweep (pt_check_peer_timeouts, extracted from       */
/* PT_Poll so it is reachable without a real backend).  Each branch is  */
/* driven by hand-setting ctx->current_time relative to the peer's      */
/* timers, exactly as PT_Poll does after pt_platform_time().                 */
/* ------------------------------------------------------------------ */

static void test_peer_timeouts(void)
{
    PT_PlatformOps *saved;
    PT_Peer_Internal *p;
    printf("[peer_timeouts]\n");

    saved = install_mock_ops();

    /* --- connect timeout: a pending outbound that never completes --- */
    reset_all_peers();
    reset_recorders();
    p = &g_ctx->peers[0];
    p->in_use = 1;
    p->state = PT_PEER_DISCONNECTED;   /* connecting == connect_start > 0 */
    dial_at(p, 1000);
    p->platform_peer.tcp_fd = -1;
    strcpy(p->name, "slow");
    g_ctx->current_time = 1000 + PT_CONNECT_TIMEOUT;
    pt_check_peer_timeouts(g_ctx);
    CHECK(g_disconnect_calls == 1, "connect-timeout: backend disconnect called");
    CHECK(p->state == PT_PEER_DISCONNECTED, "connect-timeout: state stays DISCONNECTED");
    CHECK(p->dial != PT_DIAL_PENDING, "connect-timeout: the dial is over");
    CHECK(g_errors == 1 && g_last_error == PT_ERR_DIAL_FAILED,
          "connect-timeout: on_error fired");

    /* --- keepalive: connected, TX idle >= interval, RX recent --- */
    reset_all_peers();
    reset_recorders();
    p = &g_ctx->peers[0];
    p->in_use = 1;
    p->state = PT_PEER_CONNECTED;
    p->linked = 1;
    dial_at(p, 0);
    p->last_tcp_send = 1000;
    p->last_tcp_activity = 1000 + PT_KEEPALIVE_INTERVAL; /* recent RX */
    g_ctx->current_time = 1000 + PT_KEEPALIVE_INTERVAL;
    pt_check_peer_timeouts(g_ctx);
    CHECK(g_tcp_sends == 1, "keepalive: exactly one frame sent");
    CHECK(g_tcp_last_frame_len == PT_TCP_HEADER_SIZE + 6 &&
          g_tcp_last_frame[1] == 6 &&
          g_tcp_last_frame[2] == PT_MSG_TYPE_KEEPALIVE,
          "keepalive: a type-254 frame of six bytes");
    CHECK(g_disconnected == 0, "keepalive: peer not disconnected");

    /* --- inactivity: connected, no RX for PT_TCP_TIMEOUT --- */
    reset_all_peers();
    reset_recorders();
    p = &g_ctx->peers[0];
    p->in_use = 1;
    p->state = PT_PEER_CONNECTED;
    p->linked = 1;
    dial_at(p, 0);
    p->last_tcp_activity = 1000;
    p->last_tcp_send = 1000 + PT_TCP_TIMEOUT; /* recent TX: no keepalive due */
    p->platform_peer.tcp_fd = -1;
    strcpy(p->name, "silent");
    g_ctx->current_time = 1000 + PT_TCP_TIMEOUT;
    pt_check_peer_timeouts(g_ctx);
    CHECK(g_disconnected == 1, "inactivity: on_disconnected fired");
    CHECK(g_last_reason == PT_TIMEOUT, "inactivity: reason is TIMEOUT");

    /* the figure a game is told, written as a number on purpose */
    reset_all_peers();
    reset_recorders();
    p = fresh_peer(PT_PEER_CONNECTED);
    p->linked = 1;
    p->platform_peer.tcp_fd = -1;
    p->last_tcp_activity = p->last_tcp_send = 1000;
    g_ctx->current_time = 1000 + 7;
    pt_check_peer_timeouts(g_ctx);
    CHECK(g_disconnected == 0, "a link silent for 7 s is kept");
    g_ctx->current_time = 1000 + 8;
    pt_check_peer_timeouts(g_ctx);
    CHECK(g_disconnected == 1, "and one silent for 8 s is given up");

    /* dialled again later: what was last heard of him is new with the link */
    g_ctx->current_time = 1000 + 3 * PT_TCP_TIMEOUT;
    pt_complete_connect(g_ctx, p, 1);
    pt_check_peer_timeouts(g_ctx);
    CHECK(p->state == PT_PEER_CONNECTED && g_disconnected == 1,
          "redialled: the old silence does not count against the new link");

    g_ctx->platform_ops = saved;
    reset_all_peers();
}

/* A connected peer that was heard by TCP at 1000 and written to then. */
static PT_Peer_Internal *kept_peer(void)
{
    PT_Peer_Internal *p;

    reset_all_peers();
    reset_recorders();
    p = fresh_peer(PT_PEER_CONNECTED);
    p->ip_addr = 0x0A000005UL;
    p->last_tcp_activity = p->last_tcp_send = 1000;
    g_ctx->current_time = 1000;
    return p;
}

/* Six zero bytes go with a keepalive. */
static void test_keepalive_payload(void)
{
    static const unsigned char ZERO[PT_KEEPALIVE_SIZE] = { 0 };
    PT_PlatformOps *saved;
    PT_Peer_Internal *p;

    printf("[keepalive_payload]\n");
    saved = install_mock_ops();
    p = kept_peer();
    pt_messaging_send_keepalive(g_ctx, p);
    CHECK(g_tcp_last_frame[1] == PT_KEEPALIVE_SIZE &&
          memcmp(g_tcp_last_frame + PT_TCP_HEADER_SIZE, ZERO,
                 sizeof(ZERO)) == 0, "ours: six zero bytes");

    g_ctx->platform_ops = saved;
    reset_all_peers();
}

/* 1 if a keepalive is sent after quiet seconds of TCP silence. */
static int due_after(PT_Peer_Internal *p, unsigned long quiet)
{
    g_tcp_sends = 0;
    p->last_tcp_send = p->last_tcp_activity = 1000;
    g_ctx->current_time = 1000 + quiet;
    pt_check_peer_timeouts(g_ctx);
    return g_tcp_sends;
}

static void test_keepalive_sparse(void)
{
    PT_PlatformOps *saved;
    PT_Peer_Internal *p;

    printf("[keepalive_sparse]\n");
    saved = install_mock_ops();
    p = kept_peer();
    p->last_fast = 1000 + PT_KEEPALIVE_INTERVAL;
    CHECK(due_after(p, PT_KEEPALIVE_INTERVAL) == 0,
          "with fast messages going: not yet");
    p->last_fast = 1000 + PT_KEEPALIVE_SPARSE;
    CHECK(due_after(p, PT_KEEPALIVE_SPARSE) == 1, "but after five seconds");
    p->last_fast = 1000;
    CHECK(due_after(p, PT_KEEPALIVE_INTERVAL) == 1,
          "with them stopped: as before");

    /* a second call while connected: replaced only if the old link is
       quiet, and a peer's fast messages are not quiet */
    p = kept_peer();
    p->inbound = 1;
    g_ctx->current_time = 1000 + PT_KEEPALIVE_INTERVAL + 3;
    p->last_udp = g_ctx->current_time;
    CHECK(incoming_from(p->ip_addr, &p->platform_peer) == NULL,
          "a peer heard by fast messages keeps its link");
    p->last_udp = g_ctx->current_time - (PT_KEEPALIVE_INTERVAL + 1);
    CHECK(incoming_from(p->ip_addr, &p->platform_peer) == NULL,
          "heard as long ago as two keepalives may be apart");
    p->last_udp = 0;
    CHECK(incoming_from(p->ip_addr, &p->platform_peer) != NULL,
          "a peer silent by both has restarted");

    p = kept_peer();
    TAKEN(PT_Send((PT_Context *)g_ctx, (PT_Peer *)p, MSG_TYPE, "hi", 2));
    CHECK(p->last_tcp_send == g_ctx->current_time,
          "what went out on the stream counts as sent now");
    PT_RegisterMessage((PT_Context *)g_ctx, MSG_TYPE, PT_FAST);
    TAKEN(PT_Send((PT_Context *)g_ctx, (PT_Peer *)p, MSG_TYPE, "hi", 2));
    CHECK(p->last_fast == g_ctx->current_time, "and so does a fast one");
    PT_RegisterMessage((PT_Context *)g_ctx, MSG_TYPE, PT_RELIABLE);

    g_ctx->platform_ops = saved;
    reset_all_peers();
}

static void test_udp_keeps_link(void)
{
    PT_PlatformOps *saved;
    PT_Peer_Internal *p;
    printf("[udp_keeps_link]\n");

    saved = install_mock_ops();

    /* --- lossy link: TCP silent, fast messages still arriving --- */
    reset_all_peers();
    reset_recorders();
    p = &g_ctx->peers[0];
    p->in_use = 1;
    p->state = PT_PEER_CONNECTED;
    p->linked = 1;
    dial_at(p, 0);
    p->ip_addr = 0x0A000005UL;
    p->last_tcp_activity = 1000;
    p->last_tcp_send = 1000 + PT_TCP_STALLED;
    p->platform_peer.tcp_fd = -1;
    strcpy(p->name, "lossy");
    {
        static const unsigned char FAST[] = { 0, 1, 0x10, 0x55 };
        g_ctx->current_time = 1000 + PT_TCP_STALLED - 1;
        pt_messaging_process_udp_data(g_ctx, FAST, sizeof(FAST),
                                      0x0A000005UL);
    }
    pt_check_peer_timeouts(g_ctx);
    CHECK(g_disconnected == 0, "lossy: kept while fast messages arrive");
    g_ctx->current_time = 1000 + PT_TCP_STALLED;
    pt_check_peer_timeouts(g_ctx);
    CHECK(g_disconnected == 1, "lossy: dropped once TCP is stalled for good");

    /* --- fast messages stopped too --- */
    reset_all_peers();
    reset_recorders();
    p = &g_ctx->peers[0];
    p->in_use = 1;
    p->state = PT_PEER_CONNECTED;
    p->linked = 1;
    dial_at(p, 0);
    p->last_tcp_activity = 1000;
    p->last_udp = 1002;
    p->last_tcp_send = 1002 + PT_TCP_TIMEOUT;
    p->platform_peer.tcp_fd = -1;
    strcpy(p->name, "gone");
    g_ctx->current_time = 1002 + PT_TCP_TIMEOUT - 1;
    pt_check_peer_timeouts(g_ctx);
    CHECK(g_disconnected == 0, "gone: still within the time after the last one");
    g_ctx->current_time = 1002 + PT_TCP_TIMEOUT;
    pt_check_peer_timeouts(g_ctx);
    CHECK(g_disconnected == 1, "gone: dropped when both are silent");

    /* --- healthy peer: every timer recent, nothing fires --- */
    reset_all_peers();
    reset_recorders();
    p = &g_ctx->peers[0];
    p->in_use = 1;
    p->state = PT_PEER_CONNECTED;
    p->linked = 1;
    dial_at(p, 0);
    p->last_tcp_send = 1000;
    p->last_tcp_activity = 1000;
    g_ctx->current_time = 1001; /* 1s later -- nothing is due */
    pt_check_peer_timeouts(g_ctx);
    CHECK(g_tcp_sends == 0, "healthy: no keepalive sent");
    CHECK(g_disconnected == 0 && g_disconnect_calls == 0,
          "healthy: no disconnect");

    g_ctx->platform_ops = saved;
    reset_all_peers();
}

/* ------------------------------------------------------------------ */
/* POSIX backend: partial TCP send                                      */
/* ------------------------------------------------------------------ */

/* What the real sender cuts into chunks, the real receiver puts together:
   the largest message, to the last byte. */
static void test_full_message_round_trip(void)
{
    static unsigned char big[PT_MAX_MESSAGE_SIZE];
    PT_PlatformOps *saved = install_mock_ops();
    PT_Peer_Internal *p;
    size_t i, n;

    printf("[full_message_round_trip]\n");
    for (i = 0; i < sizeof(big); i++) big[i] = (unsigned char)(i * 7 + i / 251);
    reset_all_peers();
    g_ctx->message_types[MSG_TYPE] = PT_RELIABLE;
    p = fresh_peer(PT_PEER_CONNECTED);
    g_ctx->peer_count = 1;
    g_wire_len = 0;
    g_wire_on = 1;
    CHECK(PT_Send((PT_Context *)g_ctx, (PT_Peer *)p, MSG_TYPE, big,
                  sizeof(big)) == PT_OK && p->txq_len == 0, "sent whole");
    g_wire_on = 0;
    CHECK(g_wire_len > sizeof(big) + PT_TCP_HEADER_SIZE, "as chunks");

    reset_recorders();
    for (i = 0; i < g_wire_len; i += n) {
        n = p->tcp_recv_size - p->tcp_recv_len;
        if (n > g_wire_len - i) n = g_wire_len - i;
        feed_bytes(p, g_wire + i, n);
        if (n == 0) break;
    }
    CHECK(g_messages == 1 && g_errors == 0 && g_last_msg_len == sizeof(big),
          "4096 bytes are received");
    CHECK(memcmp(g_last_msg, big, sizeof(big)) == 0, "every one of them");
    g_ctx->platform_ops = saved;
    reset_all_peers();
}

/* A send() that stalls part-way reports how far it got, so the core can
   resume there; a broken socket reports -1.  Neither may leave the core
   guessing where the stream stands. */
static void test_posix_partial_send_reports_count(void)
{
    static unsigned char big[1 << 20];
    PT_Peer_Internal *p = fresh_peer(PT_PEER_CONNECTED);
    PT_PlatformOps *posix = posix_get_ops();
    int sv[2];
    long took;

    printf("[posix_partial_send_reports_count]\n");
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0) {
        CHECK(0, "socketpair");
        return;
    }
    fcntl(sv[0], F_SETFL, fcntl(sv[0], F_GETFL, 0) | O_NONBLOCK);
#ifdef SO_NOSIGPIPE
    {
        int on = 1;     /* as the backend does for its own links */
        setsockopt(sv[0], SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof(on));
    }
#endif
    p->platform_peer.tcp_fd = sv[0];

    took = posix->tcp_send(g_ctx, p, big, sizeof(big));
    CHECK(took > 0 && took < (long)sizeof(big), "partial count returned");
    took = posix->tcp_send(g_ctx, p, big, sizeof(big));
    CHECK(took == 0, "full buffer takes nothing");
    close(sv[1]);
    took = posix->tcp_send(g_ctx, p, big, sizeof(big));
    CHECK(took == -1, "broken link reported");

    close(sv[0]);
    p->platform_peer.tcp_fd = -1;
}

/* select() cannot watch an fd >= FD_SETSIZE: FD_SET on one is a stack
   buffer overflow.  The backend must refuse to hand such an fd to the
   select loop (fail the connect, close the socket). */
static void test_posix_fd_beyond_setsize(void)
{
    struct rlimit rl;
    int held[FD_SETSIZE + 8];
    int nheld = 0, fd, i;
    PT_Peer_Internal *p = fresh_peer(PT_PEER_DISCONNECTED);
    PT_PlatformOps *posix = posix_get_ops();
    PT_Status st;

    printf("[posix_fd_beyond_setsize]\n");
    if (getrlimit(RLIMIT_NOFILE, &rl) != 0 ||
        (rl.rlim_max != RLIM_INFINITY && rl.rlim_max < FD_SETSIZE + 16)) {
        printf("  skip: cannot raise RLIMIT_NOFILE above FD_SETSIZE\n");
        return;
    }
    rl.rlim_cur = FD_SETSIZE + 16;
    if (setrlimit(RLIMIT_NOFILE, &rl) != 0) {
        printf("  skip: setrlimit failed\n");
        return;
    }

    /* Occupy every fd below FD_SETSIZE so the next socket() lands above. */
    while ((fd = dup(0)) >= 0 && fd < FD_SETSIZE && nheld < FD_SETSIZE)
        held[nheld++] = fd;
    if (fd >= 0) close(fd);

    p->ip_addr = htonl(0x7F000001UL);
    st = posix->tcp_connect(g_ctx, p);
    CHECK(st != PT_OK, "connect refused when the socket would exceed FD_SETSIZE");
    CHECK(p->platform_peer.tcp_fd < 0, "no fd adopted by the peer");

    for (i = 0; i < nheld; i++) close(held[i]);
}

/* PT_DebugSend clamps the message to its 256-byte buffer.  The clamp
   compared (int)len, so a size_t above INT_MAX could truncate to a small or
   negative int, skip the clamp and memcpy gigabytes into the buffer. */
static void test_debug_send_huge_len(void)
{
    PT_PlatformOps *saved = install_mock_ops();
    char *msg;
    size_t huge = ((size_t)1 << 16) << 16;  /* 4 GB; 0 where size_t is 32 */
    printf("[debug_send_huge_len]\n");

    if (sizeof(size_t) < 8) {
        printf("  skip: 32-bit size_t\n");
        g_ctx->platform_ops = saved;
        return;
    }
    msg = (char *)malloc(huge + 16);
    if (!msg) {
        printf("  skip: cannot reserve 4GB of address space\n");
        g_ctx->platform_ops = saved;
        return;
    }
    memset(msg, 'x', 64);
    g_ctx->debug_port = 7356;
    reset_recorders();

    PT_DebugSend((PT_Context *)g_ctx, msg, huge + 10);  /* (int) cast = 10 */
    CHECK(g_udp_broadcasts == 1, "debug message sent");
    CHECK(g_udp_last_len <= 256, "length clamped to the debug buffer");

    g_ctx->debug_port = 0;
    free(msg);
    g_ctx->platform_ops = saved;
}

/* ------------------------------------------------------------------ */
/* Clock stepping backwards (POSIX time() is wall-clock)                */
/* ------------------------------------------------------------------ */

/* Every timer compares "now - stamp" in unsigned arithmetic.  If the clock
   steps back, now < stamp and the subtraction wraps to ~4e9, which would
   instantly time out every peer, drop every connection and fire keepalives.
   A backwards step must read as "no time elapsed", and timers armed in the
   future must not leave discovery / auto-mesh silent until the clock
   catches up. */
static void test_clock_step_back(void)
{
    PT_PlatformOps *saved;
    PT_Peer_Internal *p;
    printf("[clock_step_back]\n");
    saved = install_mock_ops();

    /* discovery timeout */
    reset_all_peers();
    reset_recorders();
    p = &g_ctx->peers[0];
    p->in_use = 1; p->state = PT_PEER_DISCOVERED; p->ip_addr = 1;
    p->last_seen = 1000;
    g_ctx->peer_count = 1;
    g_ctx->discovery_listening = 1;
    g_ctx->current_time = 999;
    pt_discovery_check_timeouts(g_ctx);
    CHECK(g_lost == 0 && p->in_use == 1, "discovery: peer not lost on clock step");
    g_ctx->discovery_listening = 0;

    /* connect timeout / keepalive / inactivity timeout */
    reset_all_peers();
    reset_recorders();
    p = &g_ctx->peers[0];
    p->in_use = 1; p->state = PT_PEER_CONNECTED;
    p->linked = 1;
    dial_at(p, 1000);
    p->last_tcp_send = 1000;
    p->last_tcp_activity = 1000;
    g_ctx->current_time = 990;
    pt_check_peer_timeouts(g_ctx);
    CHECK(g_disconnect_calls == 0 && g_disconnected == 0 && g_errors == 0,
          "peer sweep: no connect timeout on clock step");

    /* keepalive in isolation (no dial in flight) */
    reset_all_peers();
    reset_recorders();
    p = &g_ctx->peers[0];
    p->in_use = 1; p->state = PT_PEER_CONNECTED;
    p->linked = 1;
    p->last_tcp_send = 1000;
    p->last_tcp_activity = 1000;
    g_ctx->current_time = 990;
    pt_check_peer_timeouts(g_ctx);
    CHECK(g_tcp_sends == 0, "peer sweep: no spurious keepalive");
    CHECK(g_disconnected == 0, "peer sweep: no spurious inactivity timeout");

    /* auto-mesh timer armed in the future must re-arm, not stall */
    reset_all_peers();
    reset_recorders();
    g_ctx->local_ip = 0x0A000002UL;
    p = &g_ctx->peers[0];
    p->in_use = 1; p->state = PT_PEER_DISCOVERED;
    p->ip_addr = 0x0A000003UL; dial_at(p, 0);
    g_ctx->peer_count = 1;
    g_ctx->auto_mesh = 1;
    g_ctx->current_time = 100;
    g_ctx->mesh_dial_timer = 100 + 3600;
    pt_mesh_dial_sweep(g_ctx);
    CHECK(g_connect_calls == 1, "auto-mesh: dials after clock stepped back");
    g_ctx->auto_mesh = 0;

    /* discovery broadcast timer armed in the future must re-arm too */
    reset_all_peers();
    reset_recorders();
    g_script_n = 0; g_script_cursor = 0;
    g_ctx->discovery_active = 1;
    g_ctx->discovery_timer = (unsigned long)-1 / 2;   /* far ahead of time(NULL) */
    PT_Poll((PT_Context *)g_ctx);
    CHECK(g_udp_broadcasts == 1, "discovery: announce sent after clock stepped back");
    g_ctx->discovery_active = 0;

    g_ctx->platform_ops = saved;
    reset_all_peers();
}

/* The fixed-interval timer shared by discovery broadcast and auto-mesh. */
static void test_interval_due(void)
{
    unsigned long next;
    printf("[interval_due]\n");

    next = 0;
    CHECK(pt_interval_due(&next, 100, 50) == 1, "interval: unarmed timer is due");
    CHECK(next == 150, "interval: re-armed to now + interval");
    CHECK(pt_interval_due(&next, 149, 50) == 0, "interval: not due early");
    CHECK(next == 150, "interval: early poll leaves timer alone");
    CHECK(pt_interval_due(&next, 150, 50) == 1, "interval: due exactly at deadline");
    CHECK(next == 200, "interval: re-armed after deadline");
    next = 100 + 50 + 1;                      /* armed beyond one interval ahead */
    CHECK(pt_interval_due(&next, 100, 50) == 1, "interval: clock step back re-arms");
    CHECK(next == 150, "interval: step-back timer restarts from now");
    next = 150;                               /* exactly one interval ahead: not a step */
    CHECK(pt_interval_due(&next, 100, 50) == 0, "interval: one interval ahead is legitimate");
}

/* After a backwards step the stored stamps are in the future.  PT_ELAPSED
   reads that as 0, so without a clamp every timer would freeze for as long
   as the step (here 100 s).  Each sweep must pull a future stamp back to
   now so a stall lasts at most one interval. */
static void test_clock_step_back_recovers(void)
{
    PT_PlatformOps *saved;
    PT_Peer_Internal *p;
    printf("[clock_step_back_recovers]\n");
    saved = install_mock_ops();

    /* idle link: keepalive within one interval, dead peer times out */
    reset_all_peers();
    reset_recorders();
    p = &g_ctx->peers[0];
    p->in_use = 1; p->state = PT_PEER_CONNECTED;
    p->linked = 1;
    p->last_tcp_send = 1000;
    p->last_tcp_activity = 1000;
    g_ctx->peer_count = 1;
    g_ctx->current_time = 900;                 /* clock stepped back 100 s */
    pt_check_peer_timeouts(g_ctx);
    CHECK(g_tcp_sends == 0 && g_disconnected == 0, "step back: quiet at once");
    g_ctx->current_time = 900 + PT_KEEPALIVE_INTERVAL;
    pt_check_peer_timeouts(g_ctx);
    CHECK(g_tcp_sends == 1, "step back: keepalive within one interval");
    g_ctx->current_time = 900 + PT_TCP_TIMEOUT;
    pt_check_peer_timeouts(g_ctx);
    CHECK(g_disconnected == 1 && g_last_reason == PT_TIMEOUT,
          "step back: dead peer still times out");

    /* in-flight dial still times out */
    reset_all_peers();
    reset_recorders();
    p = &g_ctx->peers[0];
    p->in_use = 1; p->state = PT_PEER_DISCOVERED;
    dial_at(p, pt_platform_time() + 1000);  /* ahead of the clock */
    g_ctx->current_time = p->connect_start - 100;
    pt_check_peer_timeouts(g_ctx);
    g_ctx->current_time += PT_CONNECT_TIMEOUT;
    pt_check_peer_timeouts(g_ctx);
    CHECK(g_disconnect_calls == 1 && p->dial != PT_DIAL_PENDING,
          "step back: dial still times out");

    /* discovery: silent peer is still lost */
    reset_all_peers();
    reset_recorders();
    p = &g_ctx->peers[0];
    p->in_use = 1; p->state = PT_PEER_DISCOVERED; p->ip_addr = 1;
    p->last_seen = 1000;
    strcpy(p->name, "Ben");     /* a discovered peer has one */
    g_ctx->peer_count = 1;
    g_ctx->discovery_listening = 1;
    g_ctx->current_time = 900;
    pt_discovery_check_timeouts(g_ctx);
    CHECK(g_lost == 0, "step back: peer kept at once");
    g_ctx->current_time = 900 + PT_DISCOVERY_TIMEOUT;
    pt_discovery_check_timeouts(g_ctx);
    CHECK(g_lost == 1 && p->in_use == 0, "step back: silent peer still lost");
    g_ctx->discovery_listening = 0;

    g_ctx->platform_ops = saved;
    reset_all_peers();
}

/* ------------------------------------------------------------------ */
/* TCP send error paths.  The mock tcp_send is configured to fail so    */
/* PT_Send's failure propagation and chunked-send abort -- previously   */
/* reachable only via a real backend -- can be verified directly.       */
/* ------------------------------------------------------------------ */

#define TCP_TYPE 11  /* a PT_RELIABLE type registered just for these tests */

static void test_send_error_paths(void)
{
    PT_PlatformOps *saved;
    PT_Peer_Internal *p;
    unsigned char big[64];
    size_t orig_size;
    PT_Status st;
    int i;
    printf("[send_error_paths]\n");

    for (i = 0; i < (int)sizeof(big); i++) big[i] = (unsigned char)i;

    saved = install_mock_ops();
    g_ctx->message_types[TCP_TYPE] = PT_RELIABLE;
    orig_size = g_ctx->peers[0].tcp_send_size;

    /* --- broken link propagates, timer untouched, peer reported --- */
    reset_all_peers();
    reset_recorders();
    p = &g_ctx->peers[0];
    p->in_use = 1;
    p->state = PT_PEER_CONNECTED;
    p->linked = 1;
    pt_peer_reset_rx(p);
    p->last_tcp_send = 5;
    g_tcp_send_fail = 1;
    st = PT_Send((PT_Context *)g_ctx, (PT_Peer *)p, TCP_TYPE, "hi", 2);
    CHECK(st == PT_ERR_SEND_FAILED, "broken link: failure propagated");
    CHECK(g_tcp_sends == 1, "broken link: exactly one attempt");
    CHECK(p->last_tcp_send == 5,
          "broken link: last_tcp_send NOT advanced on failure");
    PT_Poll((PT_Context *)g_ctx);
    CHECK(p->state == PT_PEER_DISCONNECTED && g_disconnected == 1,
          "broken link: peer reported disconnected");

    /* --- a transport that takes part is offered the rest, in order --- */
    reset_all_peers();
    reset_recorders();
    p = &g_ctx->peers[0];
    p->in_use = 1;
    p->state = PT_PEER_CONNECTED;
    p->linked = 1;
    pt_peer_reset_rx(p);
    g_tcp_window = 3;
    st = PT_Send((PT_Context *)g_ctx, (PT_Peer *)p, TCP_TYPE, big, 10);
    CHECK(st == PT_OK, "partial: accepted");
    CHECK(p->txq_len == 11, "partial: remainder queued");
    g_tcp_window = -1;
    pt_txq_flush(g_ctx, p);
    CHECK(p->txq_len == 0 && g_tcp_last_frame_len == 11 &&
          g_tcp_last_frame[0] == 0, "partial: remainder sent");

    /* --- chunked send: all chunks queued, CHUNK flag + total set --- */
    reset_all_peers();
    reset_recorders();
    p = &g_ctx->peers[0];
    p->in_use = 1;
    p->state = PT_PEER_CONNECTED;
    p->linked = 1;
    pt_peer_reset_rx(p);
    p->tcp_send_size = 20;             /* max_chunk_payload = 12 -> 3 chunks/30B */
    st = PT_Send((PT_Context *)g_ctx, (PT_Peer *)p, TCP_TYPE, big, 30);
    CHECK(st == PT_OK, "chunked ok: PT_Send succeeded");
    CHECK(g_tcp_last_frame_len == 3 * PT_TCP_CHUNK_HEADER + 30,
          "chunked ok: 3 chunks for 30 bytes @ 12/chunk");
    CHECK((g_tcp_last_frame[43] & PT_CHUNK_FLAG) != 0,
          "chunked ok: last frame carries the CHUNK flag");
    CHECK(g_tcp_last_frame[47] == 3, "chunked ok: total-chunks field == 3");

    g_ctx->peers[0].tcp_send_size = orig_size;
    g_ctx->message_types[TCP_TYPE] = PT_FAST;
    g_ctx->platform_ops = saved;
    reset_all_peers();
}

/* ------------------------------------------------------------------ */
/* main                                                                */
/* ------------------------------------------------------------------ */

/* A host with two interfaces must ignore its own broadcasts from either
   and judge dial direction by the address facing the peer. */
static void test_multi_homed(void)
{
    unsigned char pkt[PT_DISCOVERY_MAX];
    PT_Peer_Internal *p;
    unsigned long first = inet_addr("10.0.0.5");
    unsigned long second = inet_addr("192.168.7.5");
    unsigned long peer_ip = inet_addr("192.168.7.3");
    int saved_count = g_ctx->own_count;
    int len;

    printf("[multi_homed]\n");
    reset_all_peers();
    g_ctx->local_ip = first;
    g_ctx->own_ip[0] = first;
    g_ctx->own_mask[0] = inet_addr("255.255.255.0");
    g_ctx->own_ip[1] = second;
    g_ctx->own_mask[1] = inet_addr("255.255.255.0");
    g_ctx->own_count = 2;

    memcpy(pkt, "PTLK", 4);
    pkt[4] = PT_WIRE_VERSION;
    pkt[5] = 0;
    pkt[PT_DISCOVERY_RUN] = 1;
    memcpy(pkt + PT_DISCOVERY_HEADER, "me", 3);
    len = PT_DISCOVERY_HEADER + 3;
    heard(pkt, (size_t)len, second);
    CHECK(PT_GetPeerCount((PT_Context *)g_ctx) == 0,
          "own second address ignored");

    p = fresh_peer(PT_PEER_CONNECTED);
    p->ip_addr = peer_ip;
    CHECK(PT_ShouldInitiate((PT_Context *)g_ctx, (PT_Peer *)p) == 0,
          "dial direction uses the address on the peer's subnet");
    CHECK(PT_GetPeerRank((PT_Context *)g_ctx, NULL) == 1,
          "rank uses it too");

    g_ctx->own_count = saved_count;
    reset_all_peers();
}

/* The same address connecting again after silence is a restarted peer, not
   a duplicate. */
static void test_restarted_peer(void)
{
    PT_PlatformOps *saved;
    PT_PlatformPeer incoming;
    PT_Peer_Internal *p;

    printf("[restarted_peer]\n");
    reset_all_peers();
    reset_recorders();
    p = fresh_peer(PT_PEER_CONNECTED);
    p->ip_addr = inet_addr("10.0.0.9");
    p->inbound = 1;
    p->platform_peer.tcp_fd = 7;
    p->last_tcp_activity = 100;
    g_ctx->peer_count = 1;
    g_ctx->current_time = 100 + PT_KEEPALIVE_INTERVAL + 2;
    saved = install_mock_ops();
    memset(&incoming, 0, sizeof(incoming));
    incoming.tcp_fd = 42;
    CHECK(incoming_from(p->ip_addr, &incoming) == p,
          "new connection adopted");
    g_ctx->platform_ops = saved;
    CHECK(g_disconnected == 1 && g_disconnect_calls == 1,
          "old one reported and closed");
    CHECK(p->state == PT_PEER_CONNECTED && p->platform_peer.tcp_fd == 42,
          "connected on the new transport");
    reset_all_peers();
}

/* A peer that renames itself is listed under its new name. */
static void test_peer_changes_name(void)
{
    unsigned char pkt[PT_DISCOVERY_MAX];
    PT_Peer_Internal *p;
    size_t len;

    printf("[peer_changes_name]\n");
    reset_all_peers();
    len = build_discovery(pkt, PT_WIRE_VERSION, PT_DISCOVERY_FLAG_ANNOUNCE,
                          "Bob");
    heard(pkt, len, 0x0A000009UL);
    len = build_discovery(pkt, PT_WIRE_VERSION, PT_DISCOVERY_FLAG_ANNOUNCE,
                          "Robert");
    heard(pkt, len, 0x0A000009UL);
    p = pt_find_peer_by_ip(g_ctx, 0x0A000009UL);
    CHECK(p && !strcmp(PT_GetPeerName((PT_Peer *)p), "Robert"), "new name");
    reset_all_peers();
}

/* A debug line names the program and the address it has at that moment. */
static void test_debug_line_follows_name_and_address(void)
{
    unsigned long saved_ip = g_ctx->local_ip;
    PT_PlatformOps *saved = install_mock_ops();
    char was[PT_NAME_MAX + 1];

    printf("[debug_line_follows_name_and_address]\n");
    reset_all_peers();
    memcpy(was, g_ctx->name, sizeof(was));
    PT_StartDebugBroadcast((PT_Context *)g_ctx, 0);
    CHECK(g_ctx->debug_port == PT_DEBUG_PORT, "the default port");
    PT_SetName((PT_Context *)g_ctx, "Ann");
    g_ctx->local_ip = inet_addr("203.0.113.9");
    reset_recorders();
    PT_DebugSend((PT_Context *)g_ctx, "hi", 2);
    CHECK(g_udp_last_len == 21 &&
          memcmp(g_udp_last, "[Ann@203.0.113.9] hi\n", 21) == 0 &&
          g_udp_last_port == PT_DEBUG_PORT, "name and address of now");
    PT_StopDebugBroadcast((PT_Context *)g_ctx);
    reset_recorders();
    PT_DebugSend((PT_Context *)g_ctx, "hi", 2);
    CHECK(g_udp_broadcasts == 0, "silent once stopped");

    g_ctx->local_ip = saved_ip;
    PT_SetName((PT_Context *)g_ctx, was);
    g_ctx->platform_ops = saved;
}

/* An interface list, a default route and a record of where datagrams went,
   in place of the system's while g_fake_net is set. */
typedef struct {
    const char *ip;
    unsigned int flags;
} FakeIf;

#define LAN_IF (IFF_UP | IFF_RUNNING | IFF_BROADCAST)
#define VPN_IF (IFF_UP | IFF_RUNNING | IFF_POINTOPOINT)

static const FakeIf TWO_SUBNETS[] = {
    {"192.0.2.10", LAN_IF}, {"192.0.2.11", LAN_IF}, {"198.51.100.5", LAN_IF}};

static int g_fake_net, g_sent_to_count;
static unsigned long g_sent_to[16];
static const FakeIf *g_ifs = TWO_SUBNETS;
static int g_if_count = 3;
static const char *g_route;         /* default route's address; NULL none */

int getifaddrs(struct ifaddrs **list)
{
    static struct ifaddrs ifa[3];
    static struct sockaddr_in addr[3], mask;
    static char name[] = "fake0";
    int (*real)(struct ifaddrs **);
    int i;

    if (!g_fake_net) {
        *(void **)&real = dlsym(RTLD_NEXT, "getifaddrs");
        return real(list);
    }
    mask.sin_family = AF_INET;
    mask.sin_addr.s_addr = inet_addr("255.255.255.0");
#if defined(__APPLE__) || defined(__FreeBSD__) || defined(__OpenBSD__) || \
    defined(__NetBSD__)
    /* as BSD gives it: ended after the last byte that is set */
    mask.sin_len = (unsigned char)(offsetof(struct sockaddr_in, sin_addr) + 3);
#endif
    for (i = 0; i < g_if_count; i++) {
        addr[i].sin_family = AF_INET;
        addr[i].sin_addr.s_addr = inet_addr(g_ifs[i].ip);
        ifa[i].ifa_next = i + 1 < g_if_count ? &ifa[i + 1] : NULL;
        ifa[i].ifa_name = name;
        ifa[i].ifa_flags = g_ifs[i].flags;
        ifa[i].ifa_addr = (struct sockaddr *)&addr[i];
        ifa[i].ifa_netmask = (struct sockaddr *)&mask;
    }
    *list = g_if_count ? ifa : NULL;
    return 0;
}

void freeifaddrs(struct ifaddrs *list)
{
    void (*real)(struct ifaddrs *);
    if (g_fake_net) return;
    *(void **)&real = dlsym(RTLD_NEXT, "freeifaddrs");
    real(list);
}

ssize_t sendto(int fd, const void *data, size_t len, int flags,
               const struct sockaddr *to, socklen_t tolen)
{
    ssize_t (*real)(int, const void *, size_t, int,
                    const struct sockaddr *, socklen_t);

    if (g_fake_net) {
        struct sockaddr_in in;
        memcpy(&in, to, sizeof(in));
        if (g_sent_to_count < 16) {
            g_sent_to[g_sent_to_count++] = in.sin_addr.s_addr;
        }
        return (ssize_t)len;
    }
    *(void **)&real = dlsym(RTLD_NEXT, "sendto");
    return real(fd, data, len, flags, to, tolen);
}

/* The POSIX backend finds the default route with connect and getsockname. */
int connect(int fd, const struct sockaddr *to, socklen_t tolen)
{
    int (*real)(int, const struct sockaddr *, socklen_t);

    if (g_fake_net) {
        if (g_route) return 0;
        errno = ENETUNREACH;
        return -1;
    }
    *(void **)&real = dlsym(RTLD_NEXT, "connect");
    return real(fd, to, tolen);
}

int getsockname(int fd, struct sockaddr *name, socklen_t *len)
{
    int (*real)(int, struct sockaddr *, socklen_t *);

    if (g_fake_net) {
        struct sockaddr_in in;
        memset(&in, 0, sizeof(in));
        in.sin_family = AF_INET;
        in.sin_addr.s_addr = inet_addr(g_route);
        memcpy(name, &in, sizeof(in));
        return 0;
    }
    *(void **)&real = dlsym(RTLD_NEXT, "getsockname");
    return real(fd, name, len);
}

/* Two hosts that CI has and a long-running Linux does not, for the ctest
   entries that ask for them: PT_SEAM_ONE_LOOPBACK, no 127.0.0.2 (as on Mac
   OS X); and on Linux PT_SEAM_CLOCK=n, a clock that started n seconds ago,
   again from 0 after the last second a classic Mac counts. */
int bind(int fd, const struct sockaddr *at, socklen_t len)
{
    static int (*real)(int, const struct sockaddr *, socklen_t);
    struct sockaddr_in in;

    if (!real) *(void **)&real = dlsym(RTLD_NEXT, "bind");
    if (at->sa_family == AF_INET && getenv("PT_SEAM_ONE_LOOPBACK")) {
        memcpy(&in, at, sizeof(in));
        if ((ntohl(in.sin_addr.s_addr) >> 24) == 127 &&
            ntohl(in.sin_addr.s_addr) != INADDR_LOOPBACK) {
            errno = EADDRNOTAVAIL;
            return -1;
        }
    }
    return real(fd, at, len);
}

/* Seconds a test has let pass without sleeping.  Mac OS X reads another
   clock, so there it does nothing: a runner has been up long enough. */
static unsigned long g_seam_later;

#ifdef __linux__
#define MAC_LAST_SECOND 71582788UL      /* TickCount() / 60 before it wraps */

int clock_gettime(clockid_t id, struct timespec *ts)
{
    static int (*real)(clockid_t, struct timespec *);
    static time_t first;
    const char *start = getenv("PT_SEAM_CLOCK");
    int result;

    /* A 32-bit glibc with a 64-bit time_t gives this function another name:
       the plain one fills the old, shorter timespec. */
    if (!real) {
        *(void **)&real = dlsym(RTLD_NEXT, sizeof(time_t) > sizeof(long)
                                ? "__clock_gettime64" : "clock_gettime");
    }
    result = real(id, ts);
    if (result != 0 || id != CLOCK_MONOTONIC) return result;
    if (start) {
        if (!first) first = ts->tv_sec;
        ts->tv_sec = (time_t)((strtoul(start, NULL, 10) +
                               (unsigned long)(ts->tv_sec - first)) %
                              (MAC_LAST_SECOND + 1));
    }
    ts->tv_sec += (time_t)g_seam_later;
    return result;
}
#endif

/* One discovery broadcast on a host with these interfaces. */
static void broadcast_on(const FakeIf *ifs, int count, const char *route)
{
    g_ifs = ifs;
    g_if_count = count;
    g_route = route;
    g_sent_to_count = 0;
    g_fake_net = 1;
    pt_discovery_broadcast(g_ctx);
    g_fake_net = 0;
    g_ifs = TWO_SUBNETS;
    g_if_count = 3;
    g_route = NULL;
}

static int sends_to(const char *ip)
{
    int i, n = 0;
    for (i = 0; i < g_sent_to_count; i++) {
        n += g_sent_to[i] == inet_addr(ip);
    }
    return n;
}

/* Two interfaces on one subnet: one broadcast there, not two. */
static void test_one_broadcast_per_subnet(void)
{
    printf("[one_broadcast_per_subnet]\n");
    reset_all_peers();
    broadcast_on(TWO_SUBNETS, 3, NULL);
    CHECK(sends_to("192.0.2.255") == 1, "the shared subnet once");
    CHECK(sends_to("198.51.100.255") == 1, "the other one too");
    pt_discovery_broadcast(g_ctx);      /* back to the real addresses */
}

/* Who am I: what the peers see, whatever the default route says, and nothing
   at all with no network. */
static void test_local_address(void)
{
    static const FakeIf vpn[] = {{"100.64.0.9", VPN_IF}, {"10.0.0.2", LAN_IF}};
    static const FakeIf only_vpn[] = {{"100.64.0.9", VPN_IF}};
    static const FakeIf two[] = {{"10.0.0.2", LAN_IF}, {"198.51.100.5", LAN_IF}};
    PT_Context *pub = (PT_Context *)g_ctx;
    PT_Peer_Internal *far, *near;

    printf("[local_address]\n");
    reset_all_peers();
    broadcast_on(vpn, 2, "100.64.0.9");
    CHECK(PT_GetLocalIP(pub, NULL) == 0x0A000002UL &&
          strcmp(PT_GetLocalAddress(pub), "10.0.0.2") == 0,
          "the LAN's, not the VPN's");
    broadcast_on(only_vpn, 1, "100.64.0.9");
    CHECK(PT_GetLocalIP(pub, NULL) == 0x64400009UL, "a VPN alone will do");
    broadcast_on(two, 0, NULL);
    CHECK(g_sent_to_count == 0, "nothing is announced without an address");
    CHECK(PT_GetLocalIP(pub, NULL) == 0 && PT_GetLocalIP(NULL, NULL) == 0 &&
          PT_GetLocalAddress(pub)[0] == '\0', "0 and \"\" with no network");

    far = fresh_peer(PT_PEER_DISCOVERED);
    far->ip_addr = htonl(0x7F000002UL);
    CHECK(PT_GetLocalIP(pub, (PT_Peer *)far) == 0x7F000001UL &&
          PT_ShouldInitiate(pub, (PT_Peer *)far) == 1,
          "loopback for a peer that is there");
    reset_all_peers();

    broadcast_on(two, 2, "10.0.0.2");
    far = fresh_peer(PT_PEER_DISCOVERED);
    far->ip_addr = htonl(0xC6336407UL);             /* 198.51.100.7 */
    CHECK(PT_GetLocalIP(pub, NULL) == 0xC6336405UL &&
          PT_GetLocalIP(pub, (PT_Peer *)far) == 0xC6336405UL,
          "as a known peer sees us");
    near = pt_alloc_peer(g_ctx);
    near->ip_addr = htonl(0x0A000007UL);
    near->state = PT_PEER_CONNECTED;
    near->linked = 1;
    CHECK(PT_GetLocalIP(pub, NULL) == 0x0A000002UL &&
          PT_GetLocalIP(pub, (PT_Peer *)far) == 0xC6336405UL,
          "a connected one comes first");
    reset_all_peers();
    pt_discovery_broadcast(g_ctx);      /* back to the real addresses */
}

/* A chunk that does not continue the message drops it, so that a good last
   chunk arriving afterwards does not complete it. */
static void odd_chunk(const unsigned char *odd, size_t n, const char *what)
{
    static const unsigned char C0[10] = {
        0x00, 0x02, MSG_TYPE, PT_CHUNK_FLAG, 0x00, 0x00, 0x00, 0x02,
        'A', 'A' };
    static const unsigned char C1[10] = {
        0x00, 0x02, MSG_TYPE, PT_CHUNK_FLAG, 0x00, 0x01, 0x00, 0x02,
        'B', 'B' };
    PT_Peer_Internal *p = fresh_peer(PT_PEER_CONNECTED);

    reset_recorders();
    feed_bytes(p, C0, sizeof(C0));
    feed_bytes(p, odd, n);
    feed_bytes(p, C1, sizeof(C1));
    CHECK(g_messages == 0, what);
}

static void test_chunk_changes(void)
{
    static const unsigned char other_type[10] = {
        0x00, 0x02, MSG_TYPE + 1, PT_CHUNK_FLAG, 0x00, 0x01, 0x00, 0x02,
        'B', 'B' };
    static const unsigned char long_last[12] = {
        0x00, 0x04, MSG_TYPE, PT_CHUNK_FLAG, 0x00, 0x01, 0x00, 0x02,
        'B', 'B', 'B', 'B' };

    printf("[chunk_changes]\n");
    odd_chunk(other_type, sizeof(other_type), "another type mid-message");
    odd_chunk(long_last, sizeof(long_last), "last chunk over the stride");
}

/* Started before the network was up (or the address changed): the next
   discovery broadcast learns the current addresses. */
static void test_own_address_refresh(void)
{
    unsigned long stale = inet_addr("203.0.113.9");
    unsigned long saved = g_ctx->local_ip;

    printf("[own_address_refresh]\n");
    reset_all_peers();
    g_ctx->local_ip = stale;
    pt_discovery_broadcast(g_ctx);
    CHECK(g_ctx->local_ip != stale, "local address follows the host");
    g_ctx->local_ip = saved;
}

/* A slot that turns out to be ourselves is removed. */
static void test_self_slot_removed(void)
{
    PT_PlatformOps *saved;
    PT_Peer_Internal *p;

    printf("[self_slot_removed]\n");
    reset_all_peers();
    reset_recorders();
    p = fresh_peer(PT_PEER_DISCOVERED);
    dial_at(p, 0);
    p->ip_addr = g_ctx->local_ip;
    g_ctx->peer_count = 1;
    saved = install_mock_ops();
    pt_discovery_broadcast(g_ctx);
    g_ctx->platform_ops = saved;
    CHECK(!p->in_use && g_lost == 1, "our own slot is dropped and reported");
    reset_all_peers();
}

/* The wall clock jumping forward must not drop quiet links.  This time()
   overrides the C library's for the whole program. */
static time_t g_wall_jump = 0;

time_t time(time_t *out)
{
    struct timeval tv;
    time_t t;
    gettimeofday(&tv, NULL);
    t = tv.tv_sec + g_wall_jump;
    if (out) *out = t;
    return t;
}

static void test_wall_clock_jump(void)
{
    PT_PlatformOps *saved;
    PT_Peer_Internal *p;

    printf("[wall_clock_jump]\n");
    reset_all_peers();
    saved = install_mock_ops();
    g_script_n = g_script_cursor = 0;
    PT_Poll((PT_Context *)g_ctx);
    reset_recorders();
    p = fresh_peer(PT_PEER_CONNECTED);
    p->ip_addr = inet_addr("10.0.0.9");
    p->last_tcp_activity = g_ctx->current_time;
    p->last_tcp_send = g_ctx->current_time;
    p->last_seen = g_ctx->current_time;
    g_ctx->peer_count = 1;
    g_wall_jump = 3600;
    PT_Poll((PT_Context *)g_ctx);
    g_wall_jump = 0;
    CHECK(p->state == PT_PEER_CONNECTED && g_disconnected == 0,
          "link kept across a clock step");
    g_ctx->platform_ops = saved;
    reset_all_peers();
}

static int send_loopback(unsigned short port, const void *d, size_t len)
{
    struct sockaddr_in to;
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    int ok;
    memset(&to, 0, sizeof(to));
    to.sin_family = AF_INET;
    to.sin_port = htons(port);
    to.sin_addr.s_addr = inet_addr("127.0.0.1");
    ok = sendto(fd, d, len, 0, (struct sockaddr *)&to, sizeof(to)) >= 0;
    close(fd);
    return ok;
}

static int wait_fd(int fd, short events, int ms)
{
    struct pollfd p;
    p.fd = fd;
    p.events = events;
    return poll(&p, 1, ms) > 0;
}

static void poll_posix_round(void)
{
    PT_Event ev;
    int guard = 0;
    while (guard++ < 100 && g_ctx->platform_ops->next_event(g_ctx, &ev)) {}
}

/* One poll must not spend the whole frame on a flood of datagrams. */
static void test_udp_drain_bounded(void)
{
    unsigned char msg[8];
    PT_Peer_Internal *p;
    unsigned long saved_local = g_ctx->local_ip;
    int saved_own = g_ctx->own_count, i, first;
    unsigned long end;

    printf("[udp_drain_bounded]\n");
    reset_all_peers();
    p = fresh_peer(PT_PEER_CONNECTED);
    p->ip_addr = inet_addr("127.0.0.1");
    g_ctx->peer_count = 1;
    g_ctx->message_types[MSG_TYPE] = PT_FAST;
    poll_posix_round();
    reset_recorders();
    msg[0] = 0; msg[1] = 1; msg[2] = MSG_TYPE; msg[3] = 0; msg[4] = 'x';
    for (i = 0; i < 100; i++) send_loopback(PT_UDP_MSG_PORT, msg, 5);
    /* Mac OS X delivers on loopback after sendto returns */
    end = now_ms() + WAIT_MS;
    do {
        poll(NULL, 0, 20);
        poll_posix_round();
    } while (!g_messages && now_ms() < end);
    first = g_messages;
    CHECK(first > 0 && first <= 32, "one poll takes a bounded number");
    while (g_messages < 100 && now_ms() < end) poll_posix_round();
    CHECK(g_messages == 100, "the rest follow");

    g_ctx->message_types[MSG_TYPE] = PT_RELIABLE;
    g_ctx->local_ip = saved_local;
    g_ctx->own_count = saved_own;
    reset_all_peers();
}

/* An empty datagram is one like any other: what queued behind it is read in
   the same poll. */
static void test_empty_datagram(void)
{
    unsigned char msg[5] = { 0, 1, MSG_TYPE, 0, 'x' };
    unsigned char pkt[PT_DISCOVERY_MAX];
    struct sockaddr_in from, to;
    PT_Peer_Internal *p;
    unsigned long saved_local = g_ctx->local_ip;
    int saved_own = g_ctx->own_count, udp;
    size_t len;

    printf("[empty_datagram]\n");
    reset_all_peers();
    CHECK(PT_StartDiscovery((PT_Context *)g_ctx) == PT_OK, "discovery");
    p = fresh_peer(PT_PEER_CONNECTED);
    p->ip_addr = inet_addr("127.0.0.1");
    g_ctx->peer_count = 1;
    poll_posix_round();
    reset_recorders();
    send_loopback(PT_UDP_MSG_PORT, msg, 0);
    send_loopback(PT_UDP_MSG_PORT, msg, sizeof(msg));
    memset(&from, 0, sizeof(from));
    from.sin_family = AF_INET;
    from.sin_addr.s_addr = inet_addr("127.0.0.2");
    udp = socket(AF_INET, SOCK_DGRAM, 0);
    if (bind(udp, (struct sockaddr *)&from, sizeof(from)) != 0) {
        printf("  skip: no 127.0.0.2 on this host\n");
    } else {
        to = from;
        to.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        to.sin_port = htons(PT_DISCOVERY_PORT);
        len = build_discovery(pkt, PT_WIRE_VERSION,
                              PT_DISCOVERY_FLAG_ANNOUNCE, "Bob");
        sendto(udp, pkt, 0, 0, (struct sockaddr *)&to, sizeof(to));
        sendto(udp, pkt, len, 0, (struct sockaddr *)&to, sizeof(to));
        /* one poll is what is tested, so all three are let arrive first */
        poll(NULL, 0, 20);
        poll_posix_round();
        CHECK(g_messages == 1, "the message behind it");
        CHECK(g_discovered == 1, "the announcement behind it");
    }
    close(udp);
    PT_StopAnnouncing((PT_Context *)g_ctx);
    g_ctx->discovery_listening = 0;
    g_ctx->local_ip = saved_local;
    g_ctx->own_count = saved_own;
    reset_all_peers();
}

/* PeerTalk's own types take no callback, so no datagram reaches the app as
   one. */
static void test_reserved_types(void)
{
    unsigned char pkt[5] = { 0, 1, 0, 0, 'x' };
    PT_Peer_Internal *p;
    int type;

    printf("[reserved_types]\n");
    reset_all_peers();
    reset_recorders();
    p = fresh_peer(PT_PEER_CONNECTED);
    p->ip_addr = 0x0A000005UL;
    for (type = PT_MSG_TYPE_KEEPALIVE; type <= PT_MSG_TYPE_GOODBYE; type++) {
        PT_OnMessage((PT_Context *)g_ctx, (unsigned char)type, on_msg, NULL);
        pkt[2] = (unsigned char)type;
        pt_messaging_process_udp_data(g_ctx, pkt, sizeof(pkt), p->ip_addr);
    }
    CHECK(g_messages == 0, "254 and 255 are dropped");
    reset_all_peers();
}

/* What a program with this identity and name announces. */
static size_t announcement(unsigned char *buf, const char *app,
                           const char *name, unsigned char flags)
{
    PT_Context *pub = (PT_Context *)g_ctx;
    char saved[PT_NAME_MAX + 1];
    int listening = g_ctx->discovery_listening;
    char mine[PT_APP_ID_MAX + 1];
    size_t len;

    strcpy(saved, g_ctx->name);
    strcpy(mine, g_ctx->app_id);
    g_ctx->discovery_listening = 0;
    TAKEN(PT_SetAppID(pub, app));
    PT_SetName(pub, name);
    len = g_ctx->discovery_pkt_len;
    memcpy(buf, g_ctx->discovery_pkt, len);
    buf[5] = flags;
    TAKEN(PT_SetAppID(pub, mine));
    PT_SetName(pub, saved);
    g_ctx->discovery_listening = listening;
    return len;
}

static void hear(const char *app, unsigned char flags, unsigned long ip)
{
    unsigned char pkt[PT_DISCOVERY_MAX];
    size_t len = announcement(pkt, app, "Bob", flags);
    pt_discovery_receive(g_ctx, pkt, len, ip);
}

static void test_app_id_packet(void)
{
    PT_Context *pub = (PT_Context *)g_ctx;
    unsigned char pkt[PT_DISCOVERY_MAX];
    size_t len;
    static const unsigned char plain[] =
        { 'P', 'T', 'L', 'K', 3, 0, 9, 'B', 'o', 'b', 0 };
    static const unsigned char with[] =
        { 'P', 'T', 'L', 'K', 3, 0, 9, 0, 'g', '1', 0, 'B', 'o', 'b', 0 };
    const unsigned char run = g_ctx->discovery_pkt[PT_DISCOVERY_RUN];

    printf("[app_id_packet]\n");
    g_ctx->discovery_pkt[PT_DISCOVERY_RUN] = 9;
    len = announcement(pkt, NULL, "Bob", PT_DISCOVERY_FLAG_ANNOUNCE);
    CHECK(len == sizeof(plain) && memcmp(pkt, plain, len) == 0,
          "no identity: the name follows the header");
    len = announcement(pkt, "g1", "Bob", PT_DISCOVERY_FLAG_ANNOUNCE);
    CHECK(len == sizeof(with) && memcmp(pkt, with, len) == 0,
          "with identity: as documented");
    g_ctx->discovery_pkt[PT_DISCOVERY_RUN] = run;
    len = announcement(pkt, "123456789012345",
                       "1234567890123456789012345678901",
                       PT_DISCOVERY_FLAG_ANNOUNCE);
    CHECK(len == PT_DISCOVERY_MAX, "the longest fills the packet exactly");
    g_log_want = "PT_SetAppID refused";
    g_log_hits = 0;
    clog_set_network_sink(count_log, NULL);
    CHECK(PT_SetAppID(pub, "1234567890123456") == PT_ERR_INVALID_ARG,
          "16 bytes is too long");
    g_ctx->discovery_listening = 1;
    CHECK(PT_SetAppID(pub, "late") == PT_ERR_INVALID_ARG,
          "not once discovery has begun");
    g_ctx->discovery_listening = 0;
    clog_set_network_sink(NULL, NULL);
    CHECK(g_log_hits == 2, "and each refusal is logged");
}

static char g_app_line[200];
static int g_app_lines;
static void count_app_lines(const char *msg, int len, void *ud)
{
    (void)len; (void)ud;
    if (!strstr(msg, "another program (")) return;
    g_app_lines++;
    strncpy(g_app_line, msg, sizeof(g_app_line) - 1);
}

/* The log says why a machine is not seen, once, however often it speaks. */
/* Serves "g2", counting the machines it is told of. */
static int serve_g2(const char *app_id, void *user_data)
{
    if (strcmp(app_id, "g2") != 0) return 0;
    ++*(int *)user_data;
    return 1;
}

static void test_app_id_logged(void)
{
    int served = 0;
    PT_Context *pub = (PT_Context *)g_ctx;
    unsigned long now = g_ctx->current_time;
    int i;

    printf("[app_id_logged]\n");
    reset_all_peers();
    memset(g_ctx->other_app, 0, sizeof(g_ctx->other_app));
    g_ctx->discovery_listening = 0;
    TAKEN(PT_SetAppID(pub, "g1"));
    g_ctx->discovery_listening = 1;
    g_ctx->current_time = 1000;
    g_ctx->app_warned = 0;
    g_app_lines = 0;
    clog_set_level(CLOG_LVL_INFO);
    clog_set_network_sink(count_app_lines, NULL);
    for (i = 0; i < 3; i++) hear("g2", PT_DISCOVERY_FLAG_ANNOUNCE, 0x0A000005UL);
    CHECK(g_app_lines == 1, "three announcements, one line");
    CHECK(strstr(g_app_line, "\"g2\"") && strstr(g_app_line, "\"g1\""),
          "naming both identities");
    hear("g2", PT_DISCOVERY_FLAG_ANNOUNCE, 0x0A000006UL);
    CHECK(g_app_lines == 2, "and one for the next machine");
    g_app_lines = 0;
    for (i = 0; i < 4 * PT_OTHER_APPS; i++) {
        hear("g2", PT_DISCOVERY_FLAG_ANNOUNCE,
             0x0A000100UL + (unsigned long)(i % (2 * PT_OTHER_APPS)));
    }
    CHECK(g_app_lines <= PT_OTHER_APPS, "more than are remembered: no flood");
    g_app_lines = 0;
    g_ctx->app_warned = 0;
    PT_OnOtherApp(pub, serve_g2, &served);
    hear("g2", PT_DISCOVERY_FLAG_ANNOUNCE, 0x0A000007UL);
    CHECK(served == 1 && g_app_lines == 0, "served by the caller: not said");
    hear("g3", PT_DISCOVERY_FLAG_ANNOUNCE, 0x0A000008UL);
    CHECK(served == 1 && g_app_lines == 1, "another program still is");
    PT_OnOtherApp(pub, NULL, NULL);
    PT_OnOtherApp(NULL, serve_g2, NULL);
    clog_set_network_sink(NULL, NULL);
    clog_set_level(CLOG_LVL_WARN);
    g_ctx->discovery_listening = 0;
    TAKEN(PT_SetAppID(pub, NULL));
    memset(g_ctx->other_app, 0, sizeof(g_ctx->other_app));
    g_ctx->current_time = now;
}

static void test_app_id_peers(void)
{
    PT_Context *pub = (PT_Context *)g_ctx;
    PT_PlatformPeer link;
    unsigned char pkt[PT_DISCOVERY_MAX];
    unsigned long a = 0x0A000005UL, b = 0x0A000006UL;
    size_t len;

    printf("[app_id_peers]\n");
    reset_all_peers();
    reset_recorders();
    memset(&link, 0, sizeof(link));
    CHECK(PT_SetAppID(pub, "g1") == PT_OK, "set");
    g_ctx->discovery_listening = 1;

    hear("g1", PT_DISCOVERY_FLAG_ANNOUNCE, a);
    CHECK(g_discovered == 1 && pt_find_peer_by_ip(g_ctx, a),
          "the same identity is reported");
    CHECK(pt_find_peer_by_ip(g_ctx, a) &&
          strcmp(pt_find_peer_by_ip(g_ctx, a)->name, "Bob") == 0, "by name");
    hear("g2", PT_DISCOVERY_FLAG_ANNOUNCE, b);
    hear(NULL, PT_DISCOVERY_FLAG_ANNOUNCE, b + 1);
    CHECK(g_discovered == 1 && g_ctx->peer_count == 1,
          "another, or none, is not");
    CHECK(!pt_handle_incoming_connection(g_ctx, b, &link) &&
          !pt_handle_incoming_connection(g_ctx, b + 1, &link),
          "nor are their connections taken");

    /* cut short inside the identity */
    len = announcement(pkt, "g1", "Bob", PT_DISCOVERY_FLAG_ANNOUNCE);
    pt_discovery_receive(g_ctx, pkt, len - 5, b + 2);
    CHECK(g_ctx->peer_count == 1, "a cut packet is nobody");

    /* the machine at a now runs something else */
    hear("g2", PT_DISCOVERY_FLAG_ANNOUNCE, a);
    CHECK(g_ctx->peer_count == 0 && g_lost == 1, "another program: gone");
    CHECK(!pt_handle_incoming_connection(g_ctx, a, &link), "and refused");
    hear("g2", PT_DISCOVERY_FLAG_ANNOUNCE, b + 3);
    hear("g2", PT_DISCOVERY_FLAG_LEAVE, b + 3);
    CHECK(pt_handle_incoming_connection(g_ctx, b + 3, &link) != NULL,
          "another program has left: its address is taken again");
    reset_all_peers();
    hear("g1", PT_DISCOVERY_FLAG_ANNOUNCE, a);
    CHECK(pt_handle_incoming_connection(g_ctx, a, &link) != NULL,
          "ours again: taken");

    /* no identity: identified programs are not seen either */
    reset_all_peers();
    reset_recorders();
    g_ctx->discovery_listening = 0;
    TAKEN(PT_SetAppID(pub, ""));
    g_ctx->discovery_listening = 1;
    hear("g1", PT_DISCOVERY_FLAG_ANNOUNCE, b);
    CHECK(g_discovered == 0 && g_ctx->peer_count == 0, "not reported");
    CHECK(!pt_handle_incoming_connection(g_ctx, b, &link), "not taken");
    CHECK(pt_handle_incoming_connection(g_ctx, b + 7, &link) != NULL,
          "a caller not yet heard is taken, as before");

    g_ctx->discovery_listening = 0;
    TAKEN(PT_SetAppID(pub, NULL));
    reset_all_peers();
}

/* A peer dropped and another dialled onto the same fd number must not be
   read as connected from the events select() saw for the old one. */
static void test_reused_fd(void)
{
    PT_Peer_Internal *a = &g_ctx->peers[0], *b = &g_ctx->peers[1];
    int one[2], two[2], fd;
    PT_Event ev;

    printf("[reused_fd]\n");
    reset_all_peers();
    poll_posix_round();
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, one) != 0 ||
        socketpair(AF_UNIX, SOCK_STREAM, 0, two) != 0) return;
    fresh_peer(PT_PEER_CONNECTED);
    a->platform_peer.tcp_fd = one[0];
    CHECK(write(one[1], "x", 1) == 1, "data waiting");
    *b = *b; /* b dials */
    b->in_use = 1;
    b->state = PT_PEER_DISCOVERED;
    dial_at(b, 1);
    b->platform_peer.tcp_fd = two[0];
    CHECK(g_ctx->platform_ops->next_event(g_ctx, &ev) && ev.peer == a,
          "first event is the other peer's");
    fd = two[0];
    g_ctx->platform_ops->tcp_disconnect(g_ctx, b);
    b->platform_peer.tcp_fd = socket(AF_INET, SOCK_STREAM, 0);
    CHECK(b->platform_peer.tcp_fd == fd, "number reused");
    CHECK(!g_ctx->platform_ops->next_event(g_ctx, &ev),
          "nothing known yet about the new socket");
    close(b->platform_peer.tcp_fd);
    close(one[0]); close(one[1]); close(two[1]);
    a->platform_peer.tcp_fd = b->platform_peer.tcp_fd = -1;
    reset_all_peers();
}

/* A connected TCP pair on loopback with small buffers: sv[0] is ours. */
static int tcp_pair(int sv[2])
{
    struct sockaddr_in a;
    socklen_t len = sizeof(a);
    int small = 4096, i;
    int l = socket(AF_INET, SOCK_STREAM, 0);

    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = inet_addr("127.0.0.1");
    if (l < 0 || bind(l, (struct sockaddr *)&a, sizeof(a)) != 0 ||
        listen(l, 1) != 0 ||
        getsockname(l, (struct sockaddr *)&a, &len) != 0) return -1;
    sv[0] = socket(AF_INET, SOCK_STREAM, 0);
    setsockopt(sv[0], SOL_SOCKET, SO_SNDBUF, &small, sizeof(small));
    setsockopt(l, SOL_SOCKET, SO_RCVBUF, &small, sizeof(small));
    if (connect(sv[0], (struct sockaddr *)&a, sizeof(a)) != 0) return -1;
    sv[1] = accept(l, NULL, NULL);
    close(l);
    for (i = 0; i < 2; i++) {
        fcntl(sv[i], F_SETFL, fcntl(sv[i], F_GETFL, 0) | O_NONBLOCK);
    }
    return sv[1] < 0 ? -1 : 0;
}

/* What the far end receives: keeps the last 10 bytes and the total. */
typedef struct {
    unsigned char tail[10];
    size_t total;
    int end;        /* 1 orderly end of stream, -1 reset, 0 still open */
} FarEnd;

static void far_read(int fd, FarEnd *f)
{
    unsigned char b[2048];
    ssize_t n, i;

    while (!f->end) {
        n = read(fd, b, sizeof(b));
        if (n == 0) f->end = 1;
        else if (n < 0) {
            if (errno != EAGAIN && errno != EWOULDBLOCK) f->end = -1;
            return;
        }
        for (i = 0; i < n; i++) {
            memmove(f->tail, f->tail + 1, sizeof(f->tail) - 1);
            f->tail[sizeof(f->tail) - 1] = b[i];
        }
        if (n > 0) f->total += (size_t)n;
    }
}

/* Stops at the end of the stream, or once `want` bytes are in: a link that
   stays open would otherwise be waited on for all of WAIT_MS. */
static void pump_for(int fd, FarEnd *f, size_t want)
{
    unsigned long end = now_ms() + WAIT_MS;
    while (!f->end && f->total < want && now_ms() < end) {
        poll_posix_round();
        far_read(fd, f);
        wait_fd(fd, POLLIN, 1);
    }
}

static void pump(int fd, FarEnd *f)
{
    pump_for(fd, f, (size_t)-1);
}

static PT_Peer_Internal *connected_on(int fd)
{
    PT_Peer_Internal *p;

    reset_all_peers();
    poll_posix_round();
    /* as PT_Poll keeps it, which poll_posix_round does not: a time from
       before the clock wrapped makes a fresh close look years old */
    g_ctx->current_time = pt_platform_time();
    p = fresh_peer(PT_PEER_CONNECTED);
    p->txq_head = p->txq_len = 0;
    p->tx_failed = 0;
    p->platform_peer.tcp_fd = fd;
    g_ctx->peer_count = 1;
    reset_recorders();
    return p;
}

static void bye(PT_Peer_Internal *p)
{
    PT_Disconnect((PT_Context *)g_ctx, (PT_Peer *)p);
}

/* PT_Disconnect on a full socket: the queue and the goodbye still arrive. */
static void test_posix_parting_full_socket(void)
{
    static unsigned char junk[4096];
    int sv[2];
    size_t filled = 0;
    ssize_t n;
    FarEnd f;
    PT_Peer_Internal *p;
    unsigned long end;

    printf("[posix_parting_full_socket]\n");
    if (tcp_pair(sv) != 0) { CHECK(0, "tcp pair"); return; }
    while ((n = write(sv[0], junk, sizeof(junk))) > 0) filled += (size_t)n;
    p = connected_on(sv[0]);
    CHECK(PT_Send((PT_Context *)g_ctx, (PT_Peer *)p, MSG_TYPE, "hi", 2)
          == PT_OK, "queued behind a full socket");
    CHECK(!PT_IsClosing((PT_Context *)g_ctx) && !PT_IsClosing(NULL),
          "nothing closing");
    bye(p);
    CHECK(p->platform_peer.tcp_fd == -1, "the slot lets go at once");
    CHECK(PT_IsClosing((PT_Context *)g_ctx), "but the link is closing");
    memset(&f, 0, sizeof(f));
    pump(sv[1], &f);
    CHECK(f.total == filled + sizeof(MSG_HI) + sizeof(GOODBYE),
          "every queued byte arrives");
    CHECK(memcmp(f.tail, MSG_HI, 6) == 0 &&
          memcmp(f.tail + 6, GOODBYE, 4) == 0, "message, then goodbye");
    CHECK(f.end == 1, "then an orderly end");
    close(sv[1]);
    /* Mac OS X 10.7 and macOS 27 bring the other end's close a moment later */
    end = now_ms() + WAIT_MS;
    do {
        PT_Poll((PT_Context *)g_ctx);
    } while (PT_IsClosing((PT_Context *)g_ctx) && now_ms() < end);
    CHECK(!PT_IsClosing((PT_Context *)g_ctx), "closed at both ends");
    reset_all_peers();
}

/* Unread inbound data at close must not reset the goodbye away. */
static void test_posix_parting_unread_input(void)
{
    int sv[2];
    FarEnd f;
    PT_Peer_Internal *p;

    printf("[posix_parting_unread_input]\n");
    if (tcp_pair(sv) != 0) { CHECK(0, "tcp pair"); return; }
    p = connected_on(sv[0]);
    CHECK(write(sv[1], "unread", 6) == 6, "data on its way to us");
    CHECK(wait_fd(sv[0], POLLIN, WAIT_MS), "and here");
    bye(p);
    memset(&f, 0, sizeof(f));
    pump(sv[1], &f);
    CHECK(f.total == sizeof(GOODBYE) && f.end == 1,
          "goodbye and an orderly end, no reset");
    close(sv[1]);
    reset_all_peers();
}

/* The system's send, unless a test wants it to fail. */
static int g_send_errno;

ssize_t send(int fd, const void *data, size_t len, int flags)
{
    ssize_t (*real)(int, const void *, size_t, int);

    if (g_send_errno) {
        errno = g_send_errno;
        return -1;
    }
    *(void **)&real = dlsym(RTLD_NEXT, "send");
    return real(fd, data, len, flags);
}

/* The system out of buffers for a moment is not a broken link, neither for
   a live one nor for one being closed behind a disconnect. */
static void test_posix_send_out_of_buffers(void)
{
    PT_PlatformOps *posix = posix_get_ops();
    PT_Peer_Internal *p;
    FarEnd f;
    int sv[2];

    printf("[posix_send_out_of_buffers]\n");
    if (tcp_pair(sv) != 0) { CHECK(0, "tcp pair"); return; }
    p = connected_on(sv[0]);
    g_send_errno = ENOBUFS;
    CHECK(posix->tcp_send(g_ctx, p, "x", 1) == 0, "takes nothing, keeps it");
    g_send_errno = EPIPE;
    CHECK(posix->tcp_send(g_ctx, p, "x", 1) == -1, "a broken link is one");

    g_send_errno = ENOBUFS;
    CHECK(PT_Send((PT_Context *)g_ctx, (PT_Peer *)p, MSG_TYPE, "hi", 2)
          == PT_OK, "queued");
    bye(p);
    poll_posix_round();
    g_send_errno = 0;
    memset(&f, 0, sizeof(f));
    pump(sv[1], &f);
    CHECK(f.total == sizeof(MSG_HI) + sizeof(GOODBYE) && f.end == 1,
          "the close waited and lost nothing");
    close(sv[1]);
    reset_all_peers();
}

/* Full to the last byte, so not even a goodbye fits.  A 4 KB write can
   fail with room left, and the stack may move data along after a moment. */
static void fill_socket(int fd)
{
    static unsigned char junk[4096];
    size_t n;
    int pass, took = 1;

    for (pass = 0; pass < 50 && took; pass++) {
        took = 0;
        for (n = sizeof(junk); n > 0; n /= 2) {
            while (write(fd, junk, n) > 0) took = 1;
        }
        wait_fd(fd, POLLOUT, 2);    /* until it moved some along */
    }
}

/* A new link from the same peer takes the queue's memory.  A background
   close still draining it must stop, even if the new link is gone again
   before the next poll. */
static void test_posix_parting_queue_reused(void)
{
    static char old[64], fresh[64];
    static unsigned char wire[65536];
    int sv[2], sw[2];
    unsigned long deadline;
    size_t got = 0;
    ssize_t n;
    PT_Peer_Internal *p;
    PT_PlatformPeer incoming;

    printf("[posix_parting_queue_reused]\n");
    if (tcp_pair(sv) != 0 || tcp_pair(sw) != 0) { CHECK(0, "tcp pair"); return; }
    fill_socket(sv[0]);
    p = connected_on(sv[0]);
    p->ip_addr = inet_addr("127.0.0.1");
    memset(old, 'O', sizeof(old));
    memset(fresh, 'N', sizeof(fresh));
    TAKEN(PT_Send((PT_Context *)g_ctx, (PT_Peer *)p, MSG_TYPE, old, sizeof(old)));
    bye(p);

    /* the peer dials in again; its link fails at once */
    fill_socket(sw[0]);
    memset(&incoming, 0, sizeof(incoming));
    incoming.tcp_fd = sw[0];
    incoming_from(p->ip_addr, &incoming);
    TAKEN(PT_Send((PT_Context *)g_ctx, (PT_Peer *)p, MSG_TYPE, fresh, sizeof(fresh)));
    p->tx_failed = 1;
    bye(p);

    deadline = now_ms() + WAIT_MS;
    do {                                /* to the old link's end */
        poll_posix_round();
        while ((n = read(sv[1], wire, sizeof(wire))) > 0) {
            ssize_t k;
            for (k = 0; k < n; k++) got += wire[k] == 'N';
        }
        wait_fd(sv[1], POLLIN, 1);
    } while (n < 0 && errno == EAGAIN && now_ms() < deadline);
    CHECK(got == 0, "no byte of the new link's queue on the old one");
    close(sv[1]);
    close(sw[1]);
    reset_all_peers();
}

/* Dropping a dial leaves the slot's background close alone. */
static void test_posix_parting_dial_cancelled(void)
{
    int sv[2], sw[2];
    PT_Peer_Internal *p;

    printf("[posix_parting_dial_cancelled]\n");
    if (tcp_pair(sv) != 0 || tcp_pair(sw) != 0) { CHECK(0, "tcp pair"); return; }
    fill_socket(sv[0]);
    p = connected_on(sv[0]);
    bye(p);
    p->platform_peer.tcp_fd = sw[0];          /* a dial under way */
    g_ctx->platform_ops->tcp_disconnect(g_ctx, p);
    CHECK(fcntl(sv[0], F_GETFD) != -1, "the old close is still open");
    close(sv[1]);
    close(sw[1]);
    reset_all_peers();
}

/* The background close gives up after PT_TCP_TIMEOUT, or when the slot's
   queue memory is needed by a new link. */
static void parting_gives_up(int by_time)
{
    int sv[2];
    FarEnd f;
    PT_Peer_Internal *p;

    if (tcp_pair(sv) != 0) { CHECK(0, "tcp pair"); return; }
    fill_socket(sv[0]);
    p = connected_on(sv[0]);
    bye(p);
    poll_posix_round();
    if (by_time) g_ctx->current_time += PT_TCP_TIMEOUT + 1;
    else p->txq_holder = NULL;          /* as a new incoming link does */
    poll_posix_round();
    CHECK(fcntl(sv[0], F_GETFD) == -1, by_time ? "closed after 8 s"
                                  : "closed when the slot is reused");
    memset(&f, 0, sizeof(f));
    pump(sv[1], &f);
    CHECK(f.end != 0, "far end learns of it");
    close(sv[1]);
    reset_all_peers();
}

static void test_posix_parting_gives_up(void)
{
    printf("[posix_parting_gives_up]\n");
    parting_gives_up(1);
    parting_gives_up(0);
}

/* PT_Leave: one loop that ends a program. */
static void leave_mesh(void)
{
    PT_Context *pub = (PT_Context *)g_ctx;
    PT_PlatformOps *saved = install_mock_ops();
    unsigned long now = g_ctx->current_time;
    unsigned long local = g_ctx->local_ip;
    PT_Peer_Internal *p, *other;

    PT_EnableAutoMesh(pub, 1);
    p = meshed_peer();
    other = &g_ctx->peers[1];                   /* found, never connected */
    other->in_use = 1;
    other->state = PT_PEER_DISCOVERED;
    other->ip_addr = 0x0A000004UL;
    if (g_ctx->peer_top < 2) g_ctx->peer_top = 2;
    CHECK(PT_Leave(pub) == 0 && p->state == PT_PEER_DISCONNECTED,
          "leaves at once when nothing is queued");
    CHECK(mesh_dials() == 0, "and auto-mesh dials nobody from then on");
    CHECK(PT_Leave(pub) == 0, "a second time");
    reset_all_peers();
    CHECK(PT_Leave(pub) == 0 && PT_Leave(NULL) == 0, "and with nobody there");
    g_ctx->current_time = now;
    g_ctx->local_ip = local;
    g_ctx->platform_ops = saved;
}

static void leave_sends(int frozen)
{
    int sv[2];
    FarEnd f;
    PT_Peer_Internal *p;
    PT_Context *pub = (PT_Context *)g_ctx;
    unsigned long end = now_ms() + WAIT_MS;

    if (tcp_pair(sv) != 0) { CHECK(0, "tcp pair"); return; }
    fill_socket(sv[0]);
    p = connected_on(sv[0]);
    CHECK(PT_Send(pub, (PT_Peer *)p, MSG_TYPE, "hi", 2) == PT_OK, "queued");
    CHECK(PT_Leave(pub) == 1, "not done while it is on its way");
    CHECK(PT_Leave(pub) == 1, "asked again");
    memset(&f, 0, sizeof(f));
    if (frozen) {
        poll_posix_round();
        g_ctx->current_time += PT_TCP_TIMEOUT + 1;
        poll_posix_round();
        CHECK(PT_Leave(pub) == 0, "a frozen peer holds it 8 s, no longer");
    } else {
        while (PT_Leave(pub) && now_ms() < end) {
            PT_Poll(pub);
            far_read(sv[1], &f);
        }
        pump(sv[1], &f);
        CHECK(memcmp(f.tail, MSG_HI, 6) == 0 &&
              memcmp(f.tail + 6, GOODBYE, 4) == 0 && f.end == 1,
              "the last message arrives, then the goodbye");
    }
    close(sv[1]);
    reset_all_peers();
}

static void test_posix_leave(void)
{
    printf("[posix_leave]\n");
    leave_mesh();
    leave_sends(0);
    leave_sends(1);
}

static int g_left_fd;

static void on_conn_leave(PT_Peer *peer, void *ud)
{
    (void)ud;
    g_left_fd = ((PT_Peer_Internal *)peer)->platform_peer.tcp_fd;
    PT_Disconnect((PT_Context *)g_ctx, peer);
}

/* PT_Disconnect from on_connected on an accepted link is a goodbye too. */
static void test_posix_leave_on_accept(void)
{
    struct sockaddr_in sa;
    FarEnd f;
    int client;
    unsigned long deadline;

    printf("[posix_leave_on_accept]\n");
    reset_all_peers();
    reset_recorders();
    g_ctx->discovery_listening = 1;   /* callers are accepted */
    if (g_ctx->platform_ops->tcp_listen(g_ctx) != PT_OK) {
        CHECK(0, "tcp_listen");
        g_ctx->discovery_listening = 0;
        return;
    }
    client = socket(AF_INET, SOCK_STREAM, 0);
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_port = htons(PT_TCP_PORT);
    sa.sin_addr.s_addr = htonl(0x7F000001UL);
    CHECK(connect(client, (struct sockaddr *)&sa, sizeof(sa)) == 0, "a caller");
    CHECK(write(client, ALIVE, sizeof(ALIVE)) == sizeof(ALIVE), "it speaks");
    fcntl(client, F_SETFL, fcntl(client, F_GETFL, 0) | O_NONBLOCK);

    PT_OnConnected((PT_Context *)g_ctx, on_conn_leave, NULL);
    g_left_fd = -1;
    deadline = now_ms() + WAIT_MS;
    while (g_left_fd < 0 && now_ms() < deadline) {
        PT_Poll((PT_Context *)g_ctx);
        wait_fd(client, POLLIN, 1);
    }
    CHECK(g_left_fd >= 0 && fcntl(g_left_fd, F_GETFD) != -1,
          "the socket stays with the background close");
    memset(&f, 0, sizeof(f));
    pump(client, &f);
    PT_OnConnected((PT_Context *)g_ctx, on_conn, NULL);
    CHECK(f.total == sizeof(GOODBYE) && f.end == 1,
          "it gets the goodbye and an orderly end");
    close(client);
    reset_all_peers();
    g_ctx->discovery_listening = 0;
}

/* A peer's leave and its link's end arrive together: it quit. */
static void leave_then_end(int reset)
{
    unsigned char pkt[PT_DISCOVERY_MAX];
    struct sockaddr_in from, to;
    struct linger now = {1, 0};
    int tcp, udp;
    unsigned long deadline;
    size_t len;

    g_ctx->local_ip = htonl(0x7F000009UL);
    reset_all_peers();
    reset_recorders();
    memset(&from, 0, sizeof(from));
    from.sin_family = AF_INET;
    from.sin_addr.s_addr = inet_addr("127.0.0.2");
    to = from;
    to.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    tcp = socket(AF_INET, SOCK_STREAM, 0);
    udp = socket(AF_INET, SOCK_DGRAM, 0);
    if (bind(tcp, (struct sockaddr *)&from, sizeof(from)) != 0 ||
        bind(udp, (struct sockaddr *)&from, sizeof(from)) != 0) {
        printf("  skip: no 127.0.0.2 on this host\n");
    } else {
        to.sin_port = htons(PT_TCP_PORT);
        CHECK(connect(tcp, (struct sockaddr *)&to, sizeof(to)) == 0, "a caller");
        CHECK(write(tcp, ALIVE, sizeof(ALIVE)) == sizeof(ALIVE), "it speaks");
        deadline = now_ms() + WAIT_MS;
        while (g_connected == 0 && now_ms() < deadline) {
            PT_Poll((PT_Context *)g_ctx);
            wait_fd(tcp, POLLIN, 1);
        }
        len = build_discovery(pkt, PT_WIRE_VERSION, PT_DISCOVERY_FLAG_LEAVE,
                              "Bob");
        to.sin_port = htons(PT_DISCOVERY_PORT);
        sendto(udp, pkt, len, 0, (struct sockaddr *)&to, sizeof(to));
        if (reset) setsockopt(tcp, SOL_SOCKET, SO_LINGER, &now, sizeof(now));
        close(tcp);
        tcp = -1;
        deadline = now_ms() + WAIT_MS;
        while (g_disconnected == 0 && now_ms() < deadline) {
            PT_Poll((PT_Context *)g_ctx);
            wait_fd(udp, POLLIN, 1);
        }
        CHECK(g_disconnected == 1 && g_last_reason == PT_QUIT,
              reset ? "leave then reset is a quit"
                    : "leave then close is a quit");
    }
    if (tcp >= 0) close(tcp);
    close(udp);
    reset_all_peers();
}

static void on_disc_restart(PT_Peer *peer, PT_DisconnectReason reason,
                            void *ud)
{
    (void)peer; (void)reason; (void)ud;
    g_disconnected++;
    PT_StopAnnouncing((PT_Context *)g_ctx);
    TAKEN(PT_StartDiscovery((PT_Context *)g_ctx));
    g_ctx->local_ip = htonl(0x7F000009UL);
}

static int call_from(unsigned long ip)
{
    struct sockaddr_in a;
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(ip);
    if (bind(fd, (struct sockaddr *)&a, sizeof(a)) != 0) {
        close(fd);
        return -1;
    }
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    a.sin_port = htons(PT_TCP_PORT);
    CHECK(connect(fd, (struct sockaddr *)&a, sizeof(a)) == 0, "a caller");
    CHECK(write(fd, ALIVE, sizeof(ALIVE)) == sizeof(ALIVE), "it speaks");
    fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
    return fd;
}

static void poll_for_peers(int peers, int gone)
{
    unsigned long deadline = now_ms() + WAIT_MS;
    while ((g_ctx->peer_count < peers || g_disconnected < gone) &&
           now_ms() < deadline) {
        PT_Poll((PT_Context *)g_ctx);
    }
}

/* A link is replaced, discovery is restarted inside on_disconnected, then a
   second peer calls.  Real sockets; not 127.0.0.1, which may be our own. */
static void replaced_link_then_second_peer(void)
{
    PT_Context *ctx = (PT_Context *)g_ctx;
    PT_Peer_Internal *a;
    int first, again, other;
    FarEnd f, g;

    first = call_from(0x7F000002UL);
    if (first < 0) {
        printf("  skip: no 127.0.0.2 on this host\n");
        return;
    }
    poll_for_peers(1, 0);
    a = &g_ctx->peers[0];
    CHECK(a->state == PT_PEER_CONNECTED, "the first peer is connected");
    g_seam_later += 60;                     /* the first link goes quiet */
    again = call_from(0x7F000002UL);
    poll_for_peers(1, 1);
    other = call_from(0x7F000003UL);
    poll_for_peers(2, 1);
    CHECK(a->state == PT_PEER_CONNECTED &&
          g_ctx->peers[1].state == PT_PEER_CONNECTED, "both connected");
    CHECK(PT_Send(ctx, (PT_Peer *)a, MSG_TYPE, "one", 3) == PT_OK, "send");
    PT_Poll(ctx);
    memset(&f, 0, sizeof(f));
    memset(&g, 0, sizeof(g));
    wait_fd(again, POLLIN, WAIT_MS);
    pump_for(again, &f, 4 + 3);
    far_read(other, &g);
    CHECK(f.total >= 3 && g.total == 0, "it reaches the first peer only");
    close(other);
    close(again);
    close(first);
}

static void test_posix_replaced_link(void)
{
    unsigned long local_ip = g_ctx->local_ip;
    int own = g_ctx->own_count;

    printf("[posix_replaced_link]\n");
    reset_all_peers();
    g_ctx->local_ip = htonl(0x7F000009UL);
    reset_recorders();
    if (PT_StartDiscovery((PT_Context *)g_ctx) != PT_OK) {
        CHECK(0, "discovery");
        return;
    }
    g_ctx->local_ip = htonl(0x7F000009UL);
    PT_OnDisconnected((PT_Context *)g_ctx, on_disc_restart, NULL);
    replaced_link_then_second_peer();
    PT_OnDisconnected((PT_Context *)g_ctx, on_disc, NULL);
    PT_StopAnnouncing((PT_Context *)g_ctx);
    reset_all_peers();
    g_ctx->discovery_listening = 0;
    g_ctx->local_ip = local_ip;
    g_ctx->own_count = own;
}

static void test_posix_leave_then_end(void)
{
    unsigned long local_ip = g_ctx->local_ip;
    int own = g_ctx->own_count;

    printf("[posix_leave_then_end]\n");
    if (PT_StartDiscovery((PT_Context *)g_ctx) != PT_OK) {
        CHECK(0, "discovery");
        return;
    }
    PT_StopAnnouncing((PT_Context *)g_ctx);      /* listen, do not send */
    leave_then_end(0);
    leave_then_end(1);
    g_ctx->discovery_listening = 0;
    g_ctx->local_ip = local_ip;
    g_ctx->own_count = own;
}

/* Between two of our polls the other end says goodbye, closes and calls
   again.  The goodbye is read before the new call is judged, whether we
   would have refused it (they had dialled) or swapped to it (we had, and
   our address is the higher one). */
static void gone_and_back(int we_dialled)
{
    PT_Peer_Internal *p;
    int first, again;
    FarEnd f;
    unsigned long end;

    reset_all_peers();
    reset_recorders();
    g_ctx->own_count = 0;
    g_ctx->local_ip = htonl(0x7F000009UL);
    first = call_from(0x7F000002UL);
    if (first < 0) {
        printf("  skip: no 127.0.0.2 on this host\n");
        return;
    }
    poll_for_peers(1, 0);
    p = &g_ctx->peers[0];
    if (we_dialled) p->inbound = 0;
    CHECK(write(first, GOODBYE, sizeof(GOODBYE)) == (ssize_t)sizeof(GOODBYE),
          "goodbye");
    close(first);
    again = call_from(0x7F000002UL);
    end = now_ms() + WAIT_MS;
    do {
        PT_Poll((PT_Context *)g_ctx);
    } while ((g_disconnected < 1 || g_connected < 2) && now_ms() < end);
    CHECK(g_disconnected == 1 && g_last_reason == PT_QUIT, "they quit");
    CHECK(g_connected == 2 && p->state == PT_PEER_CONNECTED, "and are back");
    CHECK(PT_Send((PT_Context *)g_ctx, (PT_Peer *)p, MSG_TYPE, "hi", 2) ==
          PT_OK, "the new link carries");
    PT_Poll((PT_Context *)g_ctx);
    memset(&f, 0, sizeof(f));
    wait_fd(again, POLLIN, WAIT_MS);
    pump_for(again, &f, 4 + 2);
    CHECK(f.total >= 2 && !f.end, "to them");
    close(again);
}

static void test_posix_gone_and_back(void)
{
    unsigned long local_ip = g_ctx->local_ip;
    int own = g_ctx->own_count;

    printf("[posix_gone_and_back]\n");
    if (PT_StartDiscovery((PT_Context *)g_ctx) != PT_OK) {
        CHECK(0, "discovery");
        return;
    }
    gone_and_back(0);
    gone_and_back(1);
    PT_StopAnnouncing((PT_Context *)g_ctx);
    reset_all_peers();
    g_ctx->discovery_listening = 0;
    g_ctx->local_ip = local_ip;
    g_ctx->own_count = own;
}

/* A non-blocking socket call is not supposed to be interrupted, so the
   signal is faked: this recv() takes precedence over the library's. */
static int g_eintr;

ssize_t recv(int fd, void *buf, size_t len, int flags)
{
    if (g_eintr > 0) {
        g_eintr--;
        errno = EINTR;
        return -1;
    }
    return recvfrom(fd, buf, len, flags, NULL, NULL);
}

static void test_posix_interrupted_recv(void)
{
    int sv[2], i, closed = 0;
    PT_Event ev;
    PT_Peer_Internal *p;
    static const unsigned char wire[] = {0, 2, MSG_TYPE, 0, 'h', 'i'};

    printf("[posix_interrupted_recv]\n");
    if (tcp_pair(sv) != 0) { CHECK(0, "tcp pair"); return; }
    p = connected_on(sv[0]);
    CHECK(write(sv[1], wire, sizeof(wire)) == (ssize_t)sizeof(wire), "data");
    CHECK(wait_fd(sv[0], POLLIN, WAIT_MS), "arrived");
    g_eintr = 1;
    for (i = 0; i < 20; i++) {
        if (!g_ctx->platform_ops->next_event(g_ctx, &ev)) continue;
        closed += ev.type == PT_EVT_CLOSED;
    }
    CHECK(g_eintr == 0, "the interruption happened");
    CHECK(closed == 0, "not reported as a closed link");
    CHECK(p->tcp_recv_len == sizeof(wire),
          "the data is read on a later round, not a close");
    close(sv[1]);
    reset_all_peers();
}

/* A log sink that forwards to PT_DebugSend must not reach the network once
   the backend is shut down. */
static PT_Context *g_sink_ctx;
static int g_sends_after_shutdown, g_is_shut;

static PT_Status count_broadcast(PT_Context_Internal *c, unsigned short p,
                                 const void *d, size_t l)
{
    (void)c; (void)p; (void)d; (void)l;
    if (g_is_shut) g_sends_after_shutdown++;
    return PT_OK;
}

static void logging_shutdown(PT_Context_Internal *c)
{
    (void)c;
    g_is_shut = 1;
    CLOG_WARN("streams released");
}

static void debug_sink(const char *msg, int len, void *u)
{
    (void)u;
    PT_DebugSend(g_sink_ctx, msg, (size_t)len);
}

/* A TCP caller that never announces must not hold its slot for ever. */
static void test_unannounced_times_out(void)
{
    PT_PlatformOps *saved;
    PT_PlatformPeer incoming;
    PT_Peer_Internal *p;
    int listening = g_ctx->discovery_listening;

    printf("[unannounced_times_out]\n");
    reset_all_peers();
    saved = install_mock_ops();
    g_ctx->current_time = 1000;
    g_ctx->discovery_listening = 1;
    memset(&incoming, 0, sizeof(incoming));
    incoming.tcp_fd = -1;
    p = incoming_from(inet_addr("10.0.0.77"),
                                      &incoming);
    CHECK(p != NULL, "accepted");
    if (p) {
        pt_handle_peer_disconnect(g_ctx, p, PT_DISCONNECT_ERROR);
        g_ctx->current_time = 1000 + PT_DISCOVERY_TIMEOUT + 1;
        pt_discovery_check_timeouts(g_ctx);
        CHECK(!p->in_use, "nameless slot freed");
    }
    g_ctx->discovery_listening = listening;
    g_ctx->platform_ops = saved;
    reset_all_peers();
}

/* An empty name could not be announced; a default is used. */
static void test_empty_name(void)
{
    char saved[PT_NAME_MAX + 1];

    printf("[empty_name]\n");
    strcpy(saved, g_ctx->name);
    CHECK(PT_SetName((PT_Context *)g_ctx, "") == PT_OK, "accepted");
    CHECK(strcmp(g_ctx->name, "peer") == 0, "default name used");
    PT_SetName((PT_Context *)g_ctx, saved);
}

/* The block holds each peer's struct and the buffers it uses, end to end,
   and nothing else.  POSIX sends straight from the queue. */
static void test_memory_accounted(void)
{
    const PT_Peer_Internal *p = g_ctx->peers;
    const unsigned char *end =
        (const unsigned char *)(p + g_ctx->max_peers);
    int i, ok = (const unsigned char *)p == g_ctx->memory_block;

    printf("[memory_accounted]\n");
    for (i = 0; i < g_ctx->max_peers; i++, p++) {
        ok = ok && p->tcp_send_buf == NULL && p->tcp_recv_buf == end;
        end += p->tcp_recv_size;
        ok = ok && p->reassembly_buf == end;
        end += p->reassembly_buf_size;
        ok = ok && p->txq == end;
        end += p->txq_size;
    }
    CHECK(ok, "no padding, no unused buffer");
}

/* Shuts the context down, so it runs last. */
static void test_shutdown_log_sink(PT_Context *pub)
{
    static PT_PlatformOps ops;
    PT_PlatformOps *real = g_ctx->platform_ops;

    printf("[shutdown_log_sink]\n");
    reset_all_peers();
    real->shutdown(g_ctx);
    memset(&ops, 0, sizeof(ops));
    ops.udp_broadcast = count_broadcast;
    ops.shutdown = logging_shutdown;
    ops.tcp_disconnect = mock_tcp_disconnect;
    ops.tcp_read       = mock_tcp_read;
    g_ctx->platform_ops = &ops;
    PT_StartDebugBroadcast(pub, 0);
    g_sink_ctx = pub;
    g_is_shut = g_sends_after_shutdown = 0;
    clog_set_network_sink(debug_sink, NULL);
    PT_Shutdown(pub);
    clog_set_network_sink(NULL, NULL);
    CHECK(g_sends_after_shutdown == 0, "no send through released streams");
}

/* ------------------------------------------------------------------ */
/* Misuse that is cheap to refuse                                       */
/* ------------------------------------------------------------------ */

static void test_misuse(void)
{
    PT_PlatformOps *saved;
    PT_Peer_Internal *p;

    printf("[misuse]\n");
    saved = install_mock_ops();
    reset_all_peers();
    reset_recorders();
    p = fresh_peer(PT_PEER_DISCOVERED);
    dial_at(p, 0);
    p->in_use = 0;
    CHECK(PT_Connect((PT_Context *)g_ctx, (PT_Peer *)p) ==
          PT_ERR_INVALID_ARG && g_connect_calls == 0,
          "no dial from a freed slot");

    p = fresh_peer(PT_PEER_CONNECTED);
    CHECK(PT_Send((PT_Context *)g_ctx, (PT_Peer *)p,
                  PT_MSG_TYPE_GOODBYE, "x", 1) == PT_ERR_INVALID_ARG &&
          PT_Send((PT_Context *)g_ctx, (PT_Peer *)p,
                  PT_MSG_TYPE_KEEPALIVE, "x", 1) == PT_ERR_INVALID_ARG && g_tcp_sends == 0,
          "the library's own message types are not sent for the app");
    g_ctx->platform_ops = saved;
    reset_all_peers();
}

static int g_shutdowns, g_shutdowns_in_callback;
static void (*g_real_shutdown)(PT_Context_Internal *);

static void counting_shutdown(PT_Context_Internal *ctx)
{
    g_shutdowns++;
    g_real_shutdown(ctx);
}

static void shut_down_from_disc(PT_Peer *peer, PT_DisconnectReason r, void *ud)
{
    (void)peer; (void)r;
    PT_Shutdown((PT_Context *)ud);
    g_shutdowns_in_callback = g_shutdowns;
}

static void shut_down_from_msg(PT_Peer *peer, unsigned char type,
                               const void *d, size_t n, void *ud)
{
    (void)peer; (void)d; (void)n; (void)type;
    g_messages++;
    PT_Shutdown((PT_Context *)ud);
    g_shutdowns_in_callback = g_shutdowns;
}

/* PT_Shutdown inside a callback must not free what the library is still
   using: it takes effect as the call that ran the callback returns. */
static void test_shutdown_inside_callback(int from_poll)
{
    static PT_PlatformOps ops;
    static const unsigned char TWO[12] = {
        0x00, 0x02, MSG_TYPE, 0x00, 'h', 'i',
        0x00, 0x02, MSG_TYPE, 0x00, 'h', 'o' };
    PT_Context *pub;
    PT_Peer_Internal *p;

    printf("[shutdown_inside_callback %d]\n", from_poll);
    if (PT_Init(&pub, "seam-test") != PT_OK) { CHECK(0, "init"); return; }
    g_ctx = (PT_Context_Internal *)pub;
    g_ctx->peer_top = g_ctx->max_peers; /* tests fill records */
    g_real_shutdown = g_ctx->platform_ops->shutdown;
    ops = *g_ctx->platform_ops;
    ops.shutdown = counting_shutdown;
    ops.tcp_disconnect = mock_tcp_disconnect;
    ops.tcp_read       = mock_tcp_read;
    ops.tcp_send = mock_tcp_send;
    ops.next_event = mock_next_event;
    g_ctx->platform_ops = &ops;
    reset_recorders();
    g_shutdowns = 0;
    g_shutdowns_in_callback = -1;

    p = fresh_peer(PT_PEER_CONNECTED);
    g_ctx->peer_count = 1;
    if (from_poll) {
        PT_OnMessage(pub, MSG_TYPE, shut_down_from_msg, pub);
        g_script[0].type = PT_EVT_DATA;
        g_script[0].peer = p;
        g_script[0].bytes = TWO;
        g_script[0].len = sizeof(TWO);
        g_script_n = 1;
        g_script_cursor = 0;
        PT_Poll(pub);
        CHECK(g_messages == 1, "nothing delivered after the shutdown");
        g_script_n = g_script_cursor = 0;
    } else {
        PT_OnDisconnected(pub, shut_down_from_disc, pub);
        PT_Disconnect(pub, (PT_Peer *)p);
    }
    CHECK(g_shutdowns_in_callback == 0, "not torn down under the callback");
    CHECK(g_shutdowns == 1, "torn down once the call returned");
}

unsigned short seam_port[3];

/* Ports the system says are free.  Every probe socket is held until all are
   picked; TCP and UDP number theirs apart, so pick again until all differ. */
static void pick_ports(void)
{
    static const int type[3] = {SOCK_DGRAM, SOCK_STREAM, SOCK_DGRAM};
    int fd[3];
    int i;

    do {
        for (i = 0; i < 3; i++) {
            struct sockaddr_in sa;
            socklen_t len = sizeof(sa);

            fd[i] = socket(AF_INET, type[i], 0);
            memset(&sa, 0, sizeof(sa));
            sa.sin_family = AF_INET;
            if (bind(fd[i], (struct sockaddr *)&sa, sizeof(sa)) != 0 ||
                getsockname(fd[i], (struct sockaddr *)&sa, &len) != 0) exit(2);
            seam_port[i] = ntohs(sa.sin_port);
        }
        for (i = 0; i < 3; i++) close(fd[i]);
    } while (seam_port[0] == seam_port[1] || seam_port[1] == seam_port[2]);
}

/* ------------------------------------------------------------------ */
/* What is reported, when, and how often                               */
/* ------------------------------------------------------------------ */

/* Nothing that arrives before PT_StartDiscovery is reported. */
static void test_nothing_before_start(void)
{
    unsigned char pkt[PT_DISCOVERY_MAX];
    PT_PlatformPeer in;
    size_t len = build_discovery(pkt, PT_WIRE_VERSION,
                                 PT_DISCOVERY_FLAG_ANNOUNCE, "Early");

    printf("[nothing_before_start]\n");
    reset_all_peers();
    reset_recorders();
    memset(&in, 0, sizeof(in));
    in.tcp_fd = -1;
    g_ctx->discovery_listening = 0;
    pt_discovery_receive(g_ctx, pkt, len, 0x0A000009UL);
    CHECK(g_ctx->peer_count == 0 && g_discovered == 0, "no peer is reported");
    CHECK(pt_handle_incoming_connection(g_ctx, 0x0A000009UL, &in) == NULL &&
          g_connected == 0, "no caller is taken");
}

/* A fast datagram longer than the receive buffer is not copied into it. */
static void test_fast_oversize_incoming(void)
{
    static unsigned char pkt[3 + PT_MAX_FAST_SIZE + 1];
    PT_Peer_Internal *p;

    printf("[fast_oversize_incoming]\n");
    reset_all_peers();
    reset_recorders();
    p = fresh_peer(PT_PEER_CONNECTED);
    p->ip_addr = 0x0A000005UL;
    pkt[0] = (unsigned char)((PT_MAX_FAST_SIZE + 1) >> 8);
    pkt[1] = (unsigned char)((PT_MAX_FAST_SIZE + 1) & 0xFF);
    pkt[2] = MSG_TYPE;
    pt_messaging_process_udp_data(g_ctx, pkt, sizeof(pkt), 0x0A000005UL);
    CHECK(g_messages == 0, "one byte over the limit is dropped");
    pkt[0] = (unsigned char)(PT_MAX_FAST_SIZE >> 8);
    pkt[1] = (unsigned char)(PT_MAX_FAST_SIZE & 0xFF);
    pt_messaging_process_udp_data(g_ctx, pkt, sizeof(pkt) - 1, 0x0A000005UL);
    CHECK(g_messages == 1, "the limit itself is delivered");
    reset_all_peers();
}

/* Faults that come back with every announcement are told once a minute. */
static void test_repeated_faults(void)
{
    unsigned char pkt[PT_DISCOVERY_MAX];
    PT_PlatformOps *saved;
    unsigned long saved_time = g_ctx->current_time;
    size_t len = build_discovery(pkt, PT_WIRE_VERSION,
                                 PT_DISCOVERY_FLAG_ANNOUNCE, "Extra");
    int i;

    printf("[repeated_faults]\n");
    saved = install_mock_ops();
    reset_all_peers();
    reset_recorders();
    g_ctx->current_time = 5000;
    g_ctx->slots_warned = 0;
    for (i = 0; i < g_ctx->max_peers; i++) {
        g_ctx->peers[i].in_use = 1;
        g_ctx->peers[i].ip_addr = 0x0B000001UL + (unsigned long)i;
    }
    heard(pkt, len, 0x0A000009UL);
    heard(pkt, len, 0x0A000009UL);
    CHECK(g_errors == 1 && g_last_error == PT_ERR_NO_ROOM,
          "no peer slot: told once");
    g_ctx->current_time += PT_WARN_INTERVAL;
    heard(pkt, len, 0x0A000009UL);
    CHECK(g_errors == 2, "and again a minute later");
    reset_all_peers();

    g_mock_ops.udp_broadcast = mock_udp_broadcast_fails;
    g_ctx->announce_warned = 0;
    g_log_want = "Could not announce";
    g_log_hits = 0;
    clog_set_network_sink(count_log, NULL);
    pt_discovery_broadcast(g_ctx);
    pt_discovery_broadcast(g_ctx);
    CHECK(g_log_hits == 1, "a failed announcement is logged once");
    clog_set_network_sink(NULL, NULL);

    g_ctx->platform_ops = saved;
    g_ctx->current_time = saved_time;
    g_ctx->announce_warned = g_ctx->slots_warned = 0;
}

/* An automatic dial that fails is reported; so is one held behind a close. */
/* TickCount wraps after 828 days: what was stamped or armed before is then
   far ahead of the clock.  Through PT_Poll, which has tests of its own
   before it calls the sweeps. */
#define BEFORE_THE_WRAP 71000000UL
static PT_Peer_Internal *connected_mock(void);

static void test_mesh_timer_after_wrap(void)
{
    PT_PlatformOps *saved = install_mock_ops();
    PT_Peer_Internal *p;

    printf("[mesh_timer_after_wrap]\n");
    reset_all_peers();
    reset_recorders();
    p = fresh_peer(PT_PEER_DISCOVERED);
    p->ip_addr = 0x0A000003UL;
    dial_at(p, 0);
    g_ctx->local_ip = 0x0A000002UL;
    g_ctx->peer_count = 1;
    g_ctx->auto_mesh = 1;
    g_ctx->mesh_dial_timer = pt_platform_time() + BEFORE_THE_WRAP;
    PT_Poll((PT_Context *)g_ctx);
    CHECK(p->dial == PT_DIAL_PENDING, "auto-mesh dials after the clock wrapped");

    p->state = PT_PEER_DISCOVERED;
    dial_at(p, 0);
    g_ctx->mesh_dial_timer = pt_platform_time();
    PT_Poll((PT_Context *)g_ctx);
    CHECK(p->dial == PT_DIAL_PENDING, "and at the very second its timer names");
    g_ctx->auto_mesh = 0;
    g_ctx->platform_ops = saved;
    reset_all_peers();
}

/* An announcement or a leave of one run of the program at ip. */
static void heard_run(int flag, unsigned char run, unsigned long ip)
{
    unsigned char pkt[64];
    size_t len = build_discovery(pkt, PT_WIRE_VERSION, (unsigned char)flag,
                                 "Bob");

    pkt[PT_DISCOVERY_RUN] = run;
    heard(pkt, len, ip);
}

/* A leave that the network held up must not end what a later run of the
   program has begun.  The run number tells them apart. */
static void test_late_leave(void)
{
    PT_PlatformPeer caller;
    PT_Peer_Internal *p;
    const unsigned long ip = 0x0A000009UL;

    printf("[late_leave]\n");
    reset_all_peers();
    reset_recorders();
    CHECK(g_ctx->discovery_pkt[PT_DISCOVERY_RUN] != 0,
          "our announcements carry our run number");

    g_ctx->discovery_listening = 1;
    heard_run(PT_DISCOVERY_FLAG_ANNOUNCE, 1, ip);
    heard_run(PT_DISCOVERY_FLAG_ANNOUNCE, 2, ip);    /* it restarted */
    heard_run(PT_DISCOVERY_FLAG_LEAVE, 1, ip);
    CHECK(g_ctx->peer_count == 1,
          "the leave of an earlier run is ignored");
    heard_run(PT_DISCOVERY_FLAG_LEAVE, 2, ip);
    CHECK(g_ctx->peer_count == 0, "its own leave ends it");

    /* the slot used again, by a caller nobody has heard announce */
    g_ctx->peers[0].run = 1;
    memset(&caller, 0, sizeof(caller));
    p = pt_handle_incoming_connection(g_ctx, ip, &caller);
    CHECK(p == &g_ctx->peers[0] && p->run == 0, "its run is not known");
    heard_run(PT_DISCOVERY_FLAG_LEAVE, 2, ip);
    CHECK(g_ctx->peer_count == 0, "so any leave of its address ends it");
    reset_all_peers();
}

static void test_stamps_after_wrap(void)
{
    PT_Peer_Internal *p = connected_mock();
    PT_PlatformOps *saved;
    PT_Parting parting;

    printf("[stamps_after_wrap]\n");
    pt_parting_begin(&parting, p);
    parting.since = BEFORE_THE_WRAP;
    g_ctx->current_time = 5;
    CHECK(!pt_parting_over(&parting, g_ctx), "a close goes on across the wrap");
    g_ctx->current_time = 5 + PT_TCP_TIMEOUT;
    CHECK(pt_parting_over(&parting, g_ctx), "and is still given up in time");
    pt_parting_release(&parting);

    /* a fast message from before the wrap must not pass for a new one */
    g_ctx->current_time = 100;
    p->last_udp = p->last_fast = BEFORE_THE_WRAP;
    p->last_tcp_activity = 100;
    p->last_tcp_send = 100 - PT_KEEPALIVE_INTERVAL;
    saved = install_mock_ops();
    g_tcp_sends = 0;
    pt_check_peer_timeouts(g_ctx);
    CHECK(p->last_udp == 100, "the stamp of theirs is pulled back");
    CHECK(g_tcp_sends == 1, "ours does not put a keep-alive off");
    g_ctx->platform_ops = saved;
    reset_all_peers();
}

/* A discovered peer above this machine, at time 100, whose dials fail. */
static PT_Peer_Internal *undialled_peer(void)
{
    PT_Peer_Internal *p;

    g_mock_ops.tcp_connect = mock_tcp_connect_fails;
    reset_all_peers();
    reset_recorders();
    p = fresh_peer(PT_PEER_DISCOVERED);
    p->ip_addr = 0x0A000003UL;
    dial_at(p, 0);
    g_ctx->local_ip = 0x0A000002UL;
    g_ctx->peer_count = 1;
    g_ctx->current_time = 100;
    return p;
}

/* PT_Connect's dial is the app's, whatever auto-mesh did before. */
static void test_app_dial_after_auto_mesh(void)
{
    PT_PlatformOps *saved = install_mock_ops();
    PT_Peer_Internal *p;

    printf("[app_dial_after_auto_mesh]\n");
    p = undialled_peer();
    g_ctx->auto_mesh = 1;
    g_ctx->mesh_dial_timer = 0;
    pt_mesh_dial_sweep(g_ctx);
    CHECK(g_errors == 1, "auto-mesh's dial is reported");
    reset_recorders();
    CHECK(PT_Connect((PT_Context *)g_ctx, (PT_Peer *)p) == PT_ERR_DIAL_FAILED,
          "the app's dial fails too");
    dial_at(p, g_ctx->current_time);
    pt_complete_connect(g_ctx, p, 0);
    CHECK(g_errors == 1, "and the app's own, within the same minute");
    g_ctx->auto_mesh = 0;
    g_ctx->platform_ops = saved;
    reset_all_peers();
}

/* A dial PT_Connect is holding for a closing link is not auto-mesh's to
   make, or its failure would be muted as auto-mesh's are. */
static void test_held_dial_is_the_apps(void)
{
    PT_PlatformOps *saved = install_mock_ops();
    PT_Peer_Internal *p;

    printf("[held_dial_is_the_apps]\n");
    p = undialled_peer();
    p->dial_warned = 100;
    p->dial = PT_DIAL_WAITING;
    g_ctx->auto_mesh = 1;
    g_ctx->mesh_dial_timer = 0;
    pt_mesh_dial_sweep(g_ctx);
    CHECK(p->dial == PT_DIAL_WAITING && !p->auto_dial, "the sweep leaves a held dial");
    g_ctx->auto_mesh = 0;
    PT_Poll((PT_Context *)g_ctx);
    CHECK(g_errors == 1, "its failure is reported");
    g_ctx->platform_ops = saved;
    reset_all_peers();
}

static void test_failed_dials_reported(void)
{
    PT_PlatformOps *saved;
    PT_Peer_Internal *p;

    printf("[failed_dials_reported]\n");
    saved = install_mock_ops();
    g_mock_ops.tcp_connect = mock_tcp_connect_fails;
    reset_all_peers();
    reset_recorders();
    p = fresh_peer(PT_PEER_DISCOVERED);
    dial_at(p, 0);
    p->ip_addr = 0x0A000003UL;
    g_ctx->local_ip = 0x0A000002UL;
    g_ctx->peer_count = 1;
    g_ctx->current_time = 100;
    g_ctx->auto_mesh = 1;
    g_ctx->mesh_dial_timer = 0;
    pt_mesh_dial_sweep(g_ctx);
    CHECK(g_errors == 1 && g_last_error == PT_ERR_DIAL_FAILED,
          "auto-mesh: the failure reaches PT_OnError");
    g_ctx->current_time += PT_MESH_RETRY_INTERVAL;
    pt_mesh_dial_sweep(g_ctx);
    CHECK(g_errors == 1, "auto-mesh: not at every retry");
    g_ctx->auto_mesh = 0;

    reset_recorders();
    p->dial = PT_DIAL_WAITING;
    p->auto_dial = 0;                   /* PT_Connect's, so always reported */
    PT_Poll((PT_Context *)g_ctx);
    CHECK(g_errors == 1 && p->state == PT_PEER_DISCONNECTED && p->dial != PT_DIAL_WAITING,
          "held dial: the failure is reported");

    p->state = PT_PEER_CONNECTED;
    p->linked = 1;
    CHECK(PT_Connect((PT_Context *)g_ctx, (PT_Peer *)p) == PT_OK &&
          p->dial != PT_DIAL_PENDING, "PT_Connect on a connected peer: PT_OK");

    reset_recorders();
    CHECK(PT_Connect((PT_Context *)g_ctx, (PT_Peer *)p) == PT_OK, "connected");
    p->state = PT_PEER_DISCOVERED;
    g_ctx->platform_ops = saved;
    reset_all_peers();
}

/* Each dial the app makes is reported, each peer of auto-mesh's gets its own
   turn, and one that never connected is not called disconnected. */
static void test_each_dial_reported(void)
{
    PT_PlatformOps *saved;
    PT_Peer_Internal *p, *q;
    int i;

    printf("[each_dial_reported]\n");
    saved = install_mock_ops();
    reset_all_peers();
    reset_recorders();
    p = fresh_peer(PT_PEER_DISCOVERED);
    dial_at(p, 0);
    p->ip_addr = 0x0A000003UL;
    g_ctx->peer_count = 1;
    g_ctx->current_time = 100;
    for (i = 0; i < 2; i++) {
        TAKEN(PT_Connect((PT_Context *)g_ctx, (PT_Peer *)p));
        pt_complete_connect(g_ctx, p, 0);
    }
    CHECK(g_errors == 2, "both of the app's dials are reported");
    CHECK(PT_GetPeerState((PT_Peer *)p) == PT_PEER_DISCOVERED,
          "never connected: still discovered");

    g_mock_ops.tcp_connect = mock_tcp_connect_fails;
    q = pt_alloc_peer(g_ctx);
    q->ip_addr = 0x0A000004UL;
    g_ctx->peer_count = 2;
    g_ctx->local_ip = 0x0A000002UL;
    g_ctx->auto_mesh = 1;
    g_ctx->mesh_dial_timer = 0;
    reset_recorders();
    pt_mesh_dial_sweep(g_ctx);
    CHECK(g_errors == 2, "auto-mesh: one report for each peer");
    g_ctx->current_time += 60;
    reset_recorders();
    pt_mesh_dial_sweep(g_ctx);
    CHECK(g_errors == 2, "and again a minute later");
    g_ctx->auto_mesh = 0;
    g_ctx->platform_ops = saved;
    reset_all_peers();
}

/* The reason the system gives reaches PT_OnError. */
static void test_posix_dial_says_refused(void)
{
    PT_Peer_Internal *p;
    unsigned short saved = seam_port[1];
    struct sockaddr_in addr;
    socklen_t len = sizeof(addr);
    int fd;
    unsigned long end;

    printf("[posix_dial_says_refused]\n");
    fd = socket(AF_INET, SOCK_STREAM, 0);      /* a port nothing listens on */
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    bind(fd, (struct sockaddr *)&addr, sizeof(addr));
    getsockname(fd, (struct sockaddr *)&addr, &len);
    seam_port[1] = ntohs(addr.sin_port);
    close(fd);      /* BSD drops a SYN to a bound socket without answering */
    reset_all_peers();
    reset_recorders();
    p = fresh_peer(PT_PEER_DISCOVERED);
    dial_at(p, 0);
    p->ip_addr = htonl(INADDR_LOOPBACK);
    g_ctx->peer_count = 1;
    CHECK(PT_Connect((PT_Context *)g_ctx, (PT_Peer *)p) == PT_OK, "dialling");
    end = now_ms() + WAIT_MS;
    while (!g_errors && now_ms() < end) {
        PT_Poll((PT_Context *)g_ctx);
        usleep(1000);
    }
    CHECK(g_errors == 1 && !strcmp(g_last_desc, "Connection refused"),
          "refused, and it says so");
    seam_port[1] = saved;
    reset_all_peers();
}

/* A dial the system refuses at once fails in PT_Connect itself. */
static void test_posix_dial_refused_at_once(void)
{
    PT_Peer_Internal *p;

    printf("[posix_dial_refused_at_once]\n");
    reset_all_peers();
    p = fresh_peer(PT_PEER_DISCOVERED);
    dial_at(p, 0);
    p->ip_addr = htonl(0xFFFFFFFFUL);   /* no TCP to the broadcast address */
    CHECK(posix_get_ops()->tcp_connect(g_ctx, p) == PT_ERR_DIAL_FAILED,
          "it says so");
    CHECK(p->platform_peer.tcp_fd == -1, "and keeps no socket");
    reset_all_peers();
}

/* The largest and smallest of everything is taken, one more is not. */
static void test_exact_limits(void)
{
    static unsigned char big[PT_MAX_FAST_SIZE + 1];
    static const unsigned char EMPTY[3] = { 0x00, 0x00, MSG_TYPE };
    static const unsigned char FRAME[8] = {
        0x00, 0x04, MSG_TYPE, 0x00, 'A', 'B', 'C', 'D' };
    static const unsigned char PAST[12] = {    /* chunk 1 of 1 */
        0x00, 0x04, MSG_TYPE, PT_CHUNK_FLAG, 0x00, 0x01, 0x00, 0x01,
        'A', 'B', 'C', 'D' };
    static const char LONGEST[] = "abcdefghijklmnopqrstuvwxyz12345";
    PT_Context *pub = (PT_Context *)g_ctx;
    PT_PlatformOps *saved = install_mock_ops();
    PT_Peer_Internal *p;
    unsigned char pkt[PT_DISCOVERY_MAX];
    char text[300];
    size_t len, size;

    printf("[exact_limits]\n");
    reset_all_peers();
    p = fresh_peer(PT_PEER_CONNECTED);
    p->ip_addr = 0x0A000005UL;
    reset_recorders();
    g_ctx->message_types[MSG_TYPE] = PT_RELIABLE;
    CHECK(PT_Send(pub, (PT_Peer *)p, MSG_TYPE, NULL, 0) == PT_OK,
          "no data and no length is a message");

    g_ctx->message_types[MSG_TYPE] = PT_FAST;
    CHECK(PT_Send(pub, (PT_Peer *)p, MSG_TYPE, big, PT_MAX_FAST_SIZE) == PT_OK,
          "the largest fast message goes");
    CHECK(PT_Send(pub, (PT_Peer *)p, MSG_TYPE, big, PT_MAX_FAST_SIZE + 1) ==
          PT_ERR_TOO_LONG, "one byte more does not");
    g_ctx->message_types[MSG_TYPE] = PT_RELIABLE;

    reset_recorders();
    pt_messaging_process_udp_data(g_ctx, EMPTY, sizeof(EMPTY), p->ip_addr);
    CHECK(g_messages == 1 && g_last_msg_len == 0, "an empty datagram message");

    size = p->tcp_recv_size;
    p->tcp_recv_size = sizeof(FRAME);
    reset_recorders();
    feed_bytes(p, FRAME, sizeof(FRAME));
    CHECK(g_messages == 1 && g_errors == 0,
          "a frame that just fits the buffer");
    p->tcp_recv_size = size;

    reset_recorders();
    feed_bytes(p, PAST, sizeof(PAST));
    CHECK(g_messages == 0, "a chunk past its total is not taken");

    reset_all_peers();
    len = build_discovery(pkt, PT_WIRE_VERSION,
                          PT_DISCOVERY_FLAG_ANNOUNCE, LONGEST);
    heard(pkt, len, 0x0A000009UL);
    p = pt_find_peer_by_ip(g_ctx, 0x0A000009UL);
    CHECK(p && strcmp(p->name, LONGEST) == 0, "a name of 31 bytes, whole");

    memset(text, 'x', sizeof(text));
    g_ctx->debug_port = 7356;
    reset_recorders();
    PT_DebugSend(pub, text, sizeof(text));
    CHECK(g_udp_last_len == 255 && g_udp_last[0] == '[' &&
          g_udp_last[253] == 'x' && g_udp_last[254] == '\n',
          "a long debug line is cut to fit");
    g_ctx->debug_port = 0;

    g_ctx->platform_ops = saved;
    reset_all_peers();
}

/* The one block: every peer's buffers lie after the peers array and after
   each other, all of it writable, and no slot looks connected. */
static void test_memory_layout(void)
{
    static PT_Context_Internal c;
    unsigned char *end;
    int i;

    printf("[memory_layout]\n");
    CHECK(pt_memory_allocate(&c) == 0, "allocated");
    CHECK(c.max_peers == PT_MAX_PEERS &&
          (void *)c.peers == c.memory_block, "the default peers, first");
    end = (unsigned char *)(c.peers + c.max_peers);
    for (i = 0; i < c.max_peers; i++) {
        PT_Peer_Internal *p = &c.peers[i];

        CHECK(p->tcp_recv_buf == end &&
              p->tcp_recv_size == PT_DEFAULT_TCP_RECV &&
              p->tcp_send_buf == NULL &&
              p->tcp_send_size == PT_DEFAULT_TCP_SEND,
              "receive buffer next, the kernel keeps the send buffer");
        CHECK(p->reassembly_buf == end + p->tcp_recv_size &&
              p->reassembly_buf_size == PT_MAX_MESSAGE_SIZE,
              "then the reassembly buffer");
        CHECK(p->txq == p->reassembly_buf + PT_MAX_MESSAGE_SIZE &&
              p->txq_size == PT_TXQ_SIZE(PT_DEFAULT_BACKLOG),
              "then the queue");
        end = p->txq + p->txq_size;
        CHECK(!p->in_use && p->platform_peer.tcp_fd < 0, "free, no socket");
        memset(p->tcp_recv_buf, 0xA5, (size_t)(end - p->tcp_recv_buf));
    }
    pt_memory_free(&c);
}

/* Nothing of the last peer in a slot is left for the next. */
/* With more records than links a record borrows one: from nobody busy,
   from nobody past the table, and a dial waits for one on its way out. */
static void test_spare_records(void)
{
    PT_Context *pub = (PT_Context *)g_ctx;
    PT_PlatformOps *saved = install_mock_ops();
    PT_Peer_Internal was[3], *p = g_ctx->peers;
    PT_PlatformPeer call;
    int was_max = g_ctx->max_peers, was_top = g_ctx->peer_top, i;

    printf("[spare_records]\n");
    reset_all_peers();
    reset_recorders();
    memcpy(was, p, sizeof(was));
    g_ctx->max_peers = 3;
    g_ctx->peer_top = 3;
    for (i = 0; i < 3; i++) {
        p[i].in_use = 1;
        p[i].state = i < 2 ? PT_PEER_CONNECTED : PT_PEER_DISCOVERED;
        p[i].ip_addr = ip_from_bytes(10, 0, 3, (unsigned)i + 1);
        dial_at(&p[i], 0);
    }
    g_ctx->peer_count = 3;
    p[2].tcp_recv_buf = NULL;
    g_connect_calls = 0;

    CHECK(PT_Connect(pub, (PT_Peer *)&p[2]) == PT_ERR_NO_ROOM,
          "every link is taken");
    p[1].txq_holder = &p[1];
    CHECK(PT_Connect(pub, (PT_Peer *)&p[2]) == PT_ERR_NO_ROOM &&
          p[2].dial != PT_DIAL_WAITING, "one with a queue that stays up is no help");
    p[1].txq_holder = NULL;
    p[0].state = PT_PEER_DISCONNECTED;
    p[0].txq_holder = &p[0];
    CHECK(PT_Connect(pub, (PT_Peer *)&p[2]) == PT_OK && p[2].dial == PT_DIAL_WAITING &&
          g_connect_calls == 0, "one on its way out: the dial waits");

    p[2].auto_dial = 0;
    p[2].dial = PT_DIAL_IDLE;
    g_ctx->auto_mesh = 1;
    g_ctx->mesh_dial_timer = 0;
    p[2].mesh_wait = 0;
    g_ctx->local_ip = ip_from_bytes(10, 0, 3, 0);
    pt_mesh_dial_sweep(g_ctx);
    CHECK(p[2].dial == PT_DIAL_WAITING && p[2].auto_dial, "auto-mesh waits for it too");
    g_ctx->auto_mesh = 0;
    p[2].auto_dial = 0;
    p[2].dial = PT_DIAL_IDLE;

    p[0].state = PT_PEER_CONNECTED;
    p[0].txq_holder = NULL;
    p[2].in_use = 0;
    g_ctx->peer_count = 2;
    g_ctx->slots_warned = 0;
    g_ctx->current_time = 1000;
    pt_platform_peer_clear(&call);
    g_list_whole = 0;
    g_listed = g_ctx;
    PT_OnError(pub, note_list, NULL);
    CHECK(incoming_from(ip_from_bytes(10, 0, 3, 9), &call) == NULL &&
          g_errors == 1 && g_last_error == PT_ERR_NO_ROOM,
          "a caller with no link to give it is told of");
    CHECK(g_list_whole, "no record of his in the list meanwhile");
    PT_OnError(pub, on_err, NULL);
    CHECK(!p[2].in_use && g_ctx->peer_count == 2, "and not kept");
    incoming_from(ip_from_bytes(10, 0, 3, 10), &call);
    CHECK(g_errors == 1, "told once, not at every call");

    /* the record past the table has idle buffers */
    memcpy(&p[2], &was[2], sizeof(p[2]));
    p[2].in_use = 0;
    p[1].tcp_recv_buf = NULL;
    g_ctx->max_peers = 2;
    CHECK(!pt_memory_lend(g_ctx, &p[1]), "nothing is borrowed past the end");

    memcpy(p, was, sizeof(was));
    g_ctx->max_peers = was_max;
    g_ctx->peer_top = was_top;
    g_ctx->platform_ops = saved;
    reset_all_peers();
}

static void test_reused_slot_starts_clean(void)
{
    PT_Peer_Internal *p, *q;
    PT_Peer_Internal was;

    printf("[reused_slot_starts_clean]\n");
    reset_all_peers();
    p = pt_alloc_peer(g_ctx);
    was = *p;
    p->name[0] = 'x';
    p->addr_str[0] = 'x';
    p->ip_addr = 1;
    p->app_data = p;
    p->last_seen = p->last_tcp_activity = p->last_udp = 2;
    p->last_tcp_send = p->connect_start = p->mesh_wait = 3;
    p->inbound = p->linked = p->auto_dial = p->held = 1;
    p->dial = PT_DIAL_WAITING;
    p->dial_why = PT_WHY_REFUSED;
    p->backoff = PT_BACKOFF_MAX;
    p->dial_warned = p->reassembly_type = 1;
    p->tcp_recv_len = p->reassembly_total = p->reassembly_received = 4;
    p->txq_head = p->txq_len = 5;
    p->tx_failed = 1;
    p->last_fast = 7;
    p->in_use = 0;

    q = pt_alloc_peer(g_ctx);
    CHECK(q == p, "the same slot");
    CHECK((q->name[0] | q->addr_str[0]) == 0 && q->ip_addr == 0 &&
          q->app_data == NULL && q->state == PT_PEER_DISCOVERED,
          "no name, address or data");
    CHECK((q->last_seen | q->last_tcp_activity | q->last_udp |
           q->last_tcp_send | q->connect_start | q->mesh_wait) == 0,
          "no times");
    CHECK((q->dial | q->inbound | q->linked | q->auto_dial |
           q->held | q->dial_why | q->dial_warned) == 0, "no marks");
    CHECK(q->backoff == 0, "no wait before the first dial");
    CHECK((q->tcp_recv_len | q->reassembly_total | q->reassembly_received |
           q->txq_head | q->txq_len) == 0 &&
          (q->reassembly_type | q->tx_failed) == 0, "no bytes");
    CHECK(q->last_fast == 0, "no fast message yet");
    CHECK(q->tcp_recv_buf == was.tcp_recv_buf && q->txq == was.txq,
          "its buffers kept");
    reset_all_peers();
}

/* PT_Send refuses a length with no data on a live link. */
static void test_send_null_data(void)
{
    PT_Peer_Internal *p;
    PT_PlatformOps *saved;

    printf("[send_null_data]\n");
    saved = install_mock_ops();
    p = fresh_peer(PT_PEER_CONNECTED);
    reset_recorders();
    CHECK(PT_Send((PT_Context *)g_ctx, (PT_Peer *)p, MSG_TYPE, NULL, 10) ==
          PT_ERR_INVALID_ARG && g_tcp_sends == 0, "NULL data with a length");
    g_ctx->platform_ops = saved;
    reset_all_peers();
}

/* The other end resets the link: the read fails, and that is its end. */
static void test_posix_reset_link(void)
{
    struct linger now = {1, 0};
    int sv[2], closed;
    PT_Event ev;

    printf("[posix_reset_link]\n");
    if (tcp_pair(sv) != 0) { CHECK(0, "tcp pair"); return; }
    connected_on(sv[0]);
    setsockopt(sv[1], SOL_SOCKET, SO_LINGER, &now, sizeof(now));
    close(sv[1]);
    CHECK(wait_fd(sv[0], POLLIN, WAIT_MS), "reset arrives");
    /* at once: a later read of a reset socket says end of file anyway */
    closed = g_ctx->platform_ops->next_event(g_ctx, &ev) &&
             ev.type == PT_EVT_CLOSED;
    CHECK(closed, "reported as closed");
    reset_all_peers();
}

static int g_listen_port_fails, g_cleanups, g_listens;

static PT_Status failing_udp_listen(PT_Context_Internal *ctx,
                                    unsigned short port)
{
    (void)ctx;
    return port == g_listen_port_fails ? PT_ERR_NO_ROOM : PT_OK;
}
static PT_Status failing_tcp_listen(PT_Context_Internal *ctx)
{
    (void)ctx;
    g_listens++;
    return PT_TCP_PORT == g_listen_port_fails ? PT_ERR_NO_ROOM : PT_OK;
}
static void counting_cleanup(PT_Context_Internal *ctx)
{
    (void)ctx;
    g_cleanups++;
}

/* PT_StartDiscovery frees no streams under a dial in flight, and reports
   any of its three listeners failing. */
static void test_start_discovery_rules(void)
{
    PT_Context *ctx = (PT_Context *)g_ctx;
    PT_PlatformOps *saved = install_mock_ops();
    int listening = g_ctx->discovery_listening;
    int active = g_ctx->discovery_active;
    PT_Peer_Internal *p;
    unsigned long before;

    printf("[start_discovery_rules]\n");
    g_mock_ops.udp_listen = failing_udp_listen;
    g_mock_ops.tcp_listen = failing_tcp_listen;
    g_mock_ops.cleanup_streams = counting_cleanup;
    reset_all_peers();
    p = fresh_peer(PT_PEER_DISCOVERED);
    dial_at(p, 1);
    g_ctx->discovery_listening = 1;
    g_cleanups = 0;
    g_listen_port_fails = 0;
    CHECK(PT_StartDiscovery(ctx) == PT_OK && g_cleanups == 0,
          "a dial in flight keeps its stream");
    dial_at(p, 0);
    CHECK(PT_StartDiscovery(ctx) == PT_OK && g_cleanups == 1,
          "idle streams are made afresh");
    g_ctx->adopting = 1;        /* as in a callback while a caller waits */
    CHECK(PT_StartDiscovery(ctx) == PT_OK && g_cleanups == 1,
          "a caller's stream is kept too");
    g_ctx->adopting = 0;
    g_listen_port_fails = PT_DISCOVERY_PORT;
    CHECK(PT_StartDiscovery(ctx) == PT_ERR_NO_ROOM, "no discovery listener");
    g_listen_port_fails = PT_UDP_MSG_PORT;
    CHECK(PT_StartDiscovery(ctx) == PT_ERR_NO_ROOM, "no message listener");
    g_listen_port_fails = PT_TCP_PORT;
    before = pt_platform_time();
    CHECK(PT_StartDiscovery(ctx) == PT_ERR_NO_ROOM, "no TCP listener");
    /* the figure a game is told, written as a number on purpose */
    CHECK(g_ctx->listen_timer - before >= 5 &&
          g_ctx->listen_timer - pt_platform_time() <= 5,
          "the next try is 5 s away");

    CHECK(!PT_IsListening(ctx), "not listening without its ports");
    g_listens = 0;
    g_ctx->swept = 0;
    PT_Poll(ctx);
    CHECK(g_listens == 0, "not tried again at once");
    g_ctx->listen_timer = 0;            /* the wait is over */
    g_ctx->swept = 0;
    PT_Poll(ctx);
    CHECK(g_listens == 1 && !PT_IsListening(ctx), "PT_Poll tries again");
    g_listen_port_fails = 0;
    g_ctx->listen_timer = 0;
    g_ctx->swept = 0;
    PT_Poll(ctx);
    CHECK(g_listens == 2 && PT_IsListening(ctx), "and gets the port");
    g_ctx->listen_timer = 0;
    g_ctx->swept = 0;
    PT_Poll(ctx);
    CHECK(g_listens == 2, "then asks no more");
    g_ctx->discovery_listening = 0;
    CHECK(!PT_IsListening(ctx) && !PT_IsListening(NULL),
          "nor before PT_StartDiscovery");
    g_ctx->platform_ops = saved;
    g_ctx->discovery_listening = listening;
    g_ctx->discovery_active = active;
    reset_all_peers();
}

static int open_fds(void)
{
    int fd, n = 0;
    for (fd = 0; fd < 256; fd++) n += fcntl(fd, F_GETFD) != -1;
    return n;
}

/* A PT_Init that cannot have one of its ports gives back the others. Run
   with no context alive. */
static void failed_init(int type, unsigned short port)
{
    struct sockaddr_in a;
    PT_Context *pub;
    int fd = socket(AF_INET, type, 0), before;

    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_port = htons(port);
    CHECK(bind(fd, (struct sockaddr *)&a, sizeof(a)) == 0, "port taken");
    if (type == SOCK_STREAM) listen(fd, 1);
    before = open_fds();
    CHECK(PT_Init(&pub, "seam-test") != PT_OK, "init fails");
    CHECK(open_fds() == before, "and leaves no socket open");
    close(fd);
}

static void test_posix_failed_init(void)
{
    printf("[posix_failed_init]\n");
    pick_ports();
    failed_init(SOCK_STREAM, PT_TCP_PORT);
    failed_init(SOCK_DGRAM, PT_UDP_MSG_PORT);
}

static int g_chunk_warnings;
static void count_chunk_warning(const char *msg, int len, void *ud)
{
    (void)len; (void)ud;
    if (strstr(msg, "Bad chunk sequence")) g_chunk_warnings++;
}

/* A sender that goes on sending bad chunks, or messages too large to
   reassemble, is reported once a minute, not once a frame. */
static void test_chunk_reports_limited(void)
{
    static const unsigned char GAP[20] = {
        0x00, 0x02, MSG_TYPE, PT_CHUNK_FLAG, 0x00, 0x00, 0x00, 0x03, 'A', 'A',
        0x00, 0x02, MSG_TYPE, PT_CHUNK_FLAG, 0x00, 0x02, 0x00, 0x03, 'C', 'C'};
    PT_Peer_Internal *p;
    unsigned long now = g_ctx->current_time;
    size_t room;
    int i;

    printf("[chunk_reports_limited]\n");
    reset_all_peers();
    reset_recorders();
    p = fresh_peer(PT_PEER_CONNECTED);
    g_ctx->current_time = 1000;
    g_ctx->chunk_warned = g_ctx->big_warned = 0;
    g_chunk_warnings = 0;
    clog_set_network_sink(count_chunk_warning, NULL);
    for (i = 0; i < 3; i++) feed_bytes(p, GAP, sizeof(GAP));
    CHECK(g_chunk_warnings == 1, "three bad sequences, one line");
    room = p->reassembly_buf_size;
    p->reassembly_buf_size = 1;             /* any chunk is too large */
    for (i = 0; i < 3; i++) feed_bytes(p, GAP, 10);
    CHECK(g_errors == 1, "three oversize messages, one report");
    g_ctx->current_time = 1000 + PT_WARN_INTERVAL;
    feed_bytes(p, GAP, 10);
    CHECK(g_errors == 2, "and again a minute on");
    p->reassembly_buf_size = room;
    clog_set_network_sink(NULL, NULL);
    g_ctx->current_time = now;
    reset_all_peers();
}

/* ------------------------------------------------------------------ */
/* What could be deleted from pt_core.c with every other test green     */
/* ------------------------------------------------------------------ */

/* Runs first: the packet is still the one PT_Init built. */
static void test_announces_own_name(void)
{
    printf("[announces_own_name]\n");
    CHECK(strcmp((const char *)g_ctx->discovery_pkt + PT_DISCOVERY_HEADER,
                 "seam-test") == 0, "the announcement carries our name");
}

static void note_conn(PT_Peer *peer, void *ud)
{ (void)peer; rec_order(*(char *)ud); }
static void note_disc(PT_Peer *peer, PT_DisconnectReason r, void *ud)
{ (void)peer; (void)r; rec_order(*(char *)ud); }
static void note_msg(PT_Peer *peer, unsigned char type,
                     const void *d, size_t n, void *ud)
{ (void)type; (void)peer; (void)d; (void)n; rec_order(*(char *)ud); }
static void note_err(PT_Peer *peer, PT_Status e, const char *d, void *ud)
{ (void)peer; (void)e; (void)d; rec_order(*(char *)ud); }

static void test_callback_user_data(void)
{
    static char tag[] = "CXMEFL";
    PT_Context *pub = (PT_Context *)g_ctx;
    PT_PlatformOps *saved = install_mock_ops();
    unsigned char pkt[PT_DISCOVERY_MAX];
    size_t len;
    PT_Peer_Internal *p;

    printf("[callback_user_data]\n");
    reset_all_peers();
    reset_recorders();
    PT_OnConnected(pub, note_conn, tag);
    PT_OnDisconnected(pub, note_disc, tag + 1);
    PT_OnMessage(pub, MSG_TYPE, note_msg, tag + 2);
    PT_OnError(pub, note_err, tag + 3);
    PT_OnPeerDiscovered(pub, note_conn, tag + 4);
    PT_OnPeerLost(pub, note_conn, tag + 5);

    g_ctx->local_ip = 0x0A000001UL;
    len = build_discovery(pkt, PT_WIRE_VERSION, PT_DISCOVERY_FLAG_ANNOUNCE,
                          "Bob");
    heard(pkt, len, 0x0A000009UL);
    p = pt_find_peer_by_ip(g_ctx, 0x0A000009UL);
    CHECK(p != NULL, "peer found");
    if (p) {
        pt_complete_connect(g_ctx, p, 1);
        stage_bytes(p, MSG_HI, sizeof(MSG_HI));
        pt_messaging_process_tcp_data(g_ctx, p);
        pt_fire_error(g_ctx, p, PT_ERR_SEND_FAILED, "x");
        pt_remove_peer(g_ctx, p);   /* still connected: it hears of that */
    }
    CHECK(strcmp(g_order, "FCMEXL") == 0,
          "each callback gets the pointer it was registered with");

    PT_OnConnected(pub, on_conn, NULL);
    PT_OnDisconnected(pub, on_disc, NULL);
    PT_OnMessage(pub, MSG_TYPE, on_msg, NULL);
    PT_OnError(pub, on_err, NULL);
    PT_OnPeerDiscovered(pub, on_disc_found, NULL);
    PT_OnPeerLost(pub, on_lost, NULL);
    g_ctx->platform_ops = saved;
    reset_all_peers();
}

static void test_debug_datagram(void)
{
    PT_Context *pub = (PT_Context *)g_ctx;
    PT_PlatformOps *saved = install_mock_ops();
    const char *want = "[seam-test@10.0.0.1] hello\n";

    printf("[debug_datagram]\n");
    reset_recorders();
    g_ctx->local_ip = htonl(0x0A000001UL);
    PT_StartDebugBroadcast(pub, 7356);
    PT_DebugSend(pub, "hello", 5);
    CHECK(g_udp_last_len == strlen(want) &&
          memcmp(g_udp_last, want, strlen(want)) == 0,
          "who we are, the message, a newline");
    PT_SetName(pub, "Ann");
    PT_DebugSend(pub, "hello", 5);
    CHECK(memcmp(g_udp_last, "[Ann@", 5) == 0, "a new name shows at once");
    PT_SetName(pub, "seam-test");
    PT_StopDebugBroadcast(pub);
    reset_recorders();
    PT_DebugSend(pub, "hello", 5);
    CHECK(g_udp_broadcasts == 0, "nothing once stopped");
    g_ctx->platform_ops = saved;
}

static void test_quit_says_goodbye(void)
{
    PT_PlatformOps *saved = install_mock_ops();
    PT_Peer_Internal *p;

    printf("[quit_says_goodbye]\n");
    reset_all_peers();
    p = fresh_peer(PT_PEER_CONNECTED);
    reset_recorders();
    PT_DisconnectAll((PT_Context *)g_ctx);
    CHECK(memcmp(g_tcp_last_frame, GOODBYE, sizeof(GOODBYE)) == 0,
          "the peer is told we quit");
    CHECK(p->held == 1, "and auto-mesh leaves it alone");
    g_ctx->platform_ops = saved;
    reset_all_peers();
}

/* Their call arrives while a dial of ours cannot be kept. */
static void call_while_dialling(unsigned long ours, unsigned long age)
{
    PT_PlatformPeer incoming;
    PT_Peer_Internal *p;

    reset_all_peers();
    g_ctx->current_time = 100000UL;
    p = fresh_peer(PT_PEER_DISCOVERED);
    p->ip_addr = 0x0A000005UL;
    dial_at(p, g_ctx->current_time - age);
    p->platform_peer.tcp_fd = 77;
    g_ctx->local_ip = ours;
    reset_recorders();
    memset(&incoming, 0, sizeof(incoming));
    incoming.tcp_fd = 42;
    incoming_from(p->ip_addr, &incoming);
    CHECK(g_disconnect_calls == 1, "our dial's transport is released");
    CHECK(p->platform_peer.tcp_fd == 42, "theirs is taken");
}

static void test_dial_given_up_is_released(void)
{
    PT_PlatformOps *saved = install_mock_ops();

    printf("[dial_given_up_is_released]\n");
    call_while_dialling(0x0A000005UL, 0);              /* same machine */
    call_while_dialling(0x0A000001UL, PT_DIAL_STUCK);  /* ours is stuck */
    g_ctx->platform_ops = saved;
    reset_all_peers();
}

static void test_new_link_restarts_timers(void)
{
    PT_PlatformOps *saved = install_mock_ops();
    PT_PlatformPeer incoming;
    PT_Peer_Internal *p;

    printf("[new_link_restarts_timers]\n");
    reset_all_peers();
    g_ctx->current_time = 100000UL;
    p = fresh_peer(PT_PEER_DISCOVERED);
    p->last_tcp_activity = 1;       /* from a link long gone */
    p->last_tcp_send = 1;
    reset_recorders();
    pt_complete_connect(g_ctx, p, 1);
    pt_check_peer_timeouts(g_ctx);
    CHECK(g_disconnected == 0 && g_tcp_sends == 1,     /* the hello */
          "no timeout or keepalive is due on a link just dialled");

    reset_all_peers();
    memset(&incoming, 0, sizeof(incoming));
    incoming.tcp_fd = 42;
    g_ctx->local_ip = 0x0A000001UL;
    p = incoming_from(htonl(0x0A000009UL), &incoming);
    CHECK(p && strcmp(PT_GetPeerAddress((PT_Peer *)p), "10.0.0.9") == 0,
          "a caller never heard from has an address");
    reset_recorders();
    pt_check_peer_timeouts(g_ctx);
    CHECK(g_disconnected == 0 && g_tcp_sends == 0, "nor on one just taken");
    g_ctx->platform_ops = saved;
    reset_all_peers();
}

static void test_dial_timeout_says_so(void)
{
    PT_PlatformOps *saved = install_mock_ops();
    PT_Peer_Internal *p;

    printf("[dial_timeout_says_so]\n");
    reset_all_peers();
    p = fresh_peer(PT_PEER_DISCOVERED);
    reset_recorders();
    g_ctx->current_time = p->connect_start + PT_CONNECT_TIMEOUT;
    pt_check_peer_timeouts(g_ctx);
    CHECK(g_errors == 1 && strcmp(g_last_desc, "Connection timed out") == 0,
          "the app is told it timed out");
    g_ctx->platform_ops = saved;
    reset_all_peers();
}

static void test_stop_discovery_is_quiet(void)
{
    PT_PlatformOps *saved = install_mock_ops();

    printf("[stop_discovery_is_quiet]\n");
    reset_all_peers();
    g_ctx->discovery_active = 1;
    PT_StopAnnouncing((PT_Context *)g_ctx);
    g_ctx->discovery_timer = 0;
    g_script_n = g_script_cursor = 0;
    reset_recorders();
    PT_Poll((PT_Context *)g_ctx);
    CHECK(g_udp_broadcasts == 0, "no more announcements");
    g_ctx->platform_ops = saved;
}

/* ------------------------------------------------------------------ */
/* Bounds, clamps and edges                                            */
/* ------------------------------------------------------------------ */

static unsigned long g_ghost_cleanups;

static PT_Status deaf_udp_listen(PT_Context_Internal *ctx,
                                 unsigned short port)
{
    (void)ctx; (void)port;
    return PT_OK;
}

static PT_Status deaf_tcp_listen(PT_Context_Internal *ctx)
{
    (void)ctx;
    return PT_OK;
}

static void ghost_cleanup(PT_Context_Internal *ctx)
{
    (void)ctx;
    g_ghost_cleanups++;
}

/* A connected, held, waiting and failed peer just past the last slot: every
   walk over the peers must stop short of it. */
static void test_nothing_past_the_last_slot(void)
{
    PT_Context *pub = (PT_Context *)g_ctx;
    PT_PlatformOps *saved = install_mock_ops();
    PT_Peer_Internal *ghost = &g_ctx->peers[2];
    PT_Peer_Internal was = *ghost;
    int was_max = g_ctx->max_peers;
    unsigned long away = ip_from_bytes(1, 1, 1, 1);
    unsigned long local = g_ctx->local_ip;

    printf("[nothing_past_the_last_slot]\n");
    reset_all_peers();
    reset_recorders();
    g_script_n = g_script_cursor = 0;
    g_ctx->max_peers = 2;
    g_ctx->peer_top = 2;
    g_ctx->peer_count = 0;
    g_mock_ops.cleanup_streams = ghost_cleanup;
    g_mock_ops.udp_listen = deaf_udp_listen;
    g_mock_ops.tcp_listen = deaf_tcp_listen;

    ghost->in_use = 1;
    ghost->state = PT_PEER_CONNECTED;
    ghost->linked = 1;
    ghost->ip_addr = away;
    strcpy(ghost->name, "ghost");
    dial_at(ghost, 0);
    ghost->last_tcp_activity = ghost->last_tcp_send = 1;
    ghost->held = 1;
    ghost->dial = PT_DIAL_WAITING;
    ghost->tx_failed = 1;
    ghost->txq_holder = NULL;
    ghost->txq_len = 0;
    ghost->tcp_recv_len = 0;

    CHECK(pt_find_peer_by_ip(g_ctx, away) == NULL, "not found by address");
    CHECK(PT_GetPeer(pub, 0) == NULL, "not listed");
    CHECK(PT_GetPeerRank(pub, NULL) == 0, "not ranked");
    PT_DisconnectAll(pub);
    PT_EnableAutoMesh(pub, 1);
    CHECK(ghost->held == 1, "auto-mesh leaves it held");
    g_ctx->swept = 0;       /* so that this poll looks at the timeouts */
    PT_Poll(pub);
    CHECK(ghost->state == PT_PEER_CONNECTED && ghost->dial == PT_DIAL_WAITING &&
          g_disconnected == 0 && g_connect_calls == 0 && g_tcp_sends == 0,
          "neither flushed, timed out nor dialled");
    ghost->state = PT_PEER_DISCOVERED;
    ghost->held = 0;
    ghost->tx_failed = 0;
    ghost->last_seen = 1;
    g_ctx->current_time = 1000;
    g_ctx->discovery_listening = 1;
    pt_discovery_check_timeouts(g_ctx);
    CHECK(ghost->in_use == 1, "nor forgotten");
    g_ctx->discovery_listening = 0;
    g_ctx->mesh_dial_timer = 0;
    pt_mesh_dial_sweep(g_ctx);
    CHECK(g_connect_calls == 0, "not meshed");
    ghost->ip_addr = local;
    pt_discovery_broadcast(g_ctx);
    CHECK(ghost->in_use == 1, "not removed as ourselves");
    ghost->state = PT_PEER_CONNECTED;
    ghost->linked = 1;
    ghost->ip_addr = away;
    g_ctx->discovery_listening = 1;
    g_ghost_cleanups = 0;
    TAKEN(PT_StartDiscovery(pub));
    CHECK(g_ghost_cleanups == 1, "not a link that keeps the streams");
    g_ctx->discovery_listening = 0;
    g_ctx->discovery_active = 0;

    PT_EnableAutoMesh(pub, 0);
    *ghost = was;
    g_ctx->max_peers = was_max;
    g_ctx->peer_top = was_max;
    g_ctx->platform_ops = saved;
    reset_all_peers();
}

/* The lists of addresses end where their counts say, and begin at 0. */
static void test_address_list_bounds(void)
{
    PT_Context_Internal was = *g_ctx;
    unsigned long mine = ip_from_bytes(10, 1, 2, 3);
    unsigned long mask = ip_from_bytes(255, 255, 255, 0);
    unsigned long beyond = ip_from_bytes(10, 7, 7, 7);
    unsigned char pkt[64];
    size_t n;

    printf("[address_list_bounds]\n");
    reset_all_peers();
    g_ctx->own_count = 1;
    g_ctx->own_ip[0] = mine;
    g_ctx->own_mask[0] = mask;
    g_ctx->own_ip[1] = beyond;
    g_ctx->own_mask[1] = mask;
    g_ctx->local_ip = ip_from_bytes(10, 5, 5, 5);

    n = build_discovery(pkt, PT_WIRE_VERSION, PT_DISCOVERY_FLAG_ANNOUNCE, "a");
    heard(pkt, n, mine);
    CHECK(g_ctx->peer_count == 0, "the first of our addresses is us");
    heard(pkt, n, beyond);
    CHECK(g_ctx->peer_count == 1, "one past the count is not");
    g_ctx->peers[0].ip_addr = beyond;
    CHECK(strcmp(PT_GetLocalAddress((PT_Context *)g_ctx), "10.5.5.5") == 0,
          "no address of ours faces one past the count");
    g_ctx->peers[0].ip_addr = ip_from_bytes(10, 1, 2, 9);
    CHECK(strcmp(PT_GetLocalAddress((PT_Context *)g_ctx), "10.1.2.3") == 0,
          "the first one faces its own subnet");

    g_ctx->other_app[0] = beyond;
    CHECK(pt_discovery_is_other_app(g_ctx, beyond), "the first is looked at");
    reset_all_peers();
    heard(pkt, n, beyond);
    CHECK(!pt_discovery_is_other_app(g_ctx, beyond), "and forgotten");
    memset(g_ctx->other_app, 0, sizeof(g_ctx->other_app));
    g_ctx->other_next = 7;      /* the member after the list */
    CHECK(!pt_discovery_is_other_app(g_ctx, 7), "nothing past the last");

    reset_all_peers();
    g_ctx->own_count = was.own_count;
    memcpy(g_ctx->own_ip, was.own_ip, sizeof(was.own_ip));
    memcpy(g_ctx->own_mask, was.own_mask, sizeof(was.own_mask));
    memcpy(g_ctx->other_app, was.other_app, sizeof(was.other_app));
    g_ctx->other_next = was.other_next;
    g_ctx->local_ip = was.local_ip;
}

/* Three figures in each part, and the digits of each. */
static void test_format_ip_digits(void)
{
    char buf[16];

    printf("[format_ip_digits]\n");
    pt_format_ip(ip_from_bytes(100, 105, 199, 99), buf);
    CHECK(strcmp(buf, "100.105.199.99") == 0, "100.105.199.99");
    pt_format_ip(ip_from_bytes(255, 10, 9, 0), buf);
    CHECK(strcmp(buf, "255.10.9.0") == 0, "255.10.9.0");
}

/* A slot never used, then used and freed, shows no socket. */
static void test_alloc_clears_the_transport(void)
{
    PT_Peer_Internal *p;

    printf("[alloc_clears_the_transport]\n");
    reset_all_peers();
    g_ctx->peers[0].platform_peer.tcp_fd = 7;
    p = pt_alloc_peer(g_ctx);
    CHECK(p == &g_ctx->peers[0] && p->platform_peer.tcp_fd == -1,
          "no socket left from the last");
    reset_all_peers();
}

static long g_reads[2];   /* what the first reads of an old link give */
static long g_read_rest = 1;      /* and every one after them */
static int g_read_calls;

static long scripted_read(PT_Context_Internal *ctx, PT_Peer_Internal *peer)
{
    int n = g_read_calls++;

    (void)ctx;
    if (n >= 4 * (int)peer->tcp_recv_size) return 0;    /* a reader with no bound */
    return n < 2 ? g_reads[n] : g_read_rest;
}

/* The only peer: linked by its own call, heard this second. */
static PT_Peer_Internal *heard_caller(void)
{
    PT_Peer_Internal *p;

    reset_all_peers();
    p = fresh_peer(PT_PEER_CONNECTED);
    p->ip_addr = ip_from_bytes(10, 0, 0, 2);
    p->inbound = 1;
    p->last_tcp_activity = g_ctx->current_time;
    g_ctx->peer_count = 1;
    g_read_calls = 0;
    return p;
}

/* Before a new call replaces a link, what the old one still holds is read:
   to its end, or one receive buffer of it. */
static void test_old_link_is_read(void)
{
    PT_PlatformOps *saved = install_mock_ops();
    PT_PlatformPeer call;
    PT_Peer_Internal *p;

    printf("[old_link_is_read]\n");
    g_mock_ops.tcp_read = scripted_read;
    pt_platform_peer_clear(&call);

    reset_all_peers();
    p = fresh_peer(PT_PEER_CONNECTED);
    p->ip_addr = ip_from_bytes(10, 0, 0, 2);
    g_ctx->peer_count = 1;
    reset_recorders();
    g_read_calls = 0;
    g_reads[0] = 1;
    g_reads[1] = -1;
    incoming_from(p->ip_addr, &call);
    CHECK(g_read_calls == 2 && g_disconnected == 1 &&
          g_last_reason == PT_DISCONNECT_ERROR, "read until it ended");

    p = heard_caller();
    g_reads[0] = g_reads[1] = 1;
    CHECK(incoming_from(p->ip_addr, &call) == NULL, "a second call refused");
    CHECK(g_read_calls == (int)p->tcp_recv_size, "reading is bounded");
    p = heard_caller();
    g_read_rest = (long)(p->tcp_recv_size / 2);
    CHECK(incoming_from(p->ip_addr, &call) == NULL && g_read_calls == 4 &&
          p->state == PT_PEER_CONNECTED,
          "by what was read, and the old link stays");
    g_read_rest = 1;

    p = heard_caller();
    g_reads[0] = -1;
    CHECK(incoming_from(p->ip_addr, &call) != NULL,
          "a link found ended gives way to the new call");

    g_ctx->platform_ops = saved;
    reset_all_peers();
}

/* A call from a connected peer: which link stays, at the very edges. */
static void test_replacing_a_link_edges(void)
{
    PT_PlatformOps *saved = install_mock_ops();
    PT_PlatformPeer call;
    PT_Peer_Internal *p;
    unsigned long now = 1000;

    printf("[replacing_a_link_edges]\n");
    pt_platform_peer_clear(&call);
    g_ctx->current_time = now;

    /* our own address: a link we dialled is not "the higher one's" */
    reset_all_peers();
    p = fresh_peer(PT_PEER_CONNECTED);
    p->ip_addr = ip_from_bytes(127, 0, 0, 1);  /* faces itself */
    p->inbound = 0;
    p->last_tcp_activity = now;
    g_ctx->peer_count = 1;
    CHECK(incoming_from(p->ip_addr, &call) == NULL, "same address: kept");

    p->ip_addr = ip_from_bytes(10, 0, 0, 2);
    p->inbound = 1;
    p->last_tcp_activity = now - (PT_KEEPALIVE_INTERVAL + 1);
    CHECK(incoming_from(p->ip_addr, &call) == NULL,
          "silent for one keepalive: kept");
    p->last_tcp_activity = now - (PT_KEEPALIVE_INTERVAL + 2);
    CHECK(incoming_from(p->ip_addr, &call) == p, "longer: replaced");

    /* and while we dial one with our own address, theirs is taken */
    reset_all_peers();
    p = fresh_peer(PT_PEER_DISCOVERED);
    p->ip_addr = ip_from_bytes(127, 0, 0, 1);
    g_ctx->peer_count = 1;
    CHECK(incoming_from(p->ip_addr, &call) == p, "loopback: theirs taken");
    CHECK(p->inbound == 1, "and marked as theirs");
    pt_complete_connect(g_ctx, p, 1);
    CHECK(p->inbound == 0, "a dial of ours that ends is not theirs");

    g_ctx->platform_ops = saved;
    reset_all_peers();
}

static void test_no_slot_error_is_limited(void)
{
    PT_PlatformPeer call;
    int i;

    printf("[no_slot_error_is_limited]\n");
    pt_platform_peer_clear(&call);
    reset_all_peers();
    for (i = 0; i < g_ctx->max_peers; i++) {
        g_ctx->peers[i].in_use = 1;
        g_ctx->peers[i].ip_addr = ip_from_bytes(10, 0, 1, (unsigned)i);
    }
    reset_recorders();
    g_ctx->slots_warned = 0;
    g_ctx->current_time = 1000;
    incoming_from(ip_from_bytes(10, 0, 2, 1), &call);
    incoming_from(ip_from_bytes(10, 0, 2, 2), &call);
    CHECK(g_errors == 1 && g_last_error == PT_ERR_NO_ROOM, "said once");
    g_ctx->current_time += PT_WARN_INTERVAL;
    incoming_from(ip_from_bytes(10, 0, 2, 3), &call);
    CHECK(g_errors == 2, "and again after a while");
    reset_all_peers();
}

/* The reason kept from a refused dial does not colour the next one, and a
   dial under way keeps its start time. */
static void test_dial_starts_fresh(void)
{
    PT_PlatformOps *saved = install_mock_ops();
    PT_Context *pub = (PT_Context *)g_ctx;
    PT_Peer_Internal *p;

    printf("[dial_starts_fresh]\n");
    reset_all_peers();
    g_seam_later += 10;                 /* a start older than the 5 below */
    p = fresh_peer(PT_PEER_DISCOVERED);
    dial_at(p, 0);
    p->dial_why = PT_WHY_REFUSED;
    g_ctx->peer_count = 1;
    reset_recorders();
    CHECK(PT_Connect(pub, (PT_Peer *)p) == PT_OK, "dialled");
    pt_complete_connect(g_ctx, p, 0);
    CHECK(strcmp(g_last_desc, "Connection failed") == 0, "no old reason");

    /* a start ahead of the poll but not of the clock is left alone */
    p->state = PT_PEER_DISCOVERED;
    g_ctx->current_time = 5;
    dial_at(p, pt_platform_time());
    pt_check_peer_timeouts(g_ctx);
    CHECK(p->connect_start > 5, "a dial of this moment keeps its time");
    dial_at(p, pt_platform_time() + 100000);
    pt_check_peer_timeouts(g_ctx);
    CHECK(p->connect_start == 5, "one from before the clock stepped does not");

    g_ctx->platform_ops = saved;
    reset_all_peers();
}

static int g_events;

static int endless_events(PT_Context_Internal *ctx, PT_Event *out)
{
    (void)ctx;
    g_events++;
    out->type = PT_EVT_NONE;
    out->peer = NULL;
    return 1;
}

/* One poll: a bounded number of events, one announcement per interval, and
   the mesh dialled from it. */
static void test_poll_work(void)
{
    PT_PlatformOps *saved = install_mock_ops();
    PT_Context *pub = (PT_Context *)g_ctx;
    PT_Peer_Internal *p;

    printf("[poll_work]\n");
    reset_all_peers();
    reset_recorders();
    g_mock_ops.next_event = endless_events;
    g_events = 0;
    g_ctx->discovery_active = 1;
    g_ctx->discovery_timer = 0;
    PT_Poll(pub);
    PT_Poll(pub);
    CHECK(g_udp_broadcasts == 1, "two polls, one announcement");
    CHECK(g_events == 2 * PT_MAX_EVENTS_PER_POLL, "events are bounded");
    g_ctx->discovery_active = 0;

    g_mock_ops.next_event = mock_next_event;
    g_script_n = g_script_cursor = 0;
    p = fresh_peer(PT_PEER_DISCOVERED);
    dial_at(p, 0);
    p->ip_addr = ip_from_bytes(255, 255, 255, 254);    /* we are lower */
    g_ctx->peer_count = 1;
    PT_EnableAutoMesh(pub, 1);
    PT_Poll(pub);
    CHECK(g_connect_calls == 1, "PT_Poll dials the mesh");

    dial_at(p, 0);
    p->state = PT_PEER_DISCOVERED;
    PT_EnableAutoMesh(pub, 0);
    g_ctx->mesh_dial_timer = 0;
    pt_mesh_dial_sweep(g_ctx);
    CHECK(g_connect_calls == 1, "switched off, no more");

    g_ctx->platform_ops = saved;
    reset_all_peers();
}

static int g_tcp_closes;

static void counting_disconnect(PT_Context_Internal *c, PT_Peer_Internal *pe)
{
    g_tcp_closes++;
    mock_tcp_disconnect(c, pe);
}

/* Shutting down says goodbye by broadcast and leaves the links to the
   backend, which drops them all; a new name goes out in the next
   announcement. */
static void test_shutdown_and_rename(void)
{
    static PT_PlatformOps ops;
    PT_Context_Internal *c;
    PT_Context *pub;
    int link;

    printf("[shutdown_and_rename]\n");
    if (PT_Init(&pub, "leaver") != PT_OK) {
        CHECK(0, "second context");
        return;
    }
    c = (PT_Context_Internal *)pub;
    ops = *c->platform_ops;
    ops.udp_broadcast = mock_udp_broadcast;
    ops.udp_send = mock_udp_send;
    ops.tcp_disconnect = counting_disconnect;
    c->platform_ops = &ops;

    PT_SetName(pub, "renamed");
    pt_discovery_broadcast(c);
    CHECK(g_udp_last_len > PT_DISCOVERY_HEADER + 7 &&
          strstr(g_udp_last + PT_DISCOVERY_HEADER, "renamed") != NULL,
          "the new name is announced");
    CHECK(g_udp_last[5] == PT_DISCOVERY_FLAG_ANNOUNCE, "as an announcement");

    c->peers[0].in_use = c->peers[1].in_use = 1;
    c->peers[0].state = PT_PEER_CONNECTED;
    c->peers[1].state = PT_PEER_DISCOVERED;
    /* not address 0: a host with no network would take that for itself */
    c->peers[0].ip_addr = inet_addr("203.0.113.1");
    c->peers[1].ip_addr = inet_addr("203.0.113.2");
    link = dup(1);
    c->peers[0].platform_peer.tcp_fd = link;
    c->peer_count = c->peer_top = 2;
    c->discovery_listening = 1;
    g_tcp_closes = 0;
    g_udp_sends = 0;
    pt_discovery_broadcast_flag(c, PT_DISCOVERY_FLAG_FULL);
    CHECK(g_udp_sends == 0, "\"full\" goes to nobody by himself");
    g_udp_last_len = 0;
    pt_discovery_broadcast_flag(c, PT_DISCOVERY_FLAG_LEAVE);
    CHECK(g_udp_last_len > 0 && g_udp_last[5] == PT_DISCOVERY_FLAG_LEAVE,
          "a leave says so");
    pt_discovery_broadcast(c);
    CHECK(g_udp_last[5] == PT_DISCOVERY_FLAG_ANNOUNCE, "and is not kept");
    g_udp_last_len = 0;
    g_udp_last[5] = PT_DISCOVERY_FLAG_ANNOUNCE;
    g_leaves_straight = 0;
    PT_Shutdown(pub);
    CHECK(g_udp_last_len > 0 && g_udp_last[5] == PT_DISCOVERY_FLAG_LEAVE,
          "shutdown announces the leave");
    /* one lost broadcast must not make a quit look like a broken link */
    CHECK(g_leaves_straight == 1u,
          "and tells each connected machine itself, and no other");
    CHECK(g_tcp_closes == 0, "no link is closed one by one");
    CHECK(link >= 0 && fcntl(link, F_GETFD) == -1, "the backend drops it");
}

/* One reliable MSG_TYPE message of len bytes, byte i being i mod 251. */
static const unsigned char *counted(size_t len)
{
    static unsigned char data[PT_MAX_FAST_SIZE];
    size_t i;

    for (i = 0; i < len; i++) data[i] = (unsigned char)(i % 251);
    return data;
}

static PT_Peer_Internal *connected_mock(void)
{
    PT_Peer_Internal *p;

    reset_all_peers();
    reset_recorders();
    p = fresh_peer(PT_PEER_CONNECTED);
    p->txq_head = p->txq_len = 0;
    p->tx_failed = 0;
    g_ctx->peer_count = 1;
    g_wire_len = 0;
    g_wire_on = 1;
    return p;
}

/* What is queued across the end of the ring goes out whole, however little
   the transport takes at a time. */
static void test_queue_wraps(void)
{
    PT_PlatformOps *saved = install_mock_ops();
    PT_Context *pub = (PT_Context *)g_ctx;
    PT_Peer_Internal *p = connected_mock();
    size_t at;

    printf("[queue_wraps]\n");
    for (at = 1; at <= 12; at++) {
        p->txq_head = p->txq_size - at;
        p->txq_len = 0;
        g_wire_len = 0;
        g_tcp_window = 0;
        TAKEN(PT_Send(pub, (PT_Peer *)p, MSG_TYPE, counted(8), 8));
        CHECK(p->txq_len == 12 && g_wire_len == 0, "queued");
        g_tcp_window = 3;
        pt_txq_flush(g_ctx, p);
        g_tcp_window = -1;
        pt_txq_flush(g_ctx, p);
        CHECK(p->txq_len == 0 && g_wire_len == 12 && g_wire[1] == 8 &&
              g_wire[2] == MSG_TYPE &&
              memcmp(g_wire + 4, counted(8), 8) == 0, "sent in order");
        CHECK(p->txq_head == 0, "an empty queue starts at the front");
    }
    g_wire_on = 0;
    g_ctx->platform_ops = saved;
    reset_all_peers();
}

/* A message that wraps into a queue nearly full overwrites nothing. */
static void test_queue_wraps_full(void)
{
    PT_PlatformOps *saved = install_mock_ops();
    PT_Context *pub = (PT_Context *)g_ctx;
    PT_Peer_Internal *p = connected_mock();
    size_t was = p->txq_size;

    printf("[queue_wraps_full]\n");
    p->txq_size = 24;
    g_tcp_window = 0;
    TAKEN(PT_Send(pub, (PT_Peer *)p, MSG_TYPE, counted(9), 9));    /* [0, 13) */
    g_tcp_window = 10;
    pt_txq_flush(g_ctx, p);                     /* 3 left, at [10, 13) */
    g_tcp_window = 0;
    CHECK(PT_Send(pub, (PT_Peer *)p, MSG_TYPE, counted(13), 13) == PT_OK,
          "17 more wrap round");
    g_tcp_window = -1;
    pt_txq_flush(g_ctx, p);
    CHECK(g_wire_len == 30 && memcmp(g_wire + 4, counted(9), 9) == 0 &&
          memcmp(g_wire + 17, counted(13), 13) == 0, "both arrive whole");
    p->txq_size = was;
    g_wire_on = 0;
    g_ctx->platform_ops = saved;
    reset_all_peers();
}

/* A record that borrowed its link's buffers takes a chunked message. */
static void test_borrowed_buffers_serve(void)
{
    static PT_Peer_Internal was[PT_MAX_PEERS];
    PT_Peer_Internal *p;
    int i;

    printf("[borrowed_buffers_serve]\n");
    reset_all_peers();
    for (i = 0; i < g_ctx->max_peers; i++) was[i] = g_ctx->peers[i];
    p = fresh_peer(PT_PEER_CONNECTED);
    p->tcp_recv_buf = p->tcp_send_buf = NULL;
    p->reassembly_buf = p->txq = NULL;
    CHECK(pt_memory_lend(g_ctx, p), "another's are idle");
    if (p->tcp_recv_buf) {
        stage_chunk(p, 0, 2, "AAAA");
        stage_chunk(p, 1, 2, "BB");
        reset_recorders();
        pt_messaging_process_tcp_data(g_ctx, p);
        CHECK(g_messages == 1 && g_last_msg_len == 6 &&
              memcmp(g_last_msg, "AAAABB", 6) == 0, "put together");
    }
    for (i = 0; i < g_ctx->max_peers; i++) {
        g_ctx->peers[i].tcp_recv_buf = was[i].tcp_recv_buf;
        g_ctx->peers[i].tcp_send_buf = was[i].tcp_send_buf;
        g_ctx->peers[i].reassembly_buf = was[i].reassembly_buf;
        g_ctx->peers[i].txq = was[i].txq;
    }
    reset_all_peers();
}

/* A close in the background reads the queue the same way, and is given up
   at PT_TCP_TIMEOUT or when the memory has gone to another. */
static void test_parting_reads_the_ring(void)
{
    PT_Peer_Internal *p = connected_mock();
    PT_Parting parting, later;
    unsigned char got[16];
    const unsigned char *run;
    size_t n, have = 0;

    printf("[parting_reads_the_ring]\n");
    g_wire_on = 0;
    memcpy(p->txq + p->txq_size - 5, "abcde", 5);
    memcpy(p->txq, "fghij", 5);
    p->txq_head = p->txq_size - 5;
    p->txq_len = 10;
    pt_parting_begin(&parting, p);
    CHECK(pt_parting_next(&parting, &run) == 5, "up to the end of the ring");
    pt_parting_took(&parting, 2);
    while ((n = pt_parting_next(&parting, &run)) > 0 && have + n <= 16) {
        memcpy(got + have, run, n);
        have += n;
        pt_parting_took(&parting, n);
    }
    CHECK(have == 8 && memcmp(got, "cdefghij", 8) == 0, "then the rest");

    pt_parting_begin(&parting, p);
    parting.since = 100;
    g_ctx->current_time = 100 + PT_TCP_TIMEOUT - 1;
    CHECK(!pt_parting_over(&parting, g_ctx), "still under way");
    g_ctx->current_time = 100 + PT_TCP_TIMEOUT;
    CHECK(pt_parting_over(&parting, g_ctx), "given up at the timeout");
    g_ctx->current_time = 100;
    later = parting;
    p->txq_holder = &later;
    CHECK(pt_parting_over(&parting, g_ctx), "given up with the memory gone");
    pt_parting_release(&parting);
    CHECK(p->txq_holder == &later, "the later one keeps the queue");
    parting.left = 0;
    CHECK(!pt_parting_over(&parting, g_ctx), "nothing left to read");
    reset_all_peers();
}

/* 300 chunks of one byte: both bytes of seq and total are used. */
static void test_many_small_chunks(void)
{
    PT_PlatformOps *saved = install_mock_ops();
    PT_Context *pub = (PT_Context *)g_ctx;
    PT_Peer_Internal *p = connected_mock();
    size_t was = p->tcp_send_size;
    size_t at;

    printf("[many_small_chunks]\n");
    p->tcp_send_size = PT_TCP_CHUNK_HEADER + 1;
    TAKEN(PT_Send(pub, (PT_Peer *)p, MSG_TYPE, counted(300), 300));
    p->tcp_send_size = was;
    CHECK(g_wire_len == 300 * 9, "a chunk for each byte");
    CHECK(g_wire[9 * 299 + 4] == 1 && g_wire[9 * 299 + 5] == 43 &&
          g_wire[6] == 1 && g_wire[7] == 44, "seq 299 of 300");
    for (at = 0; at < g_wire_len; at += 9) {
        feed_bytes(p, g_wire + at, 9);
    }
    CHECK(g_messages == 1 && g_last_msg_len == 300 &&
          memcmp(g_last_msg, counted(300), 300) == 0, "put together again");

    g_wire_on = 0;
    g_ctx->platform_ops = saved;
    reset_all_peers();
}

/* What exactly fits is taken: a frame, and a queue. */
static void test_exact_fits(void)
{
    PT_PlatformOps *saved = install_mock_ops();
    PT_Context *pub = (PT_Context *)g_ctx;
    PT_Peer_Internal *p = connected_mock();
    PT_Peer *to = (PT_Peer *)p;
    size_t was_send = p->tcp_send_size, was_q = p->txq_size;
    size_t was_recv = p->tcp_recv_size;

    printf("[exact_fits]\n");
    p->tcp_send_size = 12;
    TAKEN(PT_Send(pub, to, MSG_TYPE, counted(8), 8));
    CHECK(g_wire_len == 12 && g_wire[3] == 0, "not chunked at the limit");

    p->tcp_send_size = was_send;
    p->txq_size = 28;               /* 24, and room left for a goodbye */
    p->txq_head = p->txq_len = 0;
    CHECK(PT_Send(pub, to, MSG_TYPE, counted(20), 20) == PT_OK,
          "as large as the queue");
    g_tcp_window = 0;
    CHECK(PT_Send(pub, to, MSG_TYPE, counted(8), 8) == PT_OK &&
          PT_Send(pub, to, MSG_TYPE, counted(8), 8) == PT_OK,
          "the queue filled to the last byte");
    CHECK(p->txq_len == 24 && !p->tx_failed, "full, not failed");
    g_tcp_window = -1;
    CHECK(PT_Send(pub, to, MSG_TYPE, counted(16), 16) == PT_OK,
          "a full queue the transport then takes");
    g_tcp_window = 0;
    TAKEN(PT_Send(pub, to, MSG_TYPE, counted(8), 8));
    TAKEN(PT_Send(pub, to, MSG_TYPE, counted(8), 8));
    CHECK(PT_Send(pub, to, MSG_TYPE, counted(1), 1) == PT_ERR_QUEUE_FULL &&
          !p->tx_failed && p->txq_len == 24, "one byte too many");
    pt_messaging_send_goodbye(g_ctx, p);
    CHECK(p->txq_len == 28, "a goodbye always has its room");
    p->txq_size = was_q;

    p = connected_mock();
    p->tcp_recv_size = 10;
    feed_bytes(p, (const unsigned char *)"\0\6\12\0abcdef", 10);
    CHECK(g_messages == 1 && g_last_msg_len == 6, "a frame that fills it");
    p->tcp_recv_size = was_recv;

    g_wire_on = 0;
    g_ctx->platform_ops = saved;
    reset_all_peers();
}

static void test_fast_header(void)
{
    PT_PlatformOps *saved = install_mock_ops();
    PT_Context *pub = (PT_Context *)g_ctx;
    PT_Peer_Internal *p = connected_mock();

    printf("[fast_header]\n");
    PT_RegisterMessage(pub, MSG_TYPE, PT_FAST);
    TAKEN(PT_Send(pub, (PT_Peer *)p, MSG_TYPE, counted(515), 515));
    CHECK(g_udp_last_len == 518 && g_udp_last[0] == 2 && g_udp_last[1] == 3 &&
          g_udp_last[2] == MSG_TYPE, "length, big end first, and type");
    PT_RegisterMessage(pub, MSG_TYPE, PT_RELIABLE);
    g_wire_on = 0;
    g_ctx->platform_ops = saved;
    reset_all_peers();
}

/* A chunk with no beginning writes nowhere. */
static void test_stray_chunk_ignored(void)
{
    PT_Peer_Internal *p = connected_mock();

    printf("[stray_chunk_ignored]\n");
    g_wire_on = 0;
    p->reassembly_stride = 4;
    p->reassembly_type = MSG_TYPE;
    memset(p->reassembly_buf, 0x5A, 16);
    stage_chunk(p, 1, 3, "wxyz");
    pt_messaging_process_tcp_data(g_ctx, p);
    CHECK(p->reassembly_buf[4] == 0x5A && g_messages == 0 &&
          p->tcp_recv_len == 0, "consumed, not stored");
    reset_all_peers();
}

static void test_heard_again_after_a_drop(void)
{
    unsigned char pkt[64];
    size_t n = build_discovery(pkt, PT_WIRE_VERSION,
                               PT_DISCOVERY_FLAG_ANNOUNCE, "b");

    printf("[heard_again_after_a_drop]\n");
    reset_all_peers();
    reset_recorders();
    heard(pkt, n, ip_from_bytes(10, 0, 0, 9));
    CHECK(g_discovered == 1, "a name of one letter is heard");
    g_ctx->peers[0].state = PT_PEER_DISCONNECTED;
    heard(pkt, n, ip_from_bytes(10, 0, 0, 9));
    CHECK(g_discovered == 1 && g_ctx->peers[0].state == PT_PEER_DISCOVERED,
          "to be dialled again, and not said found twice");
    reset_all_peers();
}

/* The place after the last peer is the first peer's receive buffer: what
   the network wrote there is never read as a peer. */
static PT_Peer_Internal *forge_peer_past_the_last(unsigned long ip,
                                                  PT_PeerState state)
{
    PT_Peer_Internal *past = &g_ctx->peers[g_ctx->max_peers];

    memset(past, 0, sizeof(*past));
    past->in_use = 1;
    past->state = state;
    past->ip_addr = ip;
    past->platform_peer.tcp_fd = -1;
    return past;
}

static void test_no_peer_past_the_last(void)
{
    PT_PlatformOps *saved = install_mock_ops();
    PT_Context *pub = (PT_Context *)g_ctx;
    int own = g_ctx->own_count;
    unsigned long own_ip = g_ctx->own_ip[0], own_mask = g_ctx->own_mask[0];

    printf("[no_peer_past_the_last]\n");
    reset_all_peers();
    reset_recorders();
    g_ctx->own_count = 1;
    g_ctx->own_ip[0] = ip_from_bytes(10, 1, 1, 5);
    g_ctx->own_mask[0] = ip_from_bytes(255, 255, 255, 0);
    g_ctx->local_ip = ip_from_bytes(10, 9, 9, 9);
    forge_peer_past_the_last(ip_from_bytes(10, 1, 1, 1), PT_PEER_CONNECTED);
    CHECK(strcmp(PT_GetLocalAddress(pub), "10.9.9.9") == 0,
          "not asked for our own address");
    CHECK(PT_GetPeerRank(pub, NULL) == 0, "not ranked");
    CHECK(PT_GetPeerCount(pub) == 0, "not counted");

    forge_peer_past_the_last(ip_from_bytes(10, 9, 9, 200),
                             PT_PEER_DISCOVERED);
    PT_EnableAutoMesh(pub, 1);
    g_ctx->mesh_dial_timer = 0;
    g_ctx->current_time += 100000;
    PT_Poll(pub);
    CHECK(g_connect_calls == 0, "not dialled");
    PT_EnableAutoMesh(pub, 0);

    memset(&g_ctx->peers[g_ctx->max_peers], 0, sizeof(g_ctx->peers[0]));
    g_ctx->own_count = own;
    g_ctx->own_ip[0] = own_ip;
    g_ctx->own_mask[0] = own_mask;
    g_ctx->platform_ops = saved;
}

/* A second context: its memory as given, its name in the next announcement,
   and on the way out only what is connected is closed. */
static void test_second_context(void)
{
    static PT_PlatformOps ops;
    PT_Context_Internal *c;
    PT_Context *pub;
    size_t i, dirty = 0;
    int k;

    printf("[second_context]\n");
    if (PT_Init(&pub, "second") != PT_OK) {
        CHECK(0, "second context");
        return;
    }
    c = (PT_Context_Internal *)pub;
    for (i = 0; i < c->peers[0].tcp_recv_size; i++) {
        if (c->peers[0].tcp_recv_buf[i]) dirty++;
    }
    CHECK(dirty == 0, "no peer is set up past the last");
    CHECK(c->message_types[0] == PT_RELIABLE &&
          c->message_types[255] == PT_RELIABLE, "every type starts reliable");

    ops = *c->platform_ops;
    ops.udp_broadcast = mock_udp_broadcast;
    ops.tcp_disconnect = counting_disconnect;
    c->platform_ops = &ops;
    TAKEN(PT_SetAppID(pub, "g2"));
    pt_discovery_broadcast(c);
    CHECK(memcmp(g_udp_last + PT_DISCOVERY_HEADER, "\0g2", 4) == 0,
          "a new identity is announced");

    for (k = 0; k < 3; k++) {
        c->peers[k].in_use = 1;
        c->peers[k].state = PT_PEER_CONNECTED;
    }
    c->peers[1].state = PT_PEER_DISCOVERED;
    g_ctx = c;
    g_disconnect_calls = 0;
    PT_Shutdown(pub);
    CHECK(g_disconnect_calls == 0, "no close is begun: the backend ends them");
}

/* The queue and the receive buffer, to the byte. */
static void test_queue_edges(void)
{
    PT_PlatformOps *saved = install_mock_ops();
    PT_Context *pub = (PT_Context *)g_ctx;
    PT_Peer_Internal *p = connected_mock();
    PT_Peer *to = (PT_Peer *)p;
    size_t was_send = p->tcp_send_size, was_q = p->txq_size;
    size_t was_recv = p->tcp_recv_size;
    int sends;

    printf("[queue_edges]\n");
    p->txq_size = 24;
    g_tcp_window = 0;
    TAKEN(PT_Send(pub, to, MSG_TYPE, counted(9), 9));      /* 13 held, 11 free */
    CHECK(PT_Send(pub, to, MSG_TYPE, counted(8), 8) == PT_ERR_QUEUE_FULL &&
          p->txq_len == 13, "no room for the header");

    p = connected_mock();
    p->txq_size = 28;
    g_tcp_window = 0;
    TAKEN(PT_Send(pub, to, MSG_TYPE, counted(8), 8));      /* 12 held, 12 free */
    sends = g_tcp_sends;
    CHECK(PT_Send(pub, to, MSG_TYPE, counted(8), 8) == PT_OK &&
          g_tcp_sends == sends + 1, "what fits is queued, then pushed once");

    p = connected_mock();
    p->tcp_send_size = 12;
    p->txq_size = 16;
    g_tcp_window = 0;
    CHECK(PT_Send(pub, to, MSG_TYPE, counted(8), 8) == PT_OK &&
          p->txq_len == 12, "one frame, one short header");
    p = connected_mock();
    p->txq_size = 39;       /* three chunks of 4 need 36, and a goodbye 4 */
    CHECK(PT_Send(pub, to, MSG_TYPE, counted(12), 12) == PT_ERR_QUEUE_FULL &&
          p->txq_len == 0 && !p->tx_failed, "every chunk has its header");
    p->tcp_send_size = was_send;
    p->txq_size = was_q;

    p = connected_mock();
    p->tcp_recv_size = 16;
    feed_bytes(p, (const unsigned char *)"\0\10\12\1\0\0\0\1abcdefgh", 16);
    CHECK(g_messages == 1 && p->state == PT_PEER_CONNECTED,
          "a chunk that fills the buffer");
    p->tcp_recv_size = was_recv;

    g_wire_on = 0;
    g_ctx->platform_ops = saved;
    reset_all_peers();
}

static PT_Link g_links[2];          /* the second is past the pool's end */

static PT_Link *link_at(int i) { return &g_links[i]; }
static void link_abort(int i) { pt_link_to(&g_links[i], PT_LINK_FREE); }
static void link_step(int i) { (void)i; }

/* Who owns a link lasts only while it is being made or is open, a move not
   in the table is logged, and a pool ends where it says. */
static void test_link_table(void)
{
    static const int KEEPS[] = {
        PT_LINK_DIALING, PT_LINK_ACCEPTING, PT_LINK_OPEN };
    static const int DROPS[] = {
        PT_LINK_FREE, PT_LINK_BROKEN, PT_LINK_LISTENING };
    static const PT_LinkPool pool = { 1, link_at, link_abort, link_step };
    PT_Peer_Internal *p = fresh_peer(PT_PEER_CONNECTED);
    PT_Link link;
    size_t i;

    printf("[link_table]\n");
    memset(&link, 0, sizeof(link));
    g_log_want = "Bad link move";
    g_log_hits = 0;
    clog_set_network_sink(count_log, NULL);
    for (i = 0; i < 3; i++) {
        link.state = PT_LINK_FREE;
        link.owner = p;
        pt_link_to(&link, KEEPS[i]);
        CHECK(link.owner == p, "owner kept");
        pt_link_to(&link, DROPS[i]);
        CHECK(link.owner == NULL, "owner let go");
    }
    CHECK(g_log_hits == 1, "one of those moves is not in the table");
    clog_set_network_sink(NULL, NULL);

    g_links[0].state = PT_LINK_OPEN;
    g_links[1].state = PT_LINK_FREE;
    CHECK(pt_link_take(&pool) == -1, "nothing past the pool's end");
    g_links[0].state = PT_LINK_OPEN;
    g_links[1].state = PT_LINK_PARTING;
    g_links[1].parting.peer = p;
    pt_link_close(&pool, 0, p, 1);
    CHECK(g_links[0].state == PT_LINK_PARTING, "a healthy one parts");
    CHECK(g_links[1].state == PT_LINK_PARTING, "nor closed past it");
    reset_all_peers();
}

/* A dialler's hello: a keep-alive whose payload is his name field.  Without
   the NUL the whole field is filled with the name's first letter. */
static size_t hello(unsigned char *to, const char *name, size_t with_nul)
{
    const size_t len = PT_NAME_MAX + 1;

    to[0] = 0;
    to[1] = (unsigned char)len;
    to[2] = PT_MSG_TYPE_KEEPALIVE;
    to[3] = 0;
    memset(to + PT_TCP_HEADER_SIZE, with_nul ? 0 : name[0], len);
    memcpy(to + PT_TCP_HEADER_SIZE, name, strlen(name));
    return PT_TCP_HEADER_SIZE + len;
}

/* A call from an address never heard of, then these bytes on it. */
static PT_Peer_Internal *called_by_stranger(const unsigned char *b, size_t n)
{
    PT_PlatformPeer link;
    PT_Peer_Internal *p;

    reset_all_peers();
    reset_recorders();
    memset(&link, 0, sizeof(link));
    link.tcp_fd = -1;
    p = incoming_from(inet_addr("10.1.2.3"), &link);
    if (!p) return NULL;
    CHECK(g_connected == 0, "no on_connected before the name is there");
    stage_bytes(p, b, n);
    pt_messaging_process_tcp_data(g_ctx, p);
    return p;
}

/* PT_OnConnected names the peer, though it never announced itself to us. */
static void test_name_comes_with_the_link(void)
{
    unsigned char b[64];
    PT_Peer_Internal *p;
    size_t n;

    printf("[name_comes_with_the_link]\n");
    n = hello(b, "Zed", 1);
    p = called_by_stranger(b, n);
    CHECK(p && g_connected == 1 && strcmp(p->name, "Zed") == 0,
          "his name, then on_connected, once");

    p = called_by_stranger(b, n - 1);
    CHECK(p && g_connected == 0, "half a frame tells nothing yet");

    n = hello(b, "a-name-of-thirty-one-bytes-long", 1);
    p = called_by_stranger(b, n);
    CHECK(p && strlen(p->name) == PT_NAME_MAX, "31 bytes are taken");
    n = hello(b, "a-name-of-thirty-two-bytes-long!", 1);
    p = called_by_stranger(b, n);
    CHECK(p && g_connected == 1 && p->name[0] == '\0', "32 are not");
    n = hello(b, "Zed", 0);
    p = called_by_stranger(b, n);
    CHECK(p && g_connected == 1 && p->name[0] == '\0', "nor without a NUL");
}

/* A caller whose first frame is no hello is reported too, without a name. */
static void test_caller_without_a_name(void)
{
    unsigned char b[64];
    PT_Peer_Internal *p;

    printf("[caller_without_a_name]\n");
    /* what a peer says while idle is no name */
    memset(b, 0, 10);
    b[1] = PT_KEEPALIVE_SIZE;
    b[2] = PT_MSG_TYPE_KEEPALIVE;
    p = called_by_stranger(b, 4 + PT_KEEPALIVE_SIZE);
    CHECK(p && g_connected == 1 && p->name[0] == '\0', "zeros are no name");

    /* an empty keepalive, or a message straight away */
    memset(b, 0, 4);
    b[2] = PT_MSG_TYPE_KEEPALIVE;
    p = called_by_stranger(b, 4);
    CHECK(p && g_connected == 1 && p->name[0] == '\0',
          "with no hello the first frame announces him, without a name");
    p = called_by_stranger(MSG_HI, sizeof(MSG_HI));
    CHECK(p && strcmp(g_order, "CM") == 0, "on_connected before his message");
    p = called_by_stranger(GOODBYE, sizeof(GOODBYE));
    CHECK(p && g_connected == 1 && g_disconnected == 1,
          "a goodbye at once: both are told");

    /* gone before anything came: the application never heard of him */
    p = called_by_stranger(b, 0);
    if (p) pt_handle_peer_disconnect(g_ctx, p, PT_DISCONNECT_ERROR);
    CHECK(g_connected == 0 && g_disconnected == 0, "neither callback");
    CHECK(p && PT_GetPeerState((PT_Peer *)p) == PT_PEER_DISCOVERED,
          "and he was never connected");
}

/* The one who dials says who he is, first thing on the link. */
static void test_link_begins_with_the_name(void)
{
    PT_PlatformPeer link;
    PT_Peer_Internal *p;
    const size_t len = PT_NAME_MAX + 1;

    printf("[link_begins_with_the_name]\n");
    PT_PlatformOps *saved = install_mock_ops();

    p = fresh_peer(PT_PEER_DISCONNECTED);
    reset_recorders();
    pt_complete_connect(g_ctx, p, 1);
    CHECK(g_tcp_last_frame_len == PT_TCP_HEADER_SIZE + len &&
          g_tcp_last_frame[2] == PT_MSG_TYPE_KEEPALIVE &&
          memcmp(g_tcp_last_frame + 4, "seam-test", sizeof("seam-test")) == 0,
          "the one who dialled");

    reset_all_peers();
    reset_recorders();
    memset(&link, 0, sizeof(link));
    link.tcp_fd = -1;
    g_tcp_sends = 0;
    CHECK(incoming_from(inet_addr("10.1.2.3"), &link) != NULL &&
          g_tcp_sends == 0, "the one who was called has nothing to say");
    g_ctx->platform_ops = saved;
    reset_all_peers();
}

/* Our dial has connected; the far end has not said anything yet. */
static PT_Peer_Internal *dialled(void)
{
    PT_Peer_Internal *p = fresh_peer(PT_PEER_DISCONNECTED);

    reset_recorders();
    pt_complete_connect(g_ctx, p, 1);
    return p;
}

/* His idle keep-alive arrives. */
static void he_speaks(PT_Peer_Internal *p)
{
    static const unsigned char idle[4 + PT_KEEPALIVE_SIZE] = {
        0, PT_KEEPALIVE_SIZE, PT_MSG_TYPE_KEEPALIVE
    };

    stage_bytes(p, idle, sizeof(idle));
    pt_messaging_process_tcp_data(g_ctx, p);
}

/* The application may give up a dial that has connected and not been heard:
   no connection it was never told of comes up, and none is told as ended. */
static void test_disconnect_before_heard(void)
{
    PT_PlatformOps *saved = install_mock_ops();
    PT_Peer_Internal *p;

    printf("[disconnect_before_heard]\n");
    p = dialled();
    PT_Disconnect((PT_Context *)g_ctx, (PT_Peer *)p);
    CHECK(p->state == PT_PEER_DISCONNECTED && g_disconnect_calls == 1,
          "the link is dropped");
    CHECK(g_connected == 0 && g_disconnected == 0, "with no callback");
    g_ctx->platform_ops = saved;
}

/* A connection that never spoke is told to nobody: the dial failed. */
static void test_dialler_waits_to_be_heard(void)
{
    PT_PlatformOps *saved = install_mock_ops();
    PT_Peer_Internal *p;

    printf("[dialler_waits_to_be_heard]\n");
    p = dialled();
    CHECK(g_connected == 0 &&
          PT_GetPeerState((PT_Peer *)p) == PT_PEER_DISCOVERED,
          "connected, and nothing heard: not told");
    CHECK(PT_Send((PT_Context *)g_ctx, (PT_Peer *)p, 1, "x", 1) ==
              PT_ERR_NOT_CONNECTED &&
          PT_GetPeerRank((PT_Context *)g_ctx, (PT_Peer *)p) == -1,
          "nor sent to, nor ranked");
    he_speaks(p);
    CHECK(g_connected == 1 &&
          PT_GetPeerState((PT_Peer *)p) == PT_PEER_CONNECTED,
          "his first frame: on_connected");
    pt_handle_peer_disconnect(g_ctx, p, PT_DISCONNECT_ERROR);

    p = dialled();
    pt_handle_peer_disconnect(g_ctx, p, PT_DISCONNECT_ERROR);
    CHECK(g_connected == 0 && g_disconnected == 0, "neither callback");
    CHECK(g_errors == 1 && g_last_error == PT_ERR_DIAL_FAILED,
          "PT_Connect is told its dial failed");

    p = dialled();
    PT_Disconnect((PT_Context *)g_ctx, (PT_Peer *)p);
    CHECK(g_errors == 0 && g_disconnected == 0, "given up by us: nothing");
    g_ctx->platform_ops = saved;
    reset_all_peers();
}

/* One sweep of auto-mesh at this time: did it dial? */
static int swept_at(unsigned long now)
{
    int before = g_connect_calls;

    g_ctx->current_time = now;
    g_ctx->mesh_dial_timer = 0;
    pt_mesh_dial_sweep(g_ctx);
    return g_connect_calls != before;
}

/* A full Mac takes the call and drops it: we wait longer each time. */
static void test_silent_links_back_off(void)
{
    static const unsigned long wait[] = {2, 4, 8, 16, 32, 60, 60};
    PT_PlatformOps *saved = install_mock_ops();
    PT_Peer_Internal *p;
    unsigned long now = 1000;
    size_t i;
    int ok = 1;

    printf("[silent_links_back_off]\n");
    reset_all_peers();
    reset_recorders();
    g_ctx->auto_mesh = 1;
    g_ctx->local_ip = 0x0A000001UL;
    p = dialled();
    p->ip_addr = 0x0A0000C8UL;
    for (i = 0; i < sizeof(wait) / sizeof(wait[0]); i++) {
        g_ctx->current_time = now;
        pt_handle_peer_disconnect(g_ctx, p, PT_DISCONNECT_ERROR);
        if (swept_at(now + wait[i] - 1) || !swept_at(now + wait[i])) ok = 0;
        now += wait[i];
        pt_complete_connect(g_ctx, p, 1);
    }
    CHECK(ok, "2, 4, 8, 16, 32 and then 60 s");

    he_speaks(p);
    g_ctx->current_time = now;
    pt_handle_peer_disconnect(g_ctx, p, PT_DISCONNECT_ERROR);
    CHECK(swept_at(now), "a link that spoke ends: no wait");
    pt_complete_connect(g_ctx, p, 1);
    pt_handle_peer_disconnect(g_ctx, p, PT_DISCONNECT_ERROR);
    CHECK(!swept_at(now + 1) && swept_at(now + 2), "and it starts at 2 again");
    g_ctx->auto_mesh = 0;
    g_ctx->platform_ops = saved;
    reset_all_peers();
}

/* A frozen program's system still accepts: dials that connect and are never
   answered must not put off the loss. */
static void test_unanswered_redials_do_not_hold_a_peer(void)
{
    PT_PlatformOps *saved = install_mock_ops();
    PT_Peer_Internal *p;
    unsigned long t = 1000;
    int told;

    printf("[unanswered_redials_do_not_hold_a_peer]\n");
    reset_all_peers();
    reset_recorders();
    g_ctx->local_ip = 0x0A000001UL;
    g_ctx->discovery_listening = 1;
    g_ctx->current_time = t;
    p = dialled();
    p->ip_addr = 0x0A0000C8UL;
    g_ctx->peer_count = 1;
    he_speaks(p);
    pt_handle_peer_disconnect(g_ctx, p, PT_TIMEOUT);    /* he froze */
    pt_complete_connect(g_ctx, p, 1);
    g_ctx->current_time = t + 8;
    pt_handle_peer_disconnect(g_ctx, p, PT_TIMEOUT);
    pt_complete_connect(g_ctx, p, 1);                   /* and again */
    g_ctx->current_time = t + PT_DISCOVERY_TIMEOUT - 1;
    pt_discovery_check_timeouts(g_ctx);
    CHECK(g_lost == 0, "kept for 15 s after the link");
    told = g_errors;
    g_ctx->current_time = t + PT_DISCOVERY_TIMEOUT;
    pt_discovery_check_timeouts(g_ctx);
    CHECK(g_lost == 1 && p->in_use == 0, "then lost, a dial open or not");
    CHECK(g_disconnected == 1 && g_errors == told,
          "the unanswered dial ends without a word");
    g_ctx->discovery_listening = 0;
    g_ctx->platform_ops = saved;
    reset_all_peers();
}

/* A slow machine that polls only every 5 s is heard only that often, and
   after a broken link its program answers the redial 5 s late. */
static void test_slow_poller_is_not_given_up(void)
{
    PT_PlatformOps *saved = install_mock_ops();
    PT_Peer_Internal *p;
    unsigned long t = 1000;
    int k;

    printf("[slow_poller_is_not_given_up]\n");
    reset_all_peers();
    reset_recorders();
    g_ctx->local_ip = 0x0A000001UL;
    g_ctx->discovery_listening = 1;
    g_ctx->current_time = t;
    p = dialled();
    p->ip_addr = 0x0A0000C8UL;
    p->last_seen = t;               /* his announcement */
    g_ctx->peer_count = 1;
    he_speaks(p);
    for (k = 1; k <= 12; k++) {
        g_ctx->current_time = t += 5;
        pt_discovery_check_timeouts(g_ctx);     /* before he is read */
        if (k == 4) {
            pt_handle_peer_disconnect(g_ctx, p, PT_TIMEOUT);
            pt_complete_connect(g_ctx, p, 1);
        } else if (k != 5) {    /* one poll goes by without his answer */
            he_speaks(p);
        }
    }
    CHECK(g_lost == 0 && p->in_use && p->state == PT_PEER_CONNECTED,
          "not given up in a minute");
    g_ctx->discovery_listening = 0;
    g_ctx->platform_ops = saved;
    reset_all_peers();
}

/* A link goes, the peer announces again, the redial is refused: it stays
   DISCOVERED, not DISCONNECTED and back every 2 s. */
static void test_state_holds_after_refused_redial(void)
{
    PT_PlatformOps *saved = install_mock_ops();
    PT_Peer_Internal *p;
    const PT_Peer *pub;
    unsigned char pkt[PT_DISCOVERY_MAX];
    size_t n;

    printf("[state_holds_after_refused_redial]\n");
    reset_all_peers();
    g_ctx->local_ip = 0x0A000001UL;
    p = fresh_peer(PT_PEER_CONNECTED);
    pub = (const PT_Peer *)p;
    p->ip_addr = 0x0A000009UL;
    g_ctx->peer_count = 1;
    pt_handle_peer_disconnect(g_ctx, p, PT_DISCONNECT_ERROR);
    CHECK(PT_GetPeerState(pub) == PT_PEER_DISCONNECTED, "just gone");
    n = build_discovery(pkt, PT_WIRE_VERSION, PT_DISCOVERY_FLAG_ANNOUNCE,
                        "mock");
    heard(pkt, n, p->ip_addr);
    CHECK(PT_GetPeerState(pub) == PT_PEER_DISCOVERED, "heard again");
    TAKEN(PT_Connect((PT_Context *)g_ctx, (PT_Peer *)p));
    pt_complete_connect(g_ctx, p, 0);
    CHECK(PT_GetPeerState(pub) == PT_PEER_DISCOVERED, "refused: the same");
    g_ctx->platform_ops = saved;
    reset_all_peers();
}

/* A port scan, say: a caller who never sent his name is forgotten without a
   word.  One whose link was heard is told of, name or none. */
static void test_nameless_caller_forgotten(void)
{
    PT_PlatformOps *saved = install_mock_ops();
    PT_Peer_Internal *p;
    PT_PlatformPeer link;
    int heard_him;

    printf("[nameless_caller_forgotten]\n");
    for (heard_him = 0; heard_him < 2; heard_him++) {
        reset_all_peers();
        reset_recorders();
        memset(&link, 0, sizeof(link));
        p = (PT_Peer_Internal *)pt_handle_incoming_connection(
            g_ctx, 0x0A000009UL, &link);
        if (!p) { CHECK(0, "taken"); break; }
        /* one heard need not have a name */
        p->linked = p->reported = heard_him;
        pt_handle_peer_disconnect(g_ctx, p, PT_DISCONNECT_ERROR);
        pt_remove_peer(g_ctx, p);
        CHECK(g_lost == heard_him && g_ctx->peer_count == 0,
              "forgotten, and said only if he was");
    }
    g_ctx->platform_ops = saved;
    reset_all_peers();
}

static void test_chunk_of_another_type(void)
{
    static const unsigned char C0[10] = {
        0x00, 0x02, MSG_TYPE + 1, PT_CHUNK_FLAG, 0x00, 0x00, 0x00, 0x02,
        'A', 'A' };
    static const unsigned char C1[10] = {
        0x00, 0x02, MSG_TYPE, PT_CHUNK_FLAG, 0x00, 0x01, 0x00, 0x02,
        'B', 'B' };
    PT_Peer_Internal *p = fresh_peer(PT_PEER_CONNECTED);

    printf("[chunk_of_another_type]\n");
    reset_recorders();
    feed_bytes(p, C0, sizeof(C0));
    feed_bytes(p, C1, sizeof(C1));
    CHECK(g_messages == 0 && p->reassembly_total == 0,
          "two types make no message");
    reset_all_peers();
}

/* The end of the queue is kept free for the goodbye. */
static void test_room_for_the_goodbye(void)
{
    PT_PlatformOps *saved = install_mock_ops();
    PT_Context *pub = (PT_Context *)g_ctx;
    PT_Peer_Internal *p = connected_mock();
    size_t was = p->txq_size;

    printf("[room_for_the_goodbye]\n");
    p->txq_size = 9 + PT_TCP_HEADER_SIZE;
    g_tcp_window = 0;
    CHECK(PT_Send(pub, (PT_Peer *)p, MSG_TYPE, counted(9), 9) ==
          PT_ERR_QUEUE_FULL, "a message leaves room for a goodbye");
    p->txq_size = PT_TCP_HEADER_SIZE;
    pt_messaging_send_goodbye(g_ctx, p);
    CHECK(p->txq_len == PT_TCP_HEADER_SIZE, "and the goodbye takes it");
    CHECK(PT_Send(pub, (PT_Peer *)p, MSG_TYPE, NULL, 0) != PT_ERR_INVALID_ARG,
          "nothing may be sent from nowhere");
    p->txq_size = was;
    g_tcp_window = -1;
    g_wire_on = 0;
    g_ctx->platform_ops = saved;
    reset_all_peers();
}

/* A queue with nothing left is not looked at again. */
static void test_empty_queue_is_done_with(void)
{
    PT_PlatformOps *saved = install_mock_ops();

    printf("[empty_queue_is_done_with]\n");
    connected_mock();
    g_ctx->tx_dirty = 1;
    PT_Poll((PT_Context *)g_ctx);
    CHECK(!g_ctx->tx_dirty, "an empty queue is done with");
    g_wire_on = 0;
    g_ctx->platform_ops = saved;
    reset_all_peers();
}

/* A timer more than an interval ahead was armed before the clock wrapped:
   the first second past the interval counts. */
static void test_mesh_timer_just_past_an_interval(void)
{
    PT_PlatformOps *saved = install_mock_ops();
    PT_Peer_Internal *p;
    unsigned long now;

    printf("[mesh_timer_just_past_an_interval]\n");
    reset_all_peers();
    reset_recorders();
    p = fresh_peer(PT_PEER_DISCOVERED);
    p->ip_addr = 0x0A000003UL;
    g_ctx->local_ip = 0x0A000002UL;
    g_ctx->peer_count = 1;
    g_ctx->auto_mesh = 1;
    do {    /* again if the second turned under us */
        p->state = PT_PEER_DISCOVERED;
        dial_at(p, 0);
        now = pt_platform_time();
        g_ctx->mesh_dial_timer = now + PT_MESH_RETRY_INTERVAL + 1;
        PT_Poll((PT_Context *)g_ctx);
    } while (pt_platform_time() != now);
    CHECK(p->dial == PT_DIAL_PENDING, "dials");
    g_ctx->auto_mesh = 0;
    g_ctx->platform_ops = saved;
    reset_all_peers();
}

/* A full Mac says so before it closes, and the dial that failed says it. */
static void test_full_is_said(void)
{
    PT_PlatformOps *saved = install_mock_ops();
    PT_Peer_Internal *p;
    unsigned char pkt[64];
    size_t n;

    printf("[full_is_said]\n");
    reset_all_peers();
    g_ctx->discovery_listening = 1;
    g_ctx->local_ip = 0x0A000001UL;
    p = dialled();
    p->ip_addr = inet_addr("10.0.0.200");
    n = build_discovery(pkt, PT_WIRE_VERSION, PT_DISCOVERY_FLAG_FULL, "full");
    pt_discovery_receive(g_ctx, pkt, n, p->ip_addr);
    pt_handle_peer_disconnect(g_ctx, p, PT_DISCONNECT_ERROR);
    CHECK(g_errors == 1 && g_last_error == PT_ERR_NO_ROOM, "no room there");

    g_errors = 0;
    TAKEN(PT_Connect((PT_Context *)g_ctx, (PT_Peer *)p));
    pt_complete_connect(g_ctx, p, 1);
    pt_handle_peer_disconnect(g_ctx, p, PT_DISCONNECT_ERROR);
    CHECK(g_errors == 1 && g_last_error == PT_ERR_DIAL_FAILED,
          "said of that dial only");
    g_ctx->platform_ops = saved;
    reset_all_peers();
}

/* The one who was called answers the hello at once, so that the caller can
   tell his application; and with every link taken he says so instead. */
static void test_the_called_answers(void)
{
    PT_PlatformOps *saved = install_mock_ops();
    PT_PlatformPeer link;
    PT_Peer_Internal *p;
    unsigned char b[64];
    unsigned char *buf;
    int i;

    printf("[the_called_answers]\n");
    reset_all_peers();
    reset_recorders();
    memset(&link, 0, sizeof(link));
    link.tcp_fd = -1;
    p = incoming_from(inet_addr("10.1.2.3"), &link);
    stage_bytes(p, b, hello(b, "Zed", 1));
    pt_messaging_process_tcp_data(g_ctx, p);
    CHECK(g_tcp_sends == 1 &&
          g_tcp_last_frame_len == PT_TCP_HEADER_SIZE + PT_KEEPALIVE_SIZE &&
          g_tcp_last_frame[2] == PT_MSG_TYPE_KEEPALIVE, "one keep-alive back");
    he_speaks(p);
    CHECK(g_tcp_sends == 1, "and none for an ordinary one");

    reset_all_peers();
    reset_recorders();
    /* he is known, and every link's buffers are in use */
    for (i = 0; i < g_ctx->max_peers; i++) {
        p = pt_alloc_peer(g_ctx);
        p->ip_addr = inet_addr("10.1.3.1") + (unsigned long)i;
        p->state = PT_PEER_CONNECTED;
    }
    p = &g_ctx->peers[0];
    p->state = PT_PEER_DISCOVERED;
    p->ip_addr = inet_addr("10.1.2.3");
    buf = p->tcp_recv_buf;
    p->tcp_recv_buf = NULL;
    g_udp_broadcasts = 0;
    CHECK(incoming_from(p->ip_addr, &link) == NULL &&
          g_udp_broadcasts == 1 && g_udp_last[5] == PT_DISCOVERY_FLAG_FULL,
          "full is said");
    p->tcp_recv_buf = buf;
    g_ctx->slots_warned = 0;    /* the next test's warning is due */
    g_ctx->platform_ops = saved;
    reset_all_peers();
}

/* a list of names reads to the duplication check as copies of itself */
/* jscpd:ignore-start */
static void (*const g_tests[])(void) = {
    test_disconnect_before_heard,
    test_dialler_waits_to_be_heard,
    test_silent_links_back_off,
    test_unanswered_redials_do_not_hold_a_peer,
    test_slow_poller_is_not_given_up,
    test_full_is_said,
    test_nameless_caller_forgotten,
    test_queue_wraps_full,
    test_borrowed_buffers_serve,
    test_chunk_of_another_type,
    test_room_for_the_goodbye,
    test_empty_queue_is_done_with,
    test_mesh_timer_just_past_an_interval,
    test_state_holds_after_refused_redial,
    test_the_called_answers,
    test_name_comes_with_the_link,
    test_caller_without_a_name,
    test_link_begins_with_the_name,
    test_announces_own_name,
    test_callback_user_data,
    test_debug_datagram,
    test_quit_says_goodbye,
    test_dial_given_up_is_released,
    test_new_link_restarts_timers,
    test_dial_timeout_says_so,
    test_stop_discovery_is_quiet,
    /* Event-seam transitions */
    test_connect_success,
    test_connect_failure,
    test_close_clean_goodbye,
    test_close_abrupt,
    test_close_message_then_goodbye,
    test_poll_drain_order,

    /* Simultaneous-connect tiebreaker + no-room */
    test_tiebreak_swap_outbound_for_incoming,
    test_tiebreak_lower_keeps_outbound,
    test_tiebreak_true_duplicate_rejected,
    test_no_room_leaves_fd_to_platform,
    test_incoming_adoption,
    test_incoming_reentrant_dial,
    test_posix_accept_fd_reuse,
    test_posix_leave_on_accept,
    test_posix_leave_then_end,
    test_posix_gone_and_back,
    test_posix_replaced_link,

    /* Auto-mesh topology maintenance */
    test_auto_mesh_sweep,
    test_auto_mesh_fallback,
    test_their_call_ends_the_wait,
    test_disconnect_holds_mesh,
    test_refused_calls,
    test_accessors,
    test_mesh_sweep_skips,
    test_frame_bounds,
    test_send_refused,

    /* Wire protocol: TCP framing / reassembly */
    test_frame_single,
    test_frame_partial_then_rest,
    test_frame_two_back_to_back,
    test_frame_batch,
    test_frames_in_any_reads,
    test_empty_queue_starts_at_front,
    test_poll_sends_what_is_queued,
    test_frame_keepalive_consumed,
    test_chunked_reassembly,
    test_chunked_many,
    test_chunk_last_full_stride,
    test_chunk_total_one,
    test_chunk_oversize_rejected,
    test_stranger_oversize_first_frame,
    test_stranger_largest_first_frame,
    test_found_before_connected,
    test_message_size_limit,
    test_full_message_round_trip,
    test_incoming_size_limit,
    test_fast_size_limit,
    test_send_to_each,
    test_chunk_forged_total,
    test_chunk_duplicate,
    test_chunk_out_of_order,
    test_chunk_stride_mismatch,
    test_chunk_reports_limited,
    test_keepalive_with_payload,
    test_disconnect_inside_callback,
    test_disconnect_in_any_read,
    test_dial_changes,
    test_error_strings,

    /* Wire protocol: UDP fast messages */
    test_udp_message,

    /* Discovery v2 parse */
    test_discovery_announce,
    test_discovery_rejects,
    test_discovery_more_after_name,
    test_discovery_version_warning,
    test_discovery_own_address,
    test_discovery_leave,
    test_discovery_leave_connected,
    test_discovery_timeout_dialing,
    test_dial_at_time_zero,
    test_removal_callback_reconnect,

    /* Peer management + ranking */
    test_peer_rank,
    test_ip_byte_order,
    test_ip_equal,
    test_alloc_peer_exhaustion,

    /* Timeout sweeps */
    test_stall_keeps_message,
    test_redial_after_quiet_discovery,
    test_discovery_timeout,
    test_peer_timeouts,
    test_keepalive_payload,
    test_keepalive_sparse,
    test_udp_keeps_link,
    test_memory_layout,
    test_reused_slot_starts_clean,
    test_spare_records,
    test_send_null_data,
    test_exact_limits,
    test_posix_reset_link,
    test_start_discovery_rules,

    /* POSIX backend */
    test_posix_partial_send_reports_count,
    test_multi_homed,
    test_own_address_refresh,
    test_peer_changes_name,
    test_debug_line_follows_name_and_address,
    test_one_broadcast_per_subnet,
    test_peer_data,
    test_local_address,
    test_chunk_changes,
    test_self_slot_removed,
    test_wall_clock_jump,
    test_udp_drain_bounded,
    test_empty_datagram,
    test_reserved_types,
    test_app_id_packet,
    test_app_id_peers,
    test_app_id_logged,
    test_reused_fd,
    test_posix_parting_full_socket,
    test_posix_parting_queue_reused,
    test_posix_parting_dial_cancelled,
    test_posix_parting_unread_input,
    test_posix_send_out_of_buffers,
    test_posix_parting_gives_up,
    test_posix_leave,
    test_posix_interrupted_recv,
    test_unannounced_times_out,
    test_empty_name,
    test_memory_accounted,
    test_misuse,
    test_restarted_peer,
    test_posix_fd_beyond_setsize,
    test_debug_send_huge_len,

    /* Clock stepping backwards */
    test_clock_step_back,
    test_clock_step_back_recovers,
    test_interval_due,

    /* TCP send error paths */
    test_send_error_paths,

    test_nothing_before_start,
    test_fast_oversize_incoming,
    test_repeated_faults,
    test_failed_dials_reported,
    test_mesh_timer_after_wrap,
    test_late_leave,
    test_stamps_after_wrap,
    test_app_dial_after_auto_mesh,
    test_held_dial_is_the_apps,
    test_each_dial_reported,
    test_posix_dial_says_refused,
    test_posix_dial_refused_at_once,
    test_nested_poll_refused,
    test_log_names_unannounced_peer,

    test_nothing_past_the_last_slot,
    test_address_list_bounds,
    test_format_ip_digits,
    test_alloc_clears_the_transport,
    test_old_link_is_read,
    test_replacing_a_link_edges,
    test_no_slot_error_is_limited,
    test_dial_starts_fresh,
    test_poll_work,
    test_queue_wraps,
    test_parting_reads_the_ring,
    test_many_small_chunks,
    test_exact_fits,
    test_fast_header,
    test_stray_chunk_ignored,
    test_heard_again_after_a_drop,
    test_no_peer_past_the_last,
    test_queue_edges,
    test_link_table,
};
/* jscpd:ignore-end */

/* PT_Shutdown calls nothing of the app's, whatever the backend says. */
static void test_shutdown_is_silent(void)
{
    static PT_PlatformOps ops;
    PT_Context *pub;
    PT_Context_Internal *ctx;

    printf("[shutdown_is_silent]\n");
    if (PT_Init(&pub, "quiet") != PT_OK) {
        CHECK(0, "PT_Init");
        return;
    }
    ctx = (PT_Context_Internal *)pub;
    ops = *ctx->platform_ops;
    g_backend_shutdown = ops.shutdown;
    ops.shutdown = noisy_shutdown;
    ctx->platform_ops = &ops;
    PT_OnError(pub, on_err, NULL);
    g_errors = 0;
    PT_Shutdown(pub);
    CHECK(g_errors == 0, "no callback during shutdown");
}

int main(void)
{
    PT_Context *pub;
    size_t i;

    clog_init("test_seam", CLOG_LVL_WARN);

    printf("=== test_seam (event-seam unit tests) ===\n");

    pick_ports();
    if (PT_Init(&pub, "") == PT_OK) {
        CHECK(strcmp(((PT_Context_Internal *)pub)->name, "peer") == 0,
              "PT_Init with no name takes the default one");
        PT_Shutdown(pub);
    }
    if (PT_Init(&pub, "seam-test") != PT_OK) {
        printf("*** FAIL: PT_Init failed ***\n");
        return 1;
    }
    g_ctx = (PT_Context_Internal *)pub;
    g_ctx->peer_top = g_ctx->max_peers; /* tests fill records */
    g_ctx->loopback_peers = 1;    /* both ends are this machine */

    PT_OnConnected(pub, on_conn, NULL);
    PT_OnDisconnected(pub, on_disc, NULL);
    PT_OnMessage(pub, MSG_TYPE, on_msg, NULL);
    PT_OnError(pub, on_err, NULL);
    PT_OnPeerDiscovered(pub, on_disc_found, NULL);
    PT_OnPeerLost(pub, on_lost, NULL);

    for (i = 0; i < sizeof(g_tests) / sizeof(g_tests[0]); i++) {
        unsigned long local = g_ctx->local_ip;  /* several set their own */

        g_tests[i]();
        g_ctx->local_ip = local;
    }
    test_shutdown_log_sink(pub);
    test_shutdown_and_rename();
    test_second_context();
    test_shutdown_inside_callback(0);
    test_shutdown_inside_callback(1);
    test_posix_failed_init();
    test_shutdown_is_silent();

    printf("=== Summary ===\n");
    printf("Checks: %d, Failures: %d\n", g_checks, g_failures);
    if (g_failures == 0) {
        printf("*** PASS ***\n");
        return 0;
    }
    printf("*** FAIL ***\n");
    return 1;
}
