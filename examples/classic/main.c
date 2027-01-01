/*
 * A classic Mac application with PeerTalk in its event loop. It shows how
 * many machines it can see and the last thing one of them said, and says
 * hello to each one it connects to. Close the window or press Command-Q.
 *
 * The same file builds for 68k, PPC and Carbon.
 */
#include <ConditionalMacros.h>
#if TARGET_API_MAC_CARBON
#include <AppleEvents.h>
#endif
#include <Dialogs.h>
#include <Events.h>
#include <Fonts.h>
#include <Menus.h>
#include <Quickdraw.h>
#include <TextEdit.h>
#include <Windows.h>

#include <string.h>

#include <clog.h>
#include <peertalk.h>

#define MSG_HELLO 1
#define APP_ID    "pt example"  /* as examples/chat.c, so the two meet */
#define LINE_MAX  80

static WindowPtr g_window;
static char      g_said[LINE_MAX] = "Nothing heard yet";
static int       g_seen = -1;   /* machines shown in the window */
static int       g_quit = 0;
static int       g_stale = 0;   /* the window is behind what we know */

#if TARGET_API_MAC_CARBON
/* The Finder asks a Carbon program to quit with an Apple event. */
static pascal OSErr quit_asked(const AppleEvent *event, AppleEvent *reply,
                               long refcon)
{
    (void)event;
    (void)reply;
    (void)refcon;
    g_quit = 1;
    return noErr;
}
#endif

static void start_toolbox(void)
{
#if !TARGET_API_MAC_CARBON
    InitGraf(&qd.thePort);
    InitFonts();
    InitWindows();
    InitMenus();
    TEInit();
    InitDialogs(NULL);
#else
    AEInstallEventHandler(kCoreEventClass, kAEQuitApplication,
                          NewAEEventHandlerUPP(quit_asked), 0, false);
#endif
    InitCursor();
}

static void draw_line(short y, const char *text)
{
    MoveTo(12, y);
    DrawText(text, 0, (short)strlen(text));
}

static void draw(void)
{
    char machines[] = "Machines found:   ";   /* room for two digits */
    int  end = (int)sizeof("Machines found: ") - 1;
    Rect all;

#if TARGET_API_MAC_CARBON
    SetPortWindowPort(g_window);
#else
    SetPort(g_window);
#endif
    SetRect(&all, 0, 0, 360, 80);
    EraseRect(&all);
    if (g_seen >= 0) {
        if (g_seen >= 10)           /* a classic Mac knows up to 15 */
            machines[end++] = (char)('0' + g_seen / 10);
        machines[end++] = (char)('0' + g_seen % 10);
        machines[end] = '\0';
        draw_line(24, machines);
    }
    draw_line(48, g_said);
}

/* Called from callbacks too, so it only keeps the text: the main loop draws
   after PT_Poll, once for however much came. */
static void show(const char *text)
{
    strncpy(g_said, text, LINE_MAX - 1);
    g_stale = 1;
}

static void on_connected(PT_Peer *peer, void *user_data)
{
    static const char hello[] = "Hello from a classic Mac";

    if (PT_Send((PT_Context *)user_data, peer, MSG_HELLO, hello,
                sizeof(hello) - 1) != PT_OK) {
        show("Could not say hello");
    }
}

/* data is only good until this returns, and has no terminating zero. */
static void on_hello(PT_Peer *peer, unsigned char type,
                     const void *data, size_t len, void *user_data)
{
    char text[LINE_MAX];

    (void)type;
    (void)peer;
    (void)user_data;
    if (len > LINE_MAX - 1)
        len = LINE_MAX - 1;
    memcpy(text, data, len);
    text[len] = '\0';
    show(text);
}

static void on_error(PT_Peer *peer, PT_Status error, const char *description,
                     void *user_data)
{
    (void)peer;
    (void)error;
    (void)user_data;
    show(description);
}

static void click(const EventRecord *event)
{
    static const Rect anywhere = { -32000, -32000, 32000, 32000 };
    WindowPtr         window;

    switch (FindWindow(event->where, &window)) {
    case inGoAway:
        if (TrackGoAway(window, event->where))
            g_quit = 1;
        break;
    case inDrag:
        DragWindow(window, event->where, &anywhere);
        break;
    }
}

/* One event, or none. A short sleep leaves time for other programs. */
static void handle_event(void)
{
    EventRecord event;

    if (!WaitNextEvent(everyEvent, &event, 1, NULL))
        return;
    switch (event.what) {
    case mouseDown:
        click(&event);
        break;
    case keyDown:
        if ((event.modifiers & cmdKey) &&
            (event.message & charCodeMask) == 'q')
            g_quit = 1;
        break;
    case updateEvt:
        BeginUpdate(g_window);
        draw();
        EndUpdate(g_window);
        break;
#if TARGET_API_MAC_CARBON
    case kHighLevelEvent:
        AEProcessAppleEvent(&event);
        break;
#endif
    }
}

static PT_Status start_network(PT_Context **ctx)
{
    PT_Status status = PT_Init(ctx, "Classic Mac");

    if (status != PT_OK)
        return status;
    status = PT_SetAppID(*ctx, APP_ID);
    if (status != PT_OK)
        return status;
    PT_RegisterMessage(*ctx, MSG_HELLO, PT_RELIABLE);
    PT_OnConnected(*ctx, on_connected, *ctx);
    PT_OnMessage(*ctx, MSG_HELLO, on_hello, NULL);
    PT_OnError(*ctx, on_error, NULL);
    status = PT_StartDiscovery(*ctx);
    if (status == PT_OK)
        PT_EnableAutoMesh(*ctx, 1);
    return status;
}

int main(void)
{
    PT_Context *ctx = NULL;
    Rect        bounds;
    int         online;

    start_toolbox();
    SetRect(&bounds, 60, 60, 420, 140);
    g_window = NewWindow(NULL, &bounds, "\pPeerTalk", true, noGrowDocProc,
                         (WindowPtr)-1L, true, 0);
    if (g_window == NULL) return 1;

    /* Before PT_Init, so that a failure to start says why. A classic Mac has
       no console: the log is a file. */
    clog_set_file("PeerTalk Example Log");
    clog_init("peertalk_classic", CLOG_LVL_WARN);

    online = start_network(&ctx) == PT_OK;
    if (!online)
        show("Could not start: see the log");

    while (!g_quit) {
        handle_event();
        if (!online)
            continue;
        PT_Poll(ctx);       /* on every pass: everything happens in here */
        if (g_stale || PT_GetPeerCount(ctx) != g_seen) {
            g_seen = PT_GetPeerCount(ctx);
            g_stale = 0;
            draw();
        }
    }

    /* Every way out passes here: on a classic Mac, a driver left open with
       our buffers can take the machine down later. */
    if (ctx)
        PT_Shutdown(ctx);
    clog_shutdown();
    DisposeWindow(g_window);
    return 0;
}
