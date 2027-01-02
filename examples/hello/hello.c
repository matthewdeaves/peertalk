/*
 * Two machines find each other, say hello both ways and part. Run it on two
 * of them, classic Macs or not; on Linux or OS X a name may be given.
 */
#define _DEFAULT_SOURCE /* usleep, under -std=c89 */
#include <stdio.h>
#include <string.h>
#include <clog.h>
#include <peertalk.h>

#if defined(macintosh) || defined(__MACOS__)
#include <Events.h>
#else
#include <time.h>
#include <unistd.h>
#endif

#define MSG_HELLO 1     /* text */
#define MSG_GOT   2     /* "I have read your hello" */
#define WAIT_SECONDS 60 /* give up after this */

static PT_Context *ctx;
static int got_hello, got_receipt, over;

static long seconds(void)
{
#if defined(macintosh) || defined(__MACOS__)
    return (long)(TickCount() / 60);
#else
    return (long)time(NULL);
#endif
}

/* The pause of a main loop; PeerTalk does nothing between two PT_Poll. */
static void breathe(void)
{
#if defined(macintosh) || defined(__MACOS__)
    EventRecord event;

    WaitNextEvent(everyEvent, &event, 1, NULL);
#else
    usleep(10000);
#endif
}

static void say(PT_Peer *peer, unsigned char type, const char *text)
{
    PT_Status status = PT_Send(ctx, peer, type, text, strlen(text));

    if (status != PT_OK)
        printf("send failed: %s\n", PT_ErrorString(status));
}

static void on_connected(PT_Peer *peer, void *user_data)
{
    (void)user_data;
    printf("connected to %s\n", PT_GetPeerName(peer));
    say(peer, MSG_HELLO, "hello");
}

static void on_disconnected(PT_Peer *peer, PT_DisconnectReason why,
                            void *user_data)
{
    (void)why;
    (void)user_data;
    printf("%s has gone\n", PT_GetPeerName(peer));
    over = 1;
}

/* data is only good until this returns, and has no terminating zero. */
static void on_hello(PT_Peer *peer, unsigned char type, const void *data,
                     size_t len, void *user_data)
{
    (void)type;
    (void)user_data;
    printf("%s says %.*s\n", PT_GetPeerName(peer), (int)len,
           (const char *)data);
    got_hello = 1;
    say(peer, MSG_GOT, "");
}

static void on_got(PT_Peer *peer, unsigned char type, const void *data,
                   size_t len, void *user_data)
{
    (void)type;
    (void)data;
    (void)len;
    (void)user_data;
    printf("%s has my hello\n", PT_GetPeerName(peer));
    got_receipt = 1;
}

static void on_error(PT_Peer *peer, PT_Status error, const char *description,
                     void *user_data)
{
    (void)peer;
    (void)user_data;
    printf("%s: %s\n", PT_ErrorString(error), description);
}

static PT_Status start(const char *name)
{
    PT_Status status = PT_Init(&ctx, name);

    if (status != PT_OK)
        return status;
    status = PT_SetAppID(ctx, "pt hello");
    if (status != PT_OK)
        return status;
    PT_RegisterMessage(ctx, MSG_HELLO, PT_RELIABLE);
    PT_RegisterMessage(ctx, MSG_GOT, PT_RELIABLE);
    PT_OnConnected(ctx, on_connected, NULL);
    PT_OnDisconnected(ctx, on_disconnected, NULL);
    PT_OnError(ctx, on_error, NULL);
    PT_OnMessage(ctx, MSG_HELLO, on_hello, NULL);
    PT_OnMessage(ctx, MSG_GOT, on_got, NULL);
    PT_EnableAutoMesh(ctx, 1);
    return PT_StartDiscovery(ctx);
}

/* What is still queued goes out first, then the goodbye. */
static void part(void)
{
    while (PT_Leave(ctx)) {
        PT_Poll(ctx);
        breathe();
    }
}

int main(int argc, char **argv)
{
    PT_Status status;
    long until;

    /* On a classic Mac the first printf opens the window and sets QuickDraw
       up (InitGraf), which PeerTalk needs: before PT_Init, which takes the
       memory it needs and calls MaxApplZone to get it. */
    printf("hello: looking for others\n");
    clog_init("hello", CLOG_LVL_WARN);
    status = start(argc > 1 ? argv[1] : "hello");
    if (status == PT_OK) {
        until = seconds() + WAIT_SECONDS;
        while (!over && !(got_hello && got_receipt) && seconds() < until) {
            PT_Poll(ctx);
            breathe();
        }
        part();
    } else {
        printf("cannot start: %s\n", PT_ErrorString(status));
    }
    /* Every way out: on a classic Mac a driver left open with our buffers
       can take the machine down later. */
    if (ctx)
        PT_Shutdown(ctx);
    clog_shutdown();
    return status == PT_OK ? 0 : 1;
}
