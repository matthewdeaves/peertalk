/*
 * Soak: eight machines on the pretend network of sim.c for hours of its
 * time, with lost, late, doubled and held-up traffic, machines that leave,
 * come back or stop polling, and the clock wrapping on the way.
 *
 *   test_soak [minutes [seed]]
 *
 * It fails if a reliable message arrives out of order, twice or damaged,
 * goes missing on a link that never broke, if a link or memory is left
 * behind, if a link stays half open, if a machine is reported found twice
 * with no loss between, or if the eight do not all find each other again
 * once the network behaves, a cut link coming back by itself. At the end every machine polls only
 * once in five seconds: no link may go.
 */

#include "sim.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define RELIABLE_MSG 1
#define FAST_MSG     2
#define STEP_MS      50
#define HALF_OPEN_S  45     /* longest one side may think it is connected */

static struct {
    unsigned long sent[SIM_NODES][SIM_NODES];       /* [from][to] */
    unsigned long got[SIM_NODES][SIM_NODES];        /* [to][from] */
    int broke[SIM_NODES][SIM_NODES];    /* a gap is allowed: [to][from] */
    int half_open[SIM_NODES][SIM_NODES];
    int away[SIM_NODES];                /* seconds until it comes back */
    int frozen[SIM_NODES];              /* ... until it polls again */
    int awake[SIM_NODES];               /* seconds polling without a break */
    int found[SIM_NODES][SIM_NODES];    /* reported, not yet lost: [by][of] */
    long delivered, fast, drops, joins;
    int failed;
} g;

static const int g_id[SIM_NODES] = { 0, 1, 2, 3, 4, 5, 6, 7 };
static unsigned long g_seed = 1;
static unsigned long g_second;

static void fail(const char *what, int a, int b)
{
    if (g.failed++ < 10) {
        printf("FAIL at %lu s (seed %lu): %s (machines %d, %d)\n",
               g_second, g_seed, what, a, b);
    }
}

static int machine_of(const PT_Peer *peer)
{
    const PT_Peer_Internal *p = (const PT_Peer_Internal *)peer;
    int i;

    for (i = 0; i < SIM_NODES; i++) {
        if (sim_ip(i) == p->ip_addr) return i;
    }
    return 0;
}

static void link_broke(int a, int b)
{
    g.broke[a][b] = 1;
    g.broke[b][a] = 1;
}

/* A message: who sent it, its number to this receiver, then a pattern. */
static void fill(unsigned char *m, size_t len, int from, unsigned long seq)
{
    size_t i;

    m[0] = (unsigned char)from;
    m[1] = (unsigned char)(seq >> 24);
    m[2] = (unsigned char)(seq >> 16);
    m[3] = (unsigned char)(seq >> 8);
    m[4] = (unsigned char)seq;
    for (i = 5; i < len; i++) m[i] = (unsigned char)(seq + i);
}

static unsigned long check_message(const unsigned char *m, size_t len,
                                   int me, int from)
{
    unsigned long seq;
    size_t i;

    if (len < 5 || m[0] != from) {
        fail("a message from the wrong machine", me, from);
        return 0;
    }
    seq = ((unsigned long)m[1] << 24) | ((unsigned long)m[2] << 16) |
          ((unsigned long)m[3] << 8) | m[4];
    for (i = 5; i < len; i++) {
        if (m[i] != (unsigned char)(seq + i)) {
            fail("a damaged message", me, from);
            break;
        }
    }
    return seq;
}

static void on_reliable(PT_Peer *peer, unsigned char type, const void *data,
                        size_t len, void *user)
{
    int me = *(const int *)user;
    int from = machine_of(peer);
    unsigned long seq = check_message((const unsigned char *)data, len, me,
                                      from);

    (void)type;
    if (seq <= g.got[me][from]) {
        fail("a reliable message again or out of order", me, from);
    } else if (seq != g.got[me][from] + 1 && !g.broke[me][from]) {
        fail("a reliable message lost on a link that held", me, from);
    }
    g.got[me][from] = seq;
    g.broke[me][from] = 0;
    g.delivered++;
}

static void on_fast(PT_Peer *peer, unsigned char type, const void *data,
                    size_t len, void *user)
{
    (void)type;
    check_message((const unsigned char *)data, len, *(const int *)user,
                  machine_of(peer));
    g.fast++;
}

static void on_disconnected(PT_Peer *peer, PT_DisconnectReason why,
                            void *user)
{
    (void)why;
    link_broke(*(const int *)user, machine_of(peer));
    g.drops++;
}

/* "found" once when a machine appears, "lost" once when it is gone, and
   nothing in between, whatever becomes of the link. */
static void on_found(PT_Peer *peer, void *user)
{
    int me = *(const int *)user;
    int of = machine_of(peer);

    if (g.found[me][of]++) fail("found again and not lost between", me, of);
}

static void on_lost(PT_Peer *peer, void *user)
{
    int me = *(const int *)user;
    int of = machine_of(peer);

    if (g.found[me][of]-- != 1) fail("lost and not found", me, of);
}

static void join(int i)
{
    PT_Context *ctx = (PT_Context *)sim_join(i, i >= SIM_NODES - 2);
    void *me = (void *)&g_id[i];
    int j;

    PT_OnMessage(ctx, RELIABLE_MSG, on_reliable, me);
    PT_OnMessage(ctx, FAST_MSG, on_fast, me);
    PT_OnDisconnected(ctx, on_disconnected, me);
    PT_OnPeerDiscovered(ctx, on_found, me);
    PT_OnPeerLost(ctx, on_lost, me);
    PT_RegisterMessage(ctx, FAST_MSG, PT_FAST);
    PT_EnableAutoMesh(ctx, 1);
    if (PT_StartDiscovery(ctx) != PT_OK) fail("discovery did not start", i, i);
    memset(g.found[i], 0, sizeof(g.found[i]));
    for (j = 0; j < SIM_NODES; j++) link_broke(i, j);
    g.awake[i] = 0;
    g.joins++;
}

static void leave(int i)
{
    int j;

    for (j = 0; j < SIM_NODES; j++) link_broke(i, j);
    sim_leave(i);
}

/* One message from machine i to one of its peers, if it has any. */
static void send_something(int i)
{
    static unsigned char m[PT_MAX_MESSAGE_SIZE];
    PT_Context_Internal *ctx = sim_node(i);
    PT_Peer_Internal *p;
    int to;
    size_t len;

    if (!ctx || g.frozen[i]) return;
    p = &ctx->peers[sim_rand((unsigned)ctx->max_peers)];
    /* connected as the program sees it: a link not yet heard is not */
    if (!p->in_use ||
        PT_GetPeerState((const PT_Peer *)p) != PT_PEER_CONNECTED) return;
    to = machine_of((const PT_Peer *)p);
    if (sim_rand(3) == 0) {
        len = 5 + sim_rand(PT_MAX_FAST_SIZE - 5);
        fill(m, len, i, sim_rand(1000));
        /* a fast message may be lost, but a link that is up takes it */
        if (PT_Send((PT_Context *)ctx, (PT_Peer *)p, FAST_MSG, m, len) ==
            PT_ERR_NOT_CONNECTED) {
            fail("a connected peer refused a message", i, to);
        }
        return;
    }
    len = 5 + sim_rand(sim_rand(8) ? 100 : PT_MAX_MESSAGE_SIZE - 4);
    fill(m, len, i, g.sent[i][to] + 1);
    if (PT_Send((PT_Context *)ctx, (PT_Peer *)p, RELIABLE_MSG, m, len) ==
        PT_OK) {
        g.sent[i][to]++;
    }
}

/* What befalls the machines, once a second. */
static void mishaps(void)
{
    int i;

    if (g_second % 60 == 0) {
        sim_faults.loss = sim_rand(200);
        sim_faults.twice = sim_rand(100);
        sim_faults.delay_ms = sim_rand(200);
        sim_faults.slow = sim_rand(3) ? 0 : sim_rand(30);
    }
    for (i = 0; i < SIM_NODES; i++) {
        if (g.away[i] && --g.away[i] == 0) join(i);
        if (g.frozen[i] && --g.frozen[i] == 0) sim_freeze(i, 0);
        g.awake[i] = g.frozen[i] ? 0 : g.awake[i] + 1;
        if (!sim_node(i) || g.frozen[i]) continue;
        if (sim_rand(400) == 0) {
            leave(i);
            g.away[i] = 1 + (int)sim_rand(40);
        } else if (sim_rand(200) == 0) {
            g.frozen[i] = 1 + (int)sim_rand(30);
            sim_freeze(i, 1);
        } else if (sim_rand(300) == 0) {
            PT_DisconnectAll((PT_Context *)sim_node(i));
        } else if (sim_rand(60) == 0) {
            /* ends the holds that a disconnect leaves */
            PT_EnableAutoMesh((PT_Context *)sim_node(i), 1);
        }
    }
}

static PT_Peer_Internal *peer_for(int a, int b)
{
    PT_Context_Internal *ctx = sim_node(a);

    return ctx ? pt_find_peer_by_ip(ctx, sim_ip(b)) : NULL;
}

static int connected(int a, int b)
{
    const PT_Peer_Internal *p = peer_for(a, b);

    return p && p->state == PT_PEER_CONNECTED;
}

/* No dial outlives its time, no link stays half open. */
static void check_pair(int a, int b)
{
    const PT_Peer_Internal *p = peer_for(a, b);
    unsigned long now = pt_platform_time();
    int half;

    if (p && g.awake[a] > 20 && p->dial == PT_DIAL_PENDING &&
        PT_ELAPSED(now, p->connect_start) > PT_CONNECT_TIMEOUT + 3) {
        fail("a dial that never ends", a, b);
    }
    half = connected(a, b) && !connected(b, a) && g.awake[a] > 1;
    g.half_open[a][b] = half ? g.half_open[a][b] + 1 : 0;
    if (g.half_open[a][b] == HALF_OPEN_S) fail("a half open link", a, b);
}

static void check_machine(int a)
{
    const PT_Context_Internal *ctx = sim_node(a);
    int i, used = 0;

    if (!ctx) return;
    for (i = 0; i < ctx->max_peers; i++) used += ctx->peers[i].in_use;
    if (used != ctx->peer_count) fail("the peer count is wrong", a, used);
    for (i = 0; i < SIM_NODES; i++) {
        if (i != a) check_pair(a, i);
    }
}

static void run(unsigned long seconds, int with_mishaps)
{
    unsigned long end = g_second + seconds;
    int i, step;

    for (; g_second < end && !g.failed; g_second++) {
        if (with_mishaps) mishaps();
        for (step = 0; step < 1000 / STEP_MS; step++) {
            if (with_mishaps) send_something((int)sim_rand(SIM_NODES));
            for (i = 0; i < SIM_NODES; i++) sim_poll(i);
            sim_advance(STEP_MS);
        }
        for (i = 0; i < SIM_NODES; i++) check_machine(i);
        if (sim_stray_links()) fail("a link no peer knows of", -1, -1);
    }
}

/* No more faults, and every machine there and polling. */
static void calm(void)
{
    int i;

    memset(&sim_faults, 0, sizeof(sim_faults));
    for (i = 0; i < SIM_NODES; i++) {
        if (g.frozen[i]) sim_freeze(i, 0);
        g.frozen[i] = 0;
        g.away[i] = 0;
        if (!sim_node(i)) join(i);
        PT_EnableAutoMesh((PT_Context *)sim_node(i), 1);
    }
}

/* The clock wraps 30 s from here.  A minute after that every pair is linked
   again, though one machine stops long enough to lose all its links. */
static void across_the_wrap(void)
{
    int a, b;

    calm();
    run(35, 0);
    sim_freeze(0, 1);
    g.awake[0] = 0;
    run(25, 0);
    sim_freeze(0, 0);
    run(30, 0);
    for (a = 0; a < SIM_NODES; a++) {
        for (b = 0; b < SIM_NODES; b++) {
            if (a != b && !connected(a, b)) {
                fail("not linked again a minute after the wrap", a, b);
            }
        }
    }
}

/* The network behaves again: everybody must find everybody. */
static void settle(void)
{
    static unsigned char m[8];
    int i, j;

    calm();
    run(90, 0);
    for (i = 0; i < SIM_NODES * SIM_NODES; i++) {
        int a = i / SIM_NODES;
        int b = i % SIM_NODES;

        if (a == b) continue;
        if (!connected(a, b)) {
            fail("not connected after the network recovered", a, b);
            continue;
        }
        fill(m, sizeof(m), a, ++g.sent[a][b]);
        if (PT_Send((PT_Context *)sim_node(a), (PT_Peer *)peer_for(a, b),
                    RELIABLE_MSG, m, sizeof(m)) != PT_OK) {
            fail("the last message was not taken", a, b);
        }
    }
    run(5, 0);
    for (i = 0; i < SIM_NODES; i++) {
        for (j = 0; j < SIM_NODES; j++) {
            if (i != j && g.got[j][i] != g.sent[i][j]) {
                fail("the last message did not arrive", j, i);
            }
        }
    }
}

/* Every link of one machine fails while all stay up: auto-mesh brings each
   back with nothing said by discovery (on_found fails the run if it is). */
static void cut_comes_back(void)
{
    PT_Context_Internal *ctx = sim_node(0);
    int i;

    for (i = 0; i < ctx->max_peers; i++) {
        pt_handle_peer_disconnect(ctx, &ctx->peers[i], PT_DISCONNECT_ERROR);
    }
    for (i = 1; i < SIM_NODES; i++) {
        if (connected(0, i)) fail("not cut", 0, i);
    }
    run(15, 0);
    for (i = 1; i < SIM_NODES; i++) {
        if (!connected(0, i) || !connected(i, 0)) {
            fail("a cut link did not come back", 0, i);
        }
    }
}

/* A program may stay away from PT_Poll this long, the figure README gives. */
#define NAP_MS 5000

/* Every machine polls only once in NAP_MS, each at its own moment: no link
   goes, and everything sent arrives. */
static void naps(void)
{
    long lost = g.drops;
    unsigned long t;
    int i, j;

    for (t = 0; t < 90000 && !g.failed; t += STEP_MS) {
        for (i = 0; i < SIM_NODES; i++) {
            if ((t + (unsigned long)i * 600) % NAP_MS != 0) continue;
            sim_poll(i);
            send_something(i);
        }
        sim_advance(STEP_MS);
    }
    g_second += 90;
    if (g.drops != lost) fail("a link went while everybody napped", -1, -1);
    run(10, 0);
    for (i = 0; i < SIM_NODES; i++) {
        for (j = 0; j < SIM_NODES; j++) {
            if (i != j && g.got[j][i] != g.sent[i][j]) {
                fail("a message sent between naps did not arrive", j, i);
            }
        }
    }
}

int main(int argc, char **argv)
{
    unsigned long minutes = argc > 1 ? strtoul(argv[1], NULL, 10) : 30;
    int i;

    if (argc > 2) g_seed = strtoul(argv[2], NULL, 10);
    /* the classic clock wraps half way through */
    sim_reset(g_seed, minutes * 30);
    for (i = 0; i < SIM_NODES; i++) join(i);

    run(minutes * 30 - 30, 1);
    if (!g.failed) across_the_wrap();
    run((minutes * 60) - g_second, 1);
    if (!g.failed) settle();
    if (!g.failed) cut_comes_back();
    if (!g.failed) naps();

    for (i = 0; i < SIM_NODES; i++) sim_leave(i);
    if (sim_stray_links()) fail("a link left open at the end", -1, -1);
    if (sim_allocations()) fail("memory not given back", -1, -1);
    printf("soak seed %lu: %lu simulated minutes, %ld reliable and %ld fast "
           "messages, %ld links lost, %ld starts, %d failures\n",
           g_seed, minutes, g.delivered, g.fast, g.drops, g.joins,
           g.failed);
    return g.failed ? 1 : 0;
}
