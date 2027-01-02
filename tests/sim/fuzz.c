/*
 * Fuzz: every byte a stranger can send, against one machine of the pretend
 * network. Run it with the sanitizers, which are what notice a fault.
 *
 * An input is a list of steps, each one byte of what to do, one of who, two
 * of length (low first) and then that many bytes:
 *
 *   0 an announcement            4 hang up
 *   1 a datagram of messages     5 answer a dial to this stranger
 *   2 call over TCP              6 let time pass (length x 10 ms)
 *   3 bytes on that call         7 the application does something
 *
 * Who: the low two bits pick the stranger; bit 7 of the first step's who
 * makes the machine as small as a 4 MB Mac.
 *
 *   test_fuzz [-n CASES] [-s SEED] [-k FILE] [case files ...]
 *
 * replays the files, then makes up CASES inputs of its own.  -k writes each
 * made-up case to FILE before running it, so a crash leaves it behind: keep
 * it in tests/sim/corpus.  With PT_LIBFUZZER (cmake -DPT_FUZZ=ON, clang)
 * libFuzzer drives instead.
 */

#include "sim.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define STRANGERS 4
#define STEP_HEAD 4
#define CASE_MAX  65536

enum { ANNOUNCE, DATAGRAM, CALL, BYTES, HANG_UP, ANSWER, WAIT, APP, OPS };

static int g_calls[STRANGERS];
static unsigned long g_read;        /* so that callbacks read what they get */
static unsigned long g_fast;        /* made-up datagrams delivered */

int LLVMFuzzerTestOneInput(const unsigned char *data, size_t size);

static void broken(const char *what)
{
    printf("FAIL: %s\n", what);
    abort();
}

/* Any status is an answer to a made-up call, if it is one of PeerTalk's. */
static void answered(PT_Status status)
{
    if (!PT_ErrorString(status)[0]) broken("a status with no name");
}

static unsigned long stranger(int who)
{
    return sim_ip(20 + who);
}

static void on_message(PT_Peer *peer, unsigned char type, const void *data,
                       size_t len, void *user)
{
    const unsigned char *p = (const unsigned char *)data;
    size_t i;

    (void)peer;
    (void)type;
    (void)user;
    for (i = 0; i < len; i++) g_read += p[i];
    /* datagram() counts its payload up; a frame's is random */
    if (len > 3 && p[0] == 0 && p[1] == 1 && p[2] == 2 && p[3] == 3) g_fast++;
}

static void on_peer(PT_Peer *peer, void *user)
{
    (void)user;
    g_read += (unsigned long)strlen(PT_GetPeerName(peer));
}

static void application(PT_Context_Internal *ctx, const unsigned char *d,
                        size_t len)
{
    PT_Context *pub = (PT_Context *)ctx;
    PT_Peer *peer;
    int what = len ? d[0] % 5 : 0;

    peer = (PT_Peer *)&ctx->peers[(len > 1 ? d[1] : 0) % ctx->max_peers];
    if (!((PT_Peer_Internal *)peer)->in_use) peer = NULL;
    if (what == 0) PT_DisconnectAll(pub);
    if (what == 1 && peer) answered(PT_Send(pub, peer, 1, d, len));
    if (what == 2 && peer) answered(PT_Connect(pub, peer));
    if (what == 3 && peer) PT_Disconnect(pub, peer);
    if (what == 4) PT_EnableAutoMesh(pub, len > 1 && (d[1] & 1));
}

static void step(PT_Context_Internal *ctx, int op, int who,
                 const unsigned char *d, size_t len)
{
    unsigned long ip = stranger(who);
    int h;

    switch (op) {
    case ANNOUNCE: sim_datagram(0, PT_DISCOVERY_PORT, ip, d, len); break;
    case DATAGRAM: sim_datagram(0, PT_UDP_MSG_PORT, ip, d, len); break;
    case CALL:
        sim_hang_up(g_calls[who]);
        g_calls[who] = sim_call(ip, 0);
        break;
    case BYTES: sim_feed(g_calls[who], d, len); break;
    case HANG_UP: sim_hang_up(g_calls[who]); break;
    case ANSWER:
        h = sim_answer(ip);
        if (h >= 0) g_calls[who] = h;
        break;
    case WAIT: sim_advance((unsigned long)len * 10); break;
    default: application(ctx, d, len); break;
    }
}

/* What must hold whatever was sent. */
static void check(const PT_Context_Internal *ctx)
{
    int i, used = 0;

    for (i = 0; i < ctx->max_peers; i++) {
        const PT_Peer_Internal *p = &ctx->peers[i];

        if (!p->in_use) continue;
        used++;
        if (!memchr(p->name, '\0', sizeof(p->name))) broken("a name");
        if (p->tcp_recv_len > p->tcp_recv_size) broken("receive buffer");
        if (p->txq_len > p->txq_size) broken("send queue");
    }
    if (used != ctx->peer_count) broken("the peer count");
    if (sim_stray_links()) broken("a link no peer knows of");
}

int LLVMFuzzerTestOneInput(const unsigned char *data, size_t size)
{
    PT_Context_Internal *ctx;
    PT_Context *pub;
    size_t at = 0;
    int i;

    sim_reset(1, 100);
    ctx = sim_join(0, size > 1 && (data[1] & 0x80));
    pub = (PT_Context *)ctx;
    for (i = 0; i < 256; i++) {
        PT_OnMessage(pub, (unsigned char)i, on_message, NULL);
    }
    PT_OnPeerDiscovered(pub, on_peer, NULL);
    PT_OnPeerLost(pub, on_peer, NULL);
    PT_OnConnected(pub, on_peer, NULL);
    PT_EnableAutoMesh(pub, 1);
    if (PT_StartDiscovery(pub) != PT_OK) broken("discovery did not start");
    for (i = 0; i < STRANGERS; i++) g_calls[i] = -1;

    while (size - at >= STEP_HEAD) {
        size_t len = data[at + 2] | ((size_t)data[at + 3] << 8);
        int op = data[at] % OPS;
        int who = data[at + 1] % STRANGERS;

        at += STEP_HEAD;
        if (len > size - at && op != WAIT) len = size - at;
        step(ctx, op, who, data + at, len);
        if (op != WAIT) at += len;
        sim_advance(1);
        sim_poll(0);
        check(ctx);
    }
    sim_leave(0);
    if (sim_allocations()) broken("memory not given back");
    return 0;
}

#ifndef PT_LIBFUZZER

/* ------------------------------------------------------------------ */
/* Cases of our own making                                             */
/* ------------------------------------------------------------------ */

static unsigned char g_case[CASE_MAX];
static size_t g_case_len;

/* An announcement that would be taken, to be spoiled a little. */
static size_t announcement(unsigned char *d)
{
    static const unsigned char head[] = { 'P', 'T', 'L', 'K' };
    size_t n = sizeof(head);
    size_t name = 1 + sim_rand(PT_NAME_MAX);

    memcpy(d, head, sizeof(head));
    d[n++] = PT_WIRE_VERSION;
    d[n++] = (unsigned char)(sim_rand(5) ? PT_DISCOVERY_FLAG_ANNOUNCE
                                         : sim_rand(256));
    d[n++] = (unsigned char)sim_rand(4);     /* the run number */
    memset(d + n, 'a' + (int)sim_rand(26), name);
    n += name;
    d[n++] = '\0';
    return n;
}

/* One TCP frame whose header is nearly right. */
static size_t frame(unsigned char *d)
{
    size_t len = sim_rand(8) ? sim_rand(64) : sim_rand(4200);
    int chunk = sim_rand(3) == 0;
    size_t n = chunk ? PT_TCP_CHUNK_HEADER : PT_TCP_HEADER_SIZE;
    unsigned total = sim_rand(6);
    unsigned seq = sim_rand(total + 1);
    size_t i;

    d[0] = (unsigned char)(len >> 8);
    d[1] = (unsigned char)len;
    d[2] = (unsigned char)(sim_rand(4) ? sim_rand(3) : 253 + sim_rand(3));
    d[3] = (unsigned char)(chunk ? PT_CHUNK_FLAG : sim_rand(8) == 0);
    if (chunk) {
        d[4] = (unsigned char)(sim_rand(20) == 0);
        d[5] = (unsigned char)seq;
        d[6] = (unsigned char)(sim_rand(20) == 0);
        d[7] = (unsigned char)total;
    }
    for (i = 0; i < len; i++) d[n + i] = (unsigned char)sim_rand(256);
    return n + len;
}

/* A datagram of one fast message, nearly right. */
static size_t datagram(unsigned char *d)
{
    size_t len = sim_rand(40);
    size_t i;

    /* [length, two bytes][type][payload] */
    d[0] = (unsigned char)(sim_rand(8) ? 0 : sim_rand(3));
    d[1] = (unsigned char)(sim_rand(8) ? len : sim_rand(256));
    d[2] = (unsigned char)sim_rand(8);
    for (i = 0; i < len; i++) d[PT_UDP_HEADER_SIZE + i] = (unsigned char)i;
    return PT_UDP_HEADER_SIZE + len;
}

static void add_step(int op, int who, const unsigned char *d, size_t len)
{
    size_t body = op == WAIT ? 0 : len;

    if (g_case_len + STEP_HEAD + body > sizeof(g_case)) return;
    g_case[g_case_len] = (unsigned char)op;
    g_case[g_case_len + 1] = (unsigned char)who;
    g_case[g_case_len + 2] = (unsigned char)len;
    g_case[g_case_len + 3] = (unsigned char)(len >> 8);
    memcpy(g_case + g_case_len + STEP_HEAD, d, body);
    g_case_len += STEP_HEAD + body;
}

/* A stretch of a byte stream: whole frames, then cut anywhere. */
static void add_stream(int who)
{
    static unsigned char s[9000];
    size_t n = frame(s);
    size_t at = 0;

    if (sim_rand(2)) n += frame(s + n);
    while (sim_rand(8) == 0) s[sim_rand((unsigned)n)] ^= 1 << sim_rand(8);
    while (at < n) {
        size_t cut = sim_rand(3) ? n - at : 1 + sim_rand((unsigned)(n - at));

        add_step(BYTES, who, s + at, cut);
        at += cut;
    }
}

static void add_made_up_step(void)
{
    static unsigned char d[1500];
    int who = (int)sim_rand(STRANGERS);
    size_t n;

    switch (sim_rand(12)) {
    case 0:
        n = announcement(d);
        while (sim_rand(4) == 0) d[sim_rand((unsigned)n)] ^= 1 << sim_rand(8);
        add_step(ANNOUNCE, who, d, sim_rand(8) ? n : sim_rand((unsigned)n));
        break;
    case 1:
        n = datagram(d);
        while (sim_rand(4) == 0) d[sim_rand((unsigned)n)] ^= 1 << sim_rand(8);
        add_step(DATAGRAM, who, d, sim_rand(8) ? n : sim_rand((unsigned)n));
        break;
    case 2: add_step(CALL, who, d, 0); break;
    case 3: add_step(HANG_UP, who, d, 0); break;
    case 4: add_step(ANSWER, who, d, 0); break;
    case 5:
        add_step(WAIT, who, d, sim_rand(8) ? sim_rand(100) : sim_rand(3000));
        break;
    case 6:
        d[0] = (unsigned char)sim_rand(256);
        d[1] = (unsigned char)sim_rand(8);
        add_step(APP, who, d, 2);
        break;
    default: add_stream(who); break;
    }
}

static void make_case(unsigned long seed)
{
    static unsigned char made[64];
    int steps;

    sim_reset(seed, 100);
    g_case_len = 0;
    steps = 1 + (int)sim_rand(60);
    add_step(ANNOUNCE, (int)sim_rand(2) * 0x80, made, announcement(made));
    while (steps--) add_made_up_step();
}

static int write_case(const char *path)
{
    FILE *f = fopen(path, "wb");

    if (!f) return 0;
    fwrite(g_case, 1, g_case_len, f);
    return fclose(f) == 0;
}

static int replay(const char *path)
{
    static unsigned char data[CASE_MAX];
    FILE *f = fopen(path, "rb");
    size_t n;

    if (!f) {
        printf("cannot open %s\n", path);
        return 0;
    }
    n = fread(data, 1, sizeof(data), f);
    fclose(f);
    LLVMFuzzerTestOneInput(data, n);
    return 1;
}

int main(int argc, char **argv)
{
    unsigned long cases = 2000, seed = 1, i;
    const char *keep = NULL;
    int files = 0, a;

    for (a = 1; a < argc; a++) {
        if (a + 1 < argc && !strcmp(argv[a], "-n")) {
            cases = strtoul(argv[++a], NULL, 10);
        } else if (a + 1 < argc && !strcmp(argv[a], "-s")) {
            seed = strtoul(argv[++a], NULL, 10);
        } else if (a + 1 < argc && !strcmp(argv[a], "-k")) {
            keep = argv[++a];
        } else if (!replay(argv[a])) {
            return 1;
        } else {
            files++;
        }
    }
    for (i = 0; i < cases; i++) {
        make_case(seed + i);
        if (keep && !write_case(keep)) return 1;
        LLVMFuzzerTestOneInput(g_case, g_case_len);
    }
    printf("fuzz: %lu made-up datagrams delivered\n", g_fast);
    if (cases >= 1000 && g_fast < cases / 20) broken("the datagrams are not of the wire form");
    printf("fuzz: %d kept cases and %lu made up from seed %lu, %lu bytes "
           "read by callbacks\n", files, cases, seed, g_read);
    return 0;
}

#endif
