/*
 * cost.c -- what PeerTalk's own code costs on a 68000, counted on a
 * simulated one (GameKit's tools/sim68k).  The core runs over a platform
 * that does nothing, so MacTCP's share of each operation is not in these
 * figures: only what PeerTalk adds to it.  See CMakeLists.txt here.
 */

#include "pt_internal.h"
#include "ask.h"

#define PAYLOAD  32             /* a game's small message */
#define PEERS    PT_MAC_MAX_PEERS
#define ROUNDS   64
#define ARENA    (512L * 1024L)

/* ------------------------------------------------------------------ */
/* The platform: it takes what it is given and keeps one of each        */
/* ------------------------------------------------------------------ */

static unsigned long g_seconds = 100;
static unsigned char g_arena[ARENA];
static size_t g_used;
static unsigned char g_datagram[600], g_frame[600], g_notice[600];
static size_t g_datagram_len, g_frame_len, g_notice_len;
static PT_Peer_Internal *g_reading;     /* has g_frame to hand over once */

static PT_Status st_ok(PT_Context_Internal *ctx) { (void)ctx; return PT_OK; }
static void st_none(PT_Context_Internal *ctx) { (void)ctx; }

static size_t keep(unsigned char *to, const void *data, size_t len)
{
    if (len > sizeof(g_frame)) len = sizeof(g_frame);
    memcpy(to, data, len);
    return len;
}

static PT_Status st_broadcast(PT_Context_Internal *ctx, unsigned short port,
                              const void *data, size_t len)
{
    (void)ctx;
    (void)port;
    g_notice_len = keep(g_notice, data, len);
    return PT_OK;
}

static PT_Status st_udp_send(PT_Context_Internal *ctx,
                             const PT_Peer_Internal *peer,
                             unsigned short port,
                             const void *data, size_t len)
{
    (void)ctx;
    (void)peer;
    (void)port;
    g_datagram_len = keep(g_datagram, data, len);
    return PT_OK;
}

static PT_Status st_listen(PT_Context_Internal *ctx, unsigned short port)
{
    (void)ctx;
    (void)port;
    return PT_OK;
}

static PT_Status st_connect(PT_Context_Internal *ctx, PT_Peer_Internal *peer)
{
    (void)ctx;
    (void)peer;
    return PT_OK;
}

static long st_tcp_send(PT_Context_Internal *ctx, PT_Peer_Internal *peer,
                        const void *data, size_t len)
{
    (void)ctx;
    (void)peer;
    g_frame_len = keep(g_frame, data, len);
    return (long)len;
}

static void st_disconnect(PT_Context_Internal *ctx, PT_Peer_Internal *peer)
{
    (void)ctx;
    (void)peer;
}

static long st_tcp_read(PT_Context_Internal *ctx, PT_Peer_Internal *peer)
{
    (void)ctx;
    (void)peer;
    return 0;
}

static int st_next_event(PT_Context_Internal *ctx, PT_Event *out)
{
    PT_Peer_Internal *p = g_reading;

    (void)ctx;
    if (!p) return 0;
    g_reading = NULL;
    memcpy(p->tcp_recv_buf + p->tcp_recv_len, g_frame, g_frame_len);
    p->tcp_recv_len += g_frame_len;
    out->type = PT_EVT_DATA;
    out->peer = p;
    return 1;
}

static PT_PlatformOps g_ops = {
    st_ok, st_none, st_broadcast, st_udp_send, st_listen, st_ok, st_connect,
    st_tcp_send, st_disconnect, st_tcp_read, st_none, st_next_event
};

PT_PlatformOps *mactcp_get_ops(void) { return &g_ops; }

void pt_platform_prepare(void) {}
void pt_platform_log_info(void) {}
unsigned long pt_platform_time(void) { return g_seconds; }
unsigned long pt_platform_ms(void) { return g_seconds << 10; }
void pt_platform_peer_clear(PT_PlatformPeer *p) { p->tcp_stream = NULL; }

/* as pt_mac_system.c sizes a 4 MB Mac */
void pt_platform_sizes(PT_Sizes *s)
{
    s->max_peers = PEERS;
    s->tcp_recv = 4100;
    s->tcp_send = 1024;
    s->send_buf = 1024;
    s->backlog = 4096;
}

void *pt_sys_alloc(size_t n)
{
    void *p = g_arena + g_used;

    n = (n + 3) & ~(size_t)3;
    if (n > ARENA - g_used) return NULL;
    g_used += n;
    return p;
}

void pt_sys_free(void *p) { (void)p; }

/* ------------------------------------------------------------------ */
/* The count                                                           */
/* ------------------------------------------------------------------ */

static PT_Context *g_ctx;
static PT_Context_Internal *g_in;
static unsigned char g_message[PAYLOAD];
static long g_heard;

static void on_message(PT_Peer *peer, unsigned char type, const void *data,
                       size_t len, void *user)
{
    (void)peer;
    (void)type;
    (void)data;
    (void)user;
    g_heard += (long)len;
}

static void say(const char *what, long value)
{
    Say(what);
    Number((int)value);
    Say("\n");
}

/* Cycles of one call of `work`, the mean of ROUNDS; `set` is not counted. */
static long cost(void (*set)(void), void (*work)(void))
{
    long sum = 0, empty = 0;
    int i, before;

    for (i = 0; i < ROUNDS; i++) {
        if (set) set();
        before = Ask(3, 0);
        work();
        sum += Ask(3, 0) - before;
        before = Ask(3, 0);
        empty += Ask(3, 0) - before;
    }
    return (sum - empty) / ROUNDS;
}

static void poll_once(void) { PT_Poll(g_ctx); }

static void next_interval(void)
{
    int i;

    g_seconds += PT_KEEPALIVE_INTERVAL;
    /* everyone has just been heard */
    for (i = 0; i < g_in->peer_count; i++) {
        g_in->peers[i].last_seen = g_seconds;
        g_in->peers[i].last_udp = g_seconds;
        g_in->peers[i].last_tcp_activity = g_seconds;
    }
}

static void send_fast(void)
{
    PT_Send(g_ctx, PT_GetPeer(g_ctx, 0), 1, g_message, PAYLOAD);
}

static void send_reliable(void)
{
    PT_Send(g_ctx, PT_GetPeer(g_ctx, 0), 2, g_message, PAYLOAD);
}

static void broadcast_fast(void)
{
    PT_Broadcast(g_ctx, 1, g_message, PAYLOAD);
}

static void receive_fast(void)
{
    pt_messaging_process_udp_data(g_in, g_datagram, g_datagram_len,
                                  g_in->peers[0].ip_addr);
}

static void a_frame_arrives(void) { g_reading = &g_in->peers[0]; }

/* Peer i announces itself and calls. */
static void join(int i)
{
    PT_PlatformPeer pp;
    unsigned long ip = 0x0A000002UL + (unsigned long)i;

    memset(&pp, 0, sizeof(pp));
    pp.tcp_stream = g_arena;            /* any address but NULL */
    g_notice[g_notice_len - 2] = (unsigned char)('a' + i);
    pt_discovery_receive(g_in, g_notice, g_notice_len, ip);
    pt_handle_incoming_connection(g_in, ip, &pp);
}

static void idle(int peers)
{
    static const char *const name[] = {
        "cycles, PT_Poll, nothing to do, no peers: ",
        "cycles, PT_Poll, nothing to do, one peer: ",
        "cycles, PT_Poll, nothing to do, eight peers: "
    };

    say(name[peers > 1 ? 2 : peers], cost(NULL, poll_once));
}

void Sim_Main(int which, int steps)
{
    int i;

    (void)which;
    (void)steps;
    if (PT_Init(&g_ctx, "cost") != PT_OK) {
        Say("PT_Init failed\n");
        Ask(0, 0);
    }
    g_in = (PT_Context_Internal *)g_ctx;
    PT_RegisterMessage(g_ctx, 1, PT_FAST);
    PT_RegisterMessage(g_ctx, 2, PT_RELIABLE);
    PT_OnMessage(g_ctx, 1, on_message, NULL);
    PT_OnMessage(g_ctx, 2, on_message, NULL);
    PT_StartDiscovery(g_ctx);
    PT_Poll(g_ctx);                     /* announces: g_notice */
    idle(0);
    join(0);
    idle(1);
    for (i = 1; i < PEERS; i++) join(i);
    idle(PEERS);
    say("cycles, PT_Poll, a keep-alive to each of eight: ",
        cost(next_interval, poll_once));
    say("cycles, PT_Send, fast, 32 bytes: ", cost(NULL, send_fast));
    say("cycles, PT_Send, reliable, 32 bytes: ", cost(NULL, send_reliable));
    say("cycles, PT_Broadcast, fast, to eight: ",
        cost(NULL, broadcast_fast));
    send_fast();
    say("cycles, a fast message in, 32 bytes: ", cost(NULL, receive_fast));
    send_reliable();
    say("cycles, PT_Poll with a reliable message in: ",
        cost(a_frame_arrives, poll_once));
    say("peers connected: ", g_in->peer_count);
    say("bytes heard: ", g_heard);
    say("datagram bytes for 32: ", (long)g_datagram_len);
    say("stream bytes for 32: ", (long)g_frame_len);
    say("bytes of a peer, records: ", (long)sizeof(PT_Peer_Internal));
    say("bytes of the context: ", (long)sizeof(PT_Context_Internal));
    say("bytes of the peers' block, eight: ",
        (long)(g_used - sizeof(PT_Context_Internal)));
    Ask(0, 0);
}
