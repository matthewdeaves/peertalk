/* The pretend network of sim.h: it is the platform layer the core runs on. */

#include "sim.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define GRAMS       512             /* far more than are ever on the way */
#define GRAM_MAX    1500
#define LINKS       256
#define PIPE_CAP    (96 * 1024)     /* a whole send queue at a goodbye */
#define WINDOW      8192            /* bytes on the way before a send waits */
#define MARKS       64
#define STRANGER    (-1)
/* where TickCount() / 60 starts again */
#define CLOCK_WRAP  71582788UL

SimFaults sim_faults;

typedef struct {
    PT_Context_Internal *ctx;
    int frozen;
    int listening;              /* TCP */
    int hearing;                /* discovery datagrams */
    int reading;                /* next_event: 1 + the next slot, 0 = idle */
} Node;

typedef struct {
    int used, to;
    unsigned short port;
    unsigned long from, at;
    size_t len;
    unsigned char data[GRAM_MAX];
} Gram;

/* One direction of a connection: bytes, and when each run of them lands. */
typedef struct {
    unsigned char *buf;         /* PIPE_CAP */
    size_t len;                 /* written, not yet read */
    struct { size_t end; unsigned long at; } mark[MARKS];
    int marks;
} Pipe;

enum { LINK_FREE, LINK_CALLING, LINK_REFUSED, LINK_UP };

typedef struct {
    int state;
    int node[2];                /* end 0 called, end 1 was called */
    int held[2];                /* that end is still open */
    unsigned long ip[2];
    unsigned long at;           /* the call lands, or the answer does */
    unsigned long fin_at[2];    /* when the close of that end is heard */
    Pipe pipe[2];               /* pipe[e] carries what end e writes */
} Link;

static Node g_nodes[SIM_NODES];
static Gram g_grams[GRAMS];
static Link g_links[LINKS];
static unsigned long g_now_ms;
static unsigned long g_clock_start;
static unsigned long g_seed;
static long g_allocations;
static int g_joining;
static int g_small_mac;

/* ------------------------------------------------------------------ */
/* Chance and time                                                     */
/* ------------------------------------------------------------------ */

unsigned sim_rand(unsigned n)
{
    g_seed = (g_seed * 1103515245UL + 12345UL) & 0xFFFFFFFFUL;
    return n ? (unsigned)((g_seed >> 8) % n) : 0;
}

void sim_advance(unsigned long ms)
{
    g_now_ms += ms;
}

unsigned long pt_platform_time(void)
{
    return (g_clock_start + g_now_ms / 1000) % CLOCK_WRAP + 1;
}

static unsigned long delay(void)
{
    unsigned long d = sim_rand(sim_faults.delay_ms + 1);

    return g_now_ms + d;
}

unsigned long sim_ip(int i)
{
    unsigned char b[4];
    unsigned long ip = 0;

    b[0] = 10;
    b[1] = 0;
    b[2] = 0;
    b[3] = (unsigned char)(i + 1);
    memcpy(&ip, b, sizeof(b));
    return ip;
}

static int node_at(unsigned long ip)
{
    int i;

    for (i = 0; i < SIM_NODES; i++) {
        if (g_nodes[i].ctx && sim_ip(i) == ip) return i;
    }
    return STRANGER;
}

static int node_of(const PT_Context_Internal *ctx)
{
    int i;

    for (i = 0; i < SIM_NODES; i++) {
        if (g_nodes[i].ctx == ctx) return i;
    }
    return g_joining;
}

/* ------------------------------------------------------------------ */
/* Datagrams                                                           */
/* ------------------------------------------------------------------ */

static void post(int to, unsigned short port, unsigned long from,
                 const void *data, size_t len, unsigned long at)
{
    static int next;
    Gram *g = &g_grams[next];

    if (len > GRAM_MAX) return;
    next = (next + 1) % GRAMS;          /* a full queue loses the oldest */
    g->used = 1;
    g->to = to;
    g->port = port;
    g->from = from;
    g->at = at;
    g->len = len;
    memcpy(g->data, data, len);
}

void sim_datagram(int to, unsigned short port, unsigned long from,
                  const void *data, size_t len)
{
    post(to, port, from, data, len, g_now_ms);
}

/* One datagram as the network treats it: lost, late or twice. */
static void carry(int to, unsigned short port, unsigned long from,
                  const void *data, size_t len)
{
    if (sim_rand(1000) < sim_faults.loss) return;
    post(to, port, from, data, len, delay());
    if (sim_rand(1000) < sim_faults.twice) {
        post(to, port, from, data, len, delay());
    }
}

static void deliver_grams(int me)
{
    const Node *n = &g_nodes[me];
    int i;

    for (i = 0; i < GRAMS; i++) {
        Gram *g = &g_grams[i];

        if (!g->used || g->to != me || g->at > g_now_ms) continue;
        g->used = 0;
        if (g->port == PT_DISCOVERY_PORT && n->hearing) {
            pt_discovery_receive(n->ctx, g->data, g->len, g->from);
        } else if (g->port == PT_UDP_MSG_PORT) {
            pt_messaging_process_udp_data(n->ctx, g->data, g->len, g->from);
        }
    }
}

/* ------------------------------------------------------------------ */
/* Connections                                                         */
/* ------------------------------------------------------------------ */

static void pipe_put(Pipe *p, const void *data, size_t len)
{
    unsigned long at = delay();

    if (sim_rand(1000) < sim_faults.slow) at += 1000 + sim_rand(5000);
    if (len > PIPE_CAP - p->len) len = PIPE_CAP - p->len;
    memcpy(p->buf + p->len, data, len);
    p->len += len;
    /* a stream keeps its order: nothing lands before what went ahead */
    if (p->marks && p->mark[p->marks - 1].at > at) {
        at = p->mark[p->marks - 1].at;
    }
    if (p->marks == MARKS) p->marks--;
    p->mark[p->marks].end = p->len;
    p->mark[p->marks].at = at;
    p->marks++;
}

/* Take up to room bytes that have landed. */
static size_t pipe_take(Pipe *p, unsigned char *to, size_t room)
{
    size_t landed = 0;
    int i, kept = 0;

    for (i = 0; i < p->marks && p->mark[i].at <= g_now_ms; i++) {
        landed = p->mark[i].end;
    }
    if (landed > room) landed = room;
    if (landed == 0) return 0;
    memcpy(to, p->buf, landed);
    memmove(p->buf, p->buf + landed, p->len - landed);
    p->len -= landed;
    for (i = 0; i < p->marks; i++) {
        if (p->mark[i].end <= landed) continue;
        p->mark[kept].end = p->mark[i].end - landed;
        p->mark[kept].at = p->mark[i].at;
        kept++;
    }
    p->marks = kept;
    return landed;
}

static void pipe_empty(Pipe *p)
{
    if (!p->buf) p->buf = (unsigned char *)malloc(PIPE_CAP);
    if (!p->buf) abort();
    p->len = 0;
    p->marks = 0;
}

static int link_new(int caller, unsigned long from, int called,
                    unsigned long to)
{
    int i;

    for (i = 0; i < LINKS; i++) {
        Link *l = &g_links[i];

        if (l->state != LINK_FREE) continue;
        l->state = LINK_CALLING;
        l->node[0] = caller;
        l->node[1] = called;
        l->ip[0] = from;
        l->ip[1] = to;
        l->held[0] = 1;
        l->held[1] = 0;
        l->at = delay();
        l->fin_at[0] = l->fin_at[1] = 0;
        pipe_empty(&l->pipe[0]);
        pipe_empty(&l->pipe[1]);
        return i;
    }
    return -1;
}

/* A handle is link * 2 + end. */
static void end_close(int fd)
{
    Link *l = &g_links[fd / 2];
    int e = fd % 2;
    const Pipe *p = &l->pipe[e];

    l->held[e] = 0;
    l->fin_at[e] = delay();
    if (p->marks && p->mark[p->marks - 1].at > l->fin_at[e]) {
        l->fin_at[e] = p->mark[p->marks - 1].at;
    }
    if (!l->held[0] && !l->held[1]) l->state = LINK_FREE;
}

/* Calls that have arrived at machine me. */
static void answer_calls(int me)
{
    const Node *n = &g_nodes[me];
    int i;

    for (i = 0; i < LINKS; i++) {
        Link *l = &g_links[i];
        PT_PlatformPeer pp;

        if (l->state != LINK_CALLING || l->node[1] != me ||
            l->at > g_now_ms) continue;
        l->at = delay();
        if (!n->listening) {
            l->state = LINK_REFUSED;
            continue;
        }
        l->state = LINK_UP;
        l->held[1] = 1;
        memset(&pp, 0, sizeof(pp));
        pp.tcp_fd = i * 2 + 1;
        if (!pt_handle_incoming_connection(n->ctx, l->ip[0], &pp) &&
            l->held[1]) {
            /* never adopted: closed at once, as the backends do */
            end_close(i * 2 + 1);
        }
    }
}

/* ------------------------------------------------------------------ */
/* The backend                                                         */
/* ------------------------------------------------------------------ */

static PT_Status sim_init(PT_Context_Internal *ctx)
{
    ctx->local_ip = sim_ip(g_joining);
    g_nodes[g_joining].listening = 1;
    return PT_OK;
}

static void sim_shutdown(PT_Context_Internal *ctx)
{
    int me = node_of(ctx);
    int i, e;

    for (i = 0; i < LINKS; i++) {
        for (e = 0; e < 2; e++) {
            if (g_links[i].state != LINK_FREE && g_links[i].node[e] == me &&
                g_links[i].held[e]) {
                end_close(i * 2 + e);
            }
        }
    }
}

static PT_Status sim_udp_broadcast(PT_Context_Internal *ctx,
                                   unsigned short port,
                                   const void *data, size_t len)
{
    int me = node_of(ctx);
    int i;

    for (i = 0; i < SIM_NODES; i++) {
        if (i != me && g_nodes[i].ctx && !g_nodes[i].frozen) {
            carry(i, port, sim_ip(me), data, len);
        }
    }
    return PT_OK;
}

static PT_Status sim_udp_send(PT_Context_Internal *ctx,
                              const PT_Peer_Internal *peer,
                              unsigned short port,
                              const void *data, size_t len)
{
    int to = node_at(peer->ip_addr);

    if (to != STRANGER && !g_nodes[to].frozen) {
        carry(to, port, sim_ip(node_of(ctx)), data, len);
    }
    return PT_OK;
}

static PT_Status sim_udp_listen(PT_Context_Internal *ctx, unsigned short port)
{
    if (port == PT_DISCOVERY_PORT) g_nodes[node_of(ctx)].hearing = 1;
    return PT_OK;
}

static PT_Status sim_tcp_listen(PT_Context_Internal *ctx)
{
    g_nodes[node_of(ctx)].listening = 1;
    return PT_OK;
}

static PT_Status sim_tcp_connect(PT_Context_Internal *ctx,
                                 PT_Peer_Internal *peer)
{
    int me = node_of(ctx);
    int l = link_new(me, sim_ip(me), node_at(peer->ip_addr), peer->ip_addr);

    if (l < 0) return PT_ERR_NO_ROOM;
    peer->platform_peer.tcp_fd = l * 2;
    return PT_OK;
}

static long sim_tcp_send(PT_Context_Internal *ctx, PT_Peer_Internal *peer,
                         const void *data, size_t len)
{
    int fd = peer->platform_peer.tcp_fd;
    Link *l;
    int e;
    size_t room;

    (void)ctx;
    if (fd < 0) return -1;
    l = &g_links[fd / 2];
    e = fd % 2;
    if (l->state == LINK_UP && !l->held[1 - e] &&
        l->fin_at[1 - e] <= g_now_ms) return -1;
    if (l->node[1 - e] == STRANGER) return (long)len;   /* read and dropped */
    room = l->pipe[e].len < WINDOW ? WINDOW - l->pipe[e].len : 0;
    if (len > room) len = room;
    if (len && sim_rand(4) == 0) len = 1 + sim_rand((unsigned)len);
    if (len) pipe_put(&l->pipe[e], data, len);
    return (long)len;
}

static void sim_tcp_disconnect(PT_Context_Internal *ctx,
                               PT_Peer_Internal *peer)
{
    int fd = peer->platform_peer.tcp_fd;

    (void)ctx;
    if (fd < 0) return;
    if (g_links[fd / 2].state == LINK_UP) {
        /* a close in order: what is queued still goes, ahead of the end */
        PT_Parting parting;
        const unsigned char *run;
        size_t n;

        pt_parting_begin(&parting, peer);
        while ((n = pt_parting_next(&parting, &run)) > 0) {
            pipe_put(&g_links[fd / 2].pipe[fd % 2], run, n);
            pt_parting_took(&parting, n);
        }
        pt_parting_release(&parting);
    }
    end_close(fd);
    peer->platform_peer.tcp_fd = -1;
}

static long sim_tcp_read(PT_Context_Internal *ctx, PT_Peer_Internal *peer)
{
    int fd = peer->platform_peer.tcp_fd;
    Link *l;
    int other;
    size_t n;

    (void)ctx;
    if (fd < 0) return 0;
    l = &g_links[fd / 2];
    other = 1 - fd % 2;
    n = pipe_take(&l->pipe[other], peer->tcp_recv_buf + peer->tcp_recv_len,
                  peer->tcp_recv_size - peer->tcp_recv_len);
    peer->tcp_recv_len += n;
    if (n) return (long)n;
    if (l->state == LINK_UP && !l->held[other] &&
        l->fin_at[other] <= g_now_ms && l->pipe[other].len == 0) return -1;
    return 0;
}

static void sim_cleanup_streams(PT_Context_Internal *ctx)
{
    (void)ctx;
}

/* 1 if this peer has news for the core. */
static int peer_event(PT_Context_Internal *ctx, PT_Peer_Internal *p,
                      PT_Event *out)
{
    const Link *l;
    long n;

    if (!p->in_use || p->platform_peer.tcp_fd < 0) return 0;
    l = &g_links[p->platform_peer.tcp_fd / 2];
    out->peer = p;
    if (p->state == PT_PEER_CONNECTED) {
        n = sim_tcp_read(ctx, p);
        out->type = n < 0 ? PT_EVT_CLOSED : PT_EVT_DATA;
        return n != 0;
    }
    if (p->dial != PT_DIAL_PENDING || l->at > g_now_ms ||
        l->state == LINK_CALLING) return 0;
    out->type = PT_EVT_CONNECTED;
    out->ok = l->state == LINK_UP;
    return 1;
}

static int sim_next_event(PT_Context_Internal *ctx, PT_Event *out)
{
    int me = node_of(ctx);
    Node *n = &g_nodes[me];

    if (n->reading == 0) {
        deliver_grams(me);
        answer_calls(me);
        n->reading = 1;
    }
    while (n->reading <= ctx->max_peers) {
        if (peer_event(ctx, &ctx->peers[n->reading++ - 1], out)) return 1;
    }
    n->reading = 0;
    return 0;
}

/* the pretend network takes a close at once */
int PT_IsClosing(const PT_Context *ctx)
{
    (void)ctx;
    return 0;
}

static PT_PlatformOps g_ops = {
    sim_init, sim_shutdown, sim_udp_broadcast, sim_udp_send, sim_udp_listen,
    sim_tcp_listen, sim_tcp_connect, sim_tcp_send, sim_tcp_disconnect,
    sim_tcp_read, sim_cleanup_streams, sim_next_event
};

PT_PlatformOps *posix_get_ops(void)
{
    return &g_ops;
}

void pt_platform_prepare(void) {}
void pt_platform_log_info(void) {}

void pt_platform_peer_clear(PT_PlatformPeer *p)
{
    p->tcp_fd = -1;
}

void pt_platform_sizes(PT_Sizes *s)
{
    if (!g_small_mac) return;
    s->max_peers = PT_MAC_MAX_PEERS;
    s->max_known = PT_MAC_MAX_KNOWN;
    s->tcp_recv = 4100;
    s->tcp_send = 1024;
    s->backlog = 4096;
}

void *pt_sys_alloc(size_t n)
{
    void *p = malloc(n);

    /* what the library may count on no more than on a Mac's */
    if (p) {
        memset(p, 0xA5, n);
        g_allocations++;
    }
    return p;
}

void pt_sys_free(void *p)
{
    if (p) g_allocations--;
    free(p);
}

/* ------------------------------------------------------------------ */
/* The test's side                                                     */
/* ------------------------------------------------------------------ */

void sim_reset(unsigned long seed, unsigned long before_wrap)
{
    int i;

    for (i = 0; i < SIM_NODES; i++) sim_leave(i);
    for (i = 0; i < GRAMS; i++) g_grams[i].used = 0;
    for (i = 0; i < LINKS; i++) g_links[i].state = LINK_FREE;
    memset(&sim_faults, 0, sizeof(sim_faults));
    g_seed = seed;
    g_now_ms = 0;
    g_clock_start = CLOCK_WRAP - before_wrap;
}

PT_Context_Internal *sim_join(int i, int small_mac)
{
    PT_Context *ctx = NULL;
    char name[16];

    sprintf(name, "m%d", i);
    g_joining = i;
    g_small_mac = small_mac;
    memset(&g_nodes[i], 0, sizeof(g_nodes[i]));
    if (PT_Init(&ctx, name) != PT_OK) abort();
    g_nodes[i].ctx = (PT_Context_Internal *)ctx;
    return g_nodes[i].ctx;
}

void sim_leave(int i)
{
    int j;

    if (!g_nodes[i].ctx) return;
    g_joining = i;
    PT_Shutdown((PT_Context *)g_nodes[i].ctx);
    g_nodes[i].ctx = NULL;
    /* what was on its way to its message port finds nobody */
    for (j = 0; j < GRAMS; j++) {
        if (g_grams[j].to == i) g_grams[j].used = 0;
    }
    /* calls still on their way to it are refused */
    for (j = 0; j < LINKS; j++) {
        if (g_links[j].state == LINK_CALLING && g_links[j].node[1] == i) {
            g_links[j].state = LINK_REFUSED;
        }
    }
}

PT_Context_Internal *sim_node(int i)
{
    return g_nodes[i].ctx;
}

void sim_freeze(int i, int frozen)
{
    g_nodes[i].frozen = frozen;
}

void sim_poll(int i)
{
    if (g_nodes[i].ctx && !g_nodes[i].frozen) {
        PT_Poll((PT_Context *)g_nodes[i].ctx);
    }
}

/* 1 if some peer of the machine holds handle fd. */
static int known(const PT_Context_Internal *ctx, int fd)
{
    int i;

    for (i = 0; i < ctx->max_peers; i++) {
        if (ctx->peers[i].in_use &&
            ctx->peers[i].platform_peer.tcp_fd == fd) return 1;
    }
    return 0;
}

int sim_stray_links(void)
{
    int i, strays = 0;

    for (i = 0; i < LINKS * 2; i++) {
        const Link *l = &g_links[i / 2];
        int e = i % 2;

        if (l->state == LINK_FREE || !l->held[e] ||
            l->node[e] == STRANGER) continue;
        if (!g_nodes[l->node[e]].ctx ||
            !known(g_nodes[l->node[e]].ctx, i)) strays++;
    }
    return strays;
}

long sim_allocations(void)
{
    return g_allocations;
}

/* A stranger's handle is link * 2 + its end. */
int sim_call(unsigned long from, int to)
{
    int l = link_new(STRANGER, from, to, sim_ip(to));

    if (l < 0) return -1;
    g_links[l].at = g_now_ms;
    return l * 2;
}

int sim_answer(unsigned long at)
{
    int i;

    for (i = 0; i < LINKS; i++) {
        Link *l = &g_links[i];

        if (l->state == LINK_CALLING && l->node[1] == STRANGER &&
            l->ip[1] == at && l->held[0]) {
            l->state = LINK_UP;
            l->held[1] = 1;
            l->at = g_now_ms;
            return i * 2 + 1;
        }
    }
    return -1;
}

/* A call that is over may have had its slot taken by another. */
static int still_ours(int call)
{
    const Link *l = &g_links[call < 0 ? 0 : call / 2];

    return call >= 0 && l->state != LINK_FREE &&
           l->node[call % 2] == STRANGER && l->held[call % 2];
}

void sim_feed(int call, const void *data, size_t len)
{
    if (still_ours(call)) {
        pipe_put(&g_links[call / 2].pipe[call % 2], data, len);
    }
}

void sim_hang_up(int call)
{
    if (still_ours(call)) end_close(call);
}
