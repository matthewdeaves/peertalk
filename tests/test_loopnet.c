/*
 * test_loopnet.c -- Two programs on one machine meet through tests/help/loopnet:
 * they find each other, connect and answer, and see addresses of a local net.
 */
#define _POSIX_C_SOURCE 200112L
#include <stdio.h>
#include <string.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include "peertalk.h"
#include "help/loopnet.h"

#define PING 1
#define SECONDS 20

static int g_done;
static char g_from[32];

static void on_connected(PT_Peer *peer, void *ctx)
{
    if (PT_Send((PT_Context *)ctx, peer, PING, "ping", 4) != PT_OK) {
        fprintf(stderr, "ping not sent\n");
    }
}

static void on_ping(PT_Peer *peer, unsigned char type, const void *data,
                    size_t len, void *ctx)
{
    (void)data; (void)ctx; (void)type;
    if (len != 4) return;
    sprintf(g_from, "%.31s", PT_GetPeerAddress(peer));
    g_done = 1;
}

/* Machine `n` of the two: 0 when the other one's word arrived from `other` */
static int machine(int n, const char *other)
{
    PT_Context *ctx;
    time_t until = time(NULL) + SECONDS;
    struct timespec nap = { 0, 10000000L };
    int more = 50;          /* polls, for the other one to hear us too */

    Loopnet_Is(n);
    if (PT_Init(&ctx, n == 1 ? "one" : "two") != PT_OK) return 1;
    PT_RegisterMessage(ctx, PING, PT_RELIABLE);
    PT_OnConnected(ctx, on_connected, ctx);
    PT_OnMessage(ctx, PING, on_ping, NULL);
    PT_EnableAutoMesh(ctx, 1);
    if (PT_StartDiscovery(ctx) != PT_OK) return 1;
    while (time(NULL) < until && more > 0) {
        PT_Poll(ctx);
        if (g_done) more--;
        nanosleep(&nap, NULL);
    }
    PT_Shutdown(ctx);
    printf("machine %d heard %s\n", n, g_done ? g_from : "nobody");
    return !g_done || strcmp(g_from, other) != 0;
}

int main(void)
{
    int status = 1, mine;
    pid_t child = fork();

    if (child < 0) return 1;
    if (child == 0) return machine(2, "192.0.2.1");
    mine = machine(1, "192.0.2.2");
    if (waitpid(child, &status, 0) != child) return 1;
    return mine || !WIFEXITED(status) || WEXITSTATUS(status) != 0;
}
