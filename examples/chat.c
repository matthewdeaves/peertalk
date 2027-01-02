/*
 * chat.c -- every line you type goes to everyone on the network who is
 * running this. Start it on two machines, type, and press Ctrl-D to leave.
 *
 *     peertalk_chat [name]
 *
 * This one is for Mac OS X and Linux, where select() can watch the keyboard.
 * The PeerTalk calls are the same on a classic Mac: there the main loop is
 * your event loop, and it calls PT_Poll on every pass.
 */
/* NOLINTBEGIN(cert-err33-c): a print to the user that fails has nowhere
   else to be reported. */

#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <unistd.h>

#include <clog.h>
#include <peertalk.h>

#define MSG_CHAT 1
/* Which program this is: PeerTalk joins only others that say the same. The
   classic Mac example says it too, so the two meet. */
#define APP_ID "pt example"

static volatile sig_atomic_t quit_wanted = 0;

static void on_signal(int sig)
{
    (void)sig;
    quit_wanted = 1;
}

/* A machine with no name is shown by its address. */
static const char *who(const PT_Peer *peer)
{
    const char *name = PT_GetPeerName(peer);

    return name[0] != '\0' ? name : PT_GetPeerAddress(peer);
}

static void on_connected(PT_Peer *peer, void *user_data)
{
    (void)user_data;
    printf("* %s joined\n", who(peer));
}

static void on_disconnected(PT_Peer *peer, PT_DisconnectReason reason,
                            void *user_data)
{
    (void)user_data;
    printf("* %s %s\n", who(peer),
           reason == PT_QUIT ? "left" : "was cut off");
}

/* data is only good until this returns, and has no terminating zero. */
static void on_chat(PT_Peer *peer, unsigned char type,
                    const void *data, size_t len, void *user_data)
{
    (void)type;
    (void)user_data;
    printf("%s: %.*s\n", who(peer), (int)len, (const char *)data);
}

static void on_error(PT_Peer *peer, PT_Status error, const char *description,
                     void *user_data)
{
    (void)peer;
    (void)user_data;
    fprintf(stderr, "* error %d: %s\n", (int)error, description);
}

static void say(PT_Context *ctx, const char *text, size_t len)
{
    int i;

    if (len == 0)
        return;
    for (i = 0; i < PT_GetPeerCount(ctx); i++) {
        PT_Peer  *peer = PT_GetPeer(ctx, i);
        PT_Status st;

        if (PT_GetPeerState(peer) != PT_PEER_CONNECTED)
            continue;
        st = PT_Send(ctx, peer, MSG_CHAT, text, len);
        if (st != PT_OK)
            fprintf(stderr, "* not sent to %s: %s\n", who(peer),
                    PT_ErrorString(st));
    }
}

/* Sends what has been typed, a line at a time. Returns 0 at end of input. */
static int read_keyboard(PT_Context *ctx)
{
    char    buf[512];
    ssize_t got = read(STDIN_FILENO, buf, sizeof(buf));
    ssize_t i, start = 0;

    if (got <= 0)   /* Ctrl-C is for on_signal(), not the end of input */
        return got < 0 && errno == EINTR;
    for (i = 0; i < got; i++) {
        if (buf[i] == '\n') {
            say(ctx, buf + start, (size_t)(i - start));
            start = i + 1;
        }
    }
    say(ctx, buf + start, (size_t)(got - start));
    return 1;
}

/* One pass of the main loop: wait a moment for the keyboard, then let
   PeerTalk do its work. Returns 0 when there is nothing more to type. */
static int step(PT_Context *ctx, int listen_to_keyboard)
{
    int more = 1;

    if (PT_Wait(ctx, listen_to_keyboard ? STDIN_FILENO : -1, 1000))
        more = read_keyboard(ctx);
    PT_Poll(ctx);
    return more;
}

int main(int argc, char **argv)
{
    PT_Context *ctx = NULL;

    setvbuf(stdout, NULL, _IOLBF, 0);
    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);

    /* Before PT_Init, so that a failure to start says why. */
    clog_init("peertalk_chat", CLOG_LVL_WARN);

    if (PT_Init(&ctx, argc > 1 ? argv[1] : "someone") != PT_OK) {
        clog_shutdown();
        return 1;
    }

    if (PT_SetAppID(ctx, APP_ID) != PT_OK) {
        PT_Shutdown(ctx);
        clog_shutdown();
        return 1;
    }
    PT_RegisterMessage(ctx, MSG_CHAT, PT_RELIABLE);
    PT_OnConnected(ctx, on_connected, NULL);
    PT_OnDisconnected(ctx, on_disconnected, NULL);
    PT_OnMessage(ctx, MSG_CHAT, on_chat, NULL);
    PT_OnError(ctx, on_error, NULL);

    if (PT_StartDiscovery(ctx) != PT_OK) {
        /* A port is taken; the log says which. A game would go on: PT_Poll
           asks for it again every 5 s, and PT_IsListening says when it has
           it. This program gives up. */
        fprintf(stderr, "Cannot listen. Is another PeerTalk program running?\n");
        PT_Shutdown(ctx);
        clog_shutdown();
        return 1;
    }
    PT_EnableAutoMesh(ctx, 1);  /* stay connected to everyone we find */

    while (!quit_wanted && step(ctx, 1))
        ;

    /* Let the last lines and the goodbye leave, and dial nobody while they
       do. */
    while (PT_Leave(ctx))
        step(ctx, 0);

    PT_Shutdown(ctx);
    clog_shutdown();
    return 0;
}

/* NOLINTEND(cert-err33-c) */
