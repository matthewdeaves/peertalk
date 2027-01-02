/*
 * net_node.c -- one node of the multi-container LAN test (tools/mesh-test.sh).
 *
 * Forms a full mesh, sends numbered reliable messages (some large enough to
 * be chunked) and fast messages to every peer, and checks that reliable
 * messages arrive complete and in order for as long as a connection lasts.
 *
 * Usage: net_node <name> <end time, seconds since 1970>
 * All nodes get the same end time, so a restarted one stops with the rest.
 * The "final" line is printed 3 s before it, while everyone is still up.
 */
#define _DEFAULT_SOURCE 1

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "peertalk.h"

#define MSG_SEQ  1
#define MSG_FAST 2
#define BIG_LEN  2000
#define MAX_SEEN 16

typedef struct {
    PT_Peer      *peer;
    unsigned long sent;     /* next sequence number to send */
    unsigned long expect;   /* next sequence number to receive */
    unsigned long received;
    unsigned long fast;
} Link;

static Link g_link[MAX_SEEN];
static unsigned long g_gaps, g_corrupt, g_refused;
static time_t g_start;

static long stamp(void)
{
    return (long)(time(NULL) - g_start);
}

static Link *link_for(PT_Peer *peer)
{
    int i;

    for (i = 0; i < MAX_SEEN; i++) {
        if (g_link[i].peer == peer) return &g_link[i];
    }
    for (i = 0; i < MAX_SEEN; i++) {
        if (!g_link[i].peer) {
            g_link[i].peer = peer;
            return &g_link[i];
        }
    }
    return NULL;
}

static void on_discovered(PT_Peer *peer, void *ud)
{
    (void)ud;
    printf("t=%ld discovered %s %s\n", stamp(), PT_GetPeerName(peer),
           PT_GetPeerAddress(peer));
}

static void on_connected(PT_Peer *peer, void *ud)
{
    Link *l = link_for(peer);

    (void)ud;
    if (l) {
        memset(l, 0, sizeof(*l));
        l->peer = peer;
    }
    printf("t=%ld connected %s\n", stamp(), PT_GetPeerName(peer));
}

static void on_disconnected(PT_Peer *peer, PT_DisconnectReason why, void *ud)
{
    Link *l = link_for(peer);

    (void)ud;
    printf("t=%ld disconnected %s reason=%s received=%lu\n", stamp(),
           PT_GetPeerName(peer),
           why == PT_QUIT ? "quit" : why == PT_TIMEOUT ? "timeout" : "error",
           l ? l->received : 0UL);
}

static void on_seq(PT_Peer *peer, unsigned char type,
                   const void *data, size_t len, void *ud)
{
    const unsigned char *p = data;
    Link *l = link_for(peer);
    unsigned long seq;
    size_t i;

    (void)type;
    (void)ud;
    if (!l || len < 4) {
        g_corrupt++;
        return;
    }
    seq = ((unsigned long)p[0] << 24) | ((unsigned long)p[1] << 16) |
          ((unsigned long)p[2] << 8) | (unsigned long)p[3];
    for (i = 4; i < len; i++) {
        if (p[i] != (unsigned char)(seq + i)) {
            g_corrupt++;
            break;
        }
    }
    if (seq != l->expect) {
        printf("t=%ld GAP from %s: got %lu expected %lu\n", stamp(),
               PT_GetPeerName(peer), seq, l->expect);
        g_gaps++;
    }
    l->expect = seq + 1;
    l->received++;
}

static void on_fast(PT_Peer *peer, unsigned char type,
                    const void *data, size_t len, void *ud)
{
    Link *l = link_for(peer);

    (void)type;
    (void)data;
    (void)len;
    (void)ud;
    if (l) l->fast++;
}

static void send_round(PT_Context *ctx)
{
    static unsigned char buf[BIG_LEN];
    static unsigned long round;
    int i;
    size_t j, len;

    round++;
    for (i = 0; i < PT_GetPeerCount(ctx); i++) {
        PT_Peer *peer = PT_GetPeer(ctx, i);
        Link *l;
        unsigned long seq;

        if (!peer || PT_GetPeerState(peer) != PT_PEER_CONNECTED) continue;
        l = link_for(peer);
        if (!l) continue;
        seq = l->sent;
        len = (round % 10 == 0) ? BIG_LEN : 32;
        buf[0] = (unsigned char)(seq >> 24);
        buf[1] = (unsigned char)(seq >> 16);
        buf[2] = (unsigned char)(seq >> 8);
        buf[3] = (unsigned char)seq;
        for (j = 4; j < len; j++) buf[j] = (unsigned char)(seq + j);
        if (PT_Send(ctx, peer, MSG_SEQ, buf, len) == PT_OK) {
            l->sent++;
        } else {
            g_refused++;    /* not queued: the same number goes next time */
        }
        if (PT_Send(ctx, peer, MSG_FAST, "fast", 4) != PT_OK) {
            fprintf(stderr, "fast message not sent\n");
        }
    }
}

int main(int argc, char **argv)
{
    PT_Context *ctx;
    const char *name = argc > 1 ? argv[1] : "node";
    time_t end;
    int final_printed = 0;
    unsigned long polls = 0;
    time_t last_report = 0;
    int i;

    setvbuf(stdout, NULL, _IOLBF, 0);
    g_start = time(NULL);
    end = argc > 2 ? (time_t)strtol(argv[2], NULL, 10) : g_start + 30;

    if (PT_Init(&ctx, name) != PT_OK) {
        printf("PT_Init failed\n");
        return 1;
    }
    PT_RegisterMessage(ctx, MSG_SEQ, PT_RELIABLE);
    PT_RegisterMessage(ctx, MSG_FAST, PT_FAST);
    PT_OnPeerDiscovered(ctx, on_discovered, NULL);
    PT_OnConnected(ctx, on_connected, NULL);
    PT_OnDisconnected(ctx, on_disconnected, NULL);
    PT_OnMessage(ctx, MSG_SEQ, on_seq, NULL);
    PT_OnMessage(ctx, MSG_FAST, on_fast, NULL);
    PT_EnableAutoMesh(ctx, 1);
    if (PT_StartDiscovery(ctx) != PT_OK) {
        printf("PT_StartDiscovery failed\n");
        PT_Shutdown(ctx);
        return 1;
    }
    printf("t=0 up %s %s\n", name, PT_GetLocalAddress(ctx));

    while (time(NULL) < end) {
        PT_Poll(ctx);
        if (++polls % 5 == 0) send_round(ctx);      /* about 20 Hz */
        if (time(NULL) - last_report >= 5 ||
            (!final_printed && time(NULL) >= end - 3)) {
            int connected = 0;

            last_report = time(NULL);
            if (time(NULL) >= end - 3 && !final_printed) {
                final_printed = 1;
                printf("t=%ld final", stamp());
            } else {
                printf("t=%ld status", stamp());
            }
            for (i = 0; i < PT_GetPeerCount(ctx); i++) {
                PT_Peer *peer = PT_GetPeer(ctx, i);
                Link *l;

                if (!peer ||
                    PT_GetPeerState(peer) != PT_PEER_CONNECTED) continue;
                connected++;
                l = link_for(peer);
                printf(" %s:rx=%lu,tx=%lu,fast=%lu", PT_GetPeerName(peer),
                       l->received, l->sent, l->fast);
            }
            printf(" connected=%d gaps=%lu corrupt=%lu refused=%lu\n",
                   connected, g_gaps, g_corrupt, g_refused);
        }
        usleep(10000);
    }

    printf("t=%ld done gaps=%lu corrupt=%lu\n", stamp(), g_gaps, g_corrupt);
    PT_Shutdown(ctx);
    return (g_gaps || g_corrupt) ? 1 : 0;
}
