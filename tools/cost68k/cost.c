/*
 * cost.c -- what PeerTalk's own code costs on a 68000, counted on a
 * simulated one (GameKit's tools/sim68k).  The core runs over a platform
 * that does nothing, so MacTCP's share of each operation is not in these
 * figures: only what PeerTalk adds to it.  See CMakeLists.txt here.
 *
 * A "row|" line is a row of the first table in docs/details.md and a "fig|"
 * line one of the second; run.sh writes both.  Every figure has a limit
 * about 1 % above what was measured and prints "OVER" when it passes it,
 * which run.sh fails on.
 */

#include "pt_internal.h"
#include "ask.h"
#include "../../src/platform/mactcp/pt_copy.h"

#define PAYLOAD  32             /* a game's small message */
#define GAME     40             /* and in the usual traffic of a game: */
#define GAMERS   3              /* four Macs, */
#define HZ       10             /* each a fast message this often, */
#define POLLS    60             /* and a poll a tick */
#define PEERS    PT_MAC_MAX_PEERS
#define ROUNDS   64
#define BATCH    20             /* small messages that arrive together */
#define ARENA    (512L * 1024L)

/* ------------------------------------------------------------------ */
/* The platform: it takes what it is given and keeps one of each        */
/* ------------------------------------------------------------------ */

static unsigned long g_seconds = 100;
static unsigned char g_arena[ARENA];
static size_t g_used;
static unsigned char g_datagram[600], g_frame[600], g_notice[600];
static size_t g_datagram_len, g_frame_len, g_notice_len;
static unsigned char g_wire[602];      /* a datagram as it is sent */
static const unsigned char *g_sent = g_wire;
static PT_Peer_Internal *g_reading;     /* has g_frame to hand over once */
static int g_datagrams;                 /* peers whose datagram is waiting */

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
    /* as the MacTCP backend copies it to the block it writes from */
    if (len > sizeof(g_datagram)) len = sizeof(g_datagram);
    g_sent = pt_copy_alike(g_wire, data, len);
    g_datagram_len = len;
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

    /* as the MacTCP backend does: datagrams go straight to the core */
    while (g_datagrams > 0) {
        g_datagrams--;
        pt_messaging_process_udp_data(ctx, g_datagram, g_datagram_len,
                                      ctx->peers[g_datagrams].ip_addr);
    }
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
void pt_platform_peer_clear(PT_PlatformPeer *p) { p->tcp_stream = NULL; }

/* as pt_mac_system.c sizes a 4 MB Mac */
void pt_platform_sizes(PT_Sizes *s)
{
    s->max_peers = PEERS;
    s->max_known = PT_MAC_MAX_KNOWN;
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
static unsigned char g_message[GAME];
static volatile PT_Status g_status;  /* PT_Send has to be looked at */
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

static void against(long value, long limit)
{
    Say(value > limit ? "OVER " : "limit ");
    Number((int)limit);
    Say("\n");
}

static void table_line(const char *tag, const char *what, long value,
                       long limit)
{
    Say(tag);
    Say(what);
    Say("|");
    Number((int)value);
    Say("|");
    against(value, limit);
}

static void row(const char *what, long cycles, long limit)
{
    table_line("row|", what, cycles, limit);
}

/* A time in cycles, told in microseconds of a 7.83 MHz SE (no wait states
   counted). */
static void timed(const char *what, long cycles, long limit)
{
    table_line("fig|", what, cycles * 100 / 783, limit);
}

static void held(const char *what, long bytes, long limit)
{
    Say(what);
    Number((int)bytes);
    Say("  ");
    against(bytes, limit);
}

static long us(long cycles) { return cycles * 100 / 783; }

static long once(void (*work)(void))
{
    long before = Ask(3, 0);

    work();
    return Ask(3, 0) - before;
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

/* one message to each of the eight, as a program sends to everybody */
static void send_all(size_t len)
{
    int i;

    for (i = 0; i < PT_GetPeerCount(g_ctx); i++)
        (void)PT_Send(g_ctx, PT_GetPeer(g_ctx, i), 1, g_message, len);
}

static void broadcast_fast(void)
{
    send_all(PAYLOAD);
}

static void receive_fast(void)
{
    pt_messaging_process_udp_data(g_in, g_datagram, g_datagram_len,
                                  g_in->peers[0].ip_addr);
}

static void game_send(void)
{
    send_all(GAME);
}

/* what was last sent comes in: MacTCP's buffers start even */
static void arrive(void) { memcpy(g_datagram, g_sent, g_datagram_len); }

static void game_datagrams_wait(void) { arrive(); g_datagrams = GAMERS; }

/* a keep-alive due, and a datagram of everyone's waiting */
static void the_worst_poll(void)
{
    next_interval();
    arrive();
    g_datagrams = GAMERS;
}

static void a_frame_arrives(void) { g_reading = &g_in->peers[0]; }

/* g_frame becomes `n` reliable messages of 8 bytes, end to end */
static void batch(int n, int size)
{
    int i;

    g_status = PT_Send(g_ctx, PT_GetPeer(g_ctx, 0), 2, g_message, size);
    for (i = 1; i < n; i++) {
        memcpy(g_frame + (size_t)i * g_frame_len, g_frame, g_frame_len);
    }
    g_frame_len *= (size_t)n;
}

static void leave(void) { PT_Disconnect(g_ctx, PT_GetPeer(g_ctx, 0)); }

static void shut_down(void) { PT_Shutdown(g_ctx); }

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

/* What PeerTalk takes of a second of a game, and of a fast and a reliable
   message out.  GAMERS peers are joined. */
static void game(void)
{
    long send, take, rest, alive, worst, second;

    game_send();                        /* g_datagram: theirs look the same */
    send = cost(NULL, game_send);
    take = cost(game_datagrams_wait, poll_once);
    rest = cost(NULL, poll_once);
    alive = cost(next_interval, poll_once);
    worst = cost(the_worst_poll, poll_once);
    second = HZ * send + HZ * (take - rest) + POLLS * rest +
             (alive - rest) / PT_KEEPALIVE_INTERVAL;
    say("  of it, us a broadcast to three: ", us(send));
    say("  us a poll with three messages in: ", us(take));
    say("  us an empty poll, three peers: ", us(rest));
    say("  us a poll with keep-alives due: ", us(alive));
    /* bound: this second with its loop of PT_Send, at 2.0.0 (32,022 at
       a4e2748); the one before belonged to PT_Broadcast and fell with it */
    timed("a second of a game: PeerTalk's share of it", second, 32020);
    timed("its longest poll", worst, 3317);
    timed("a fast message out, 40 bytes, to one", cost(NULL, send_fast), 325);
    timed("a reliable one out", cost(NULL, send_reliable), 628);
}

/* The calls that change who is there.  Every peer is joined. */
static void comings_and_goings(long joining)
{
    long gone;
    int i;

    timed("the longest join", joining, 1270);
    timed("`PT_Disconnect`", once(leave), 566);
    g_seconds += 3600;
    for (i = 2; i < g_in->max_peers; i++) {
        g_in->peers[i].last_seen = g_seconds;
        g_in->peers[i].last_udp = g_seconds;
        g_in->peers[i].last_tcp_activity = g_seconds;
    }
    gone = once(poll_once);
    timed("the poll that finds a peer gone silent", gone, 5271);
}

static void idle(int peers, long limit)
{
    static const char *const name[] = {
        "`PT_Poll` with nothing to do, no peers",
        "`PT_Poll` with nothing to do, one peer",
        "`PT_Poll` with nothing to do"
    };

    row(name[peers > 1 ? 2 : peers], cost(NULL, poll_once), limit);
}

void Sim_Main(int which, int steps)
{
    long joining = 0, taken;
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
    idle(0, 952);
    join(0);
    idle(1, 1079);
    for (i = 1; i < GAMERS; i++) join(i);
    game();
    for (i = GAMERS; i < PEERS; i++) {
        taken = Ask(3, 0);
        join(i);
        taken = Ask(3, 0) - taken;
        if (taken > joining) joining = taken;
    }
    idle(PEERS, 1970);
    row("`PT_Poll` that sends eight keep-alives (every 2 s when idle)",
        cost(next_interval, poll_once), 44700);
    /* g_frame: the last of those sent */
    row("`PT_Poll` with one keep-alive in", cost(a_frame_arrives, poll_once), 4190);
    row("`PT_Send`, fast, 32 bytes", cost(NULL, send_fast), 2540);
    row("`PT_Send`, reliable, 32 bytes", cost(NULL, send_reliable), 4925);
    /* a new row: its bound is this same loop run at a4e2748 and at 2.0.0.
       PT_Broadcast's row, and its bound, fell with the call */
    row("`PT_Send`, fast, 32 bytes to each of eight",
        cost(NULL, broadcast_fast), 23606);
    send_fast();
    arrive();
    row("a fast message in, 32 bytes, to the end of its callback",
        cost(NULL, receive_fast), 2145);
    send_reliable();
    row("`PT_Poll` with one reliable message of 32 bytes in",
        cost(a_frame_arrives, poll_once), 4465);
    say("peers connected: ", g_in->peer_count);
    say("bytes heard: ", g_heard);
    say("datagram bytes for 32: ", (long)g_datagram_len);
    say("stream bytes for 32: ", (long)g_frame_len);
    batch(BATCH, 8);
    row("`PT_Poll` with twenty reliable messages of 8 bytes in one read",
        cost(a_frame_arrives, poll_once), 16640);
    batch(100, 1);
    row("`PT_Poll` with a hundred reliable messages of 1 byte in one read",
        cost(a_frame_arrives, poll_once), 110000);
    held("bytes of a peer's records: ", (long)sizeof(PT_Peer_Internal), 190);
    say("bytes of the context: ", (long)sizeof(PT_Context_Internal));
    held("bytes of the peers' block, eight links: ",
         (long)(g_used - sizeof(PT_Context_Internal)), 122000);
    comings_and_goings(joining);
    /* 2442 us: a leave to each linked peer as well as the broadcast (6 here);
       1695 us and a limit of 1722 before. */
    timed("`PT_Shutdown`", once(shut_down), 2482);
    Ask(0, 0);
}
