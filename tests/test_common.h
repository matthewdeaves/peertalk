/*
 * test_common.h -- Shared test utilities for PeerTalk test apps
 *
 * Classic Mac builds: full Toolbox init, status window GUI, clog to file.
 * POSIX builds: printf + clog, C11.
 */

#ifndef TEST_COMMON_H
#define TEST_COMMON_H

#include "peertalk.h"
#include "clog.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <stdarg.h>

#ifdef PT_PLATFORM_POSIX
#include <unistd.h>
#include <time.h>
#else
/* Classic Mac: full Toolbox + Delay/TickCount + status window */
#include <Quickdraw.h>
#include <Fonts.h>
#include <Windows.h>
#include <Menus.h>
#include <TextEdit.h>
#include <Dialogs.h>
#include <OSUtils.h> /* GetDateTime */
#include <Memory.h>
#include <Events.h>
#include <Timer.h>
#include "status_window.h"
#endif

/* ------------------------------------------------------------------ */
/* Logging: one call reaches the screen, the log and, when enabled,    */
/* the network.                                                        */
/*                                                                      */
/*   - clog file (all platforms)                                       */
/*   - printf/stderr (POSIX) or the Toolbox status window (Classic Mac) */
/*   - PeerTalk's UDP debug broadcast, port 7356, once a test app has   */
/*     called test_remote_log_enable() after PT_Init: clog's network    */
/*     sink, so the library's own lines go too                          */
/*                                                                      */
/* The debug-broadcast sink is how we pull a full run log off a machine */
/* with NO FTP (e.g. the Mac SE): a listener on the host captures the   */
/* stream live.  LaunchAPPL's out-file cannot carry a GUI APPL's stdout */
/* (that path is MPW-tool only), so the network is the portable channel.*/
/* It also dogfoods the debug-broadcast SDK feature (Principle VIII).   */
/* SDK is untouched (Principle VII) -- this is test-harness only.       */
/* ------------------------------------------------------------------ */

/* Keep printf-style format checking across every TEST_LOG/TEST_WARN site
   (funnelling through one varargs helper would otherwise lose -Wformat). */
#if defined(__GNUC__)
static void test_emit_log(int is_warn, const char *fmt, ...)
    __attribute__((format(printf, 2, 3)));
#endif

static void test_emit_log(int is_warn, const char *fmt, ...)
{
    char line[256];
    va_list ap;

    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);

    if (is_warn) {
        CLOG_WARN("%s", line);
    } else {
        CLOG_INFO("%s", line);
    }

#ifdef PT_PLATFORM_POSIX
    if (is_warn) {
        fprintf(stderr, "%s\n", line);
    } else {
        printf("%s\n", line);
    }
#else
    status_linef("%s", line);
#endif
}

#define TEST_LOG(fmt, ...)  test_emit_log(0, fmt, ##__VA_ARGS__)
#define TEST_WARN(fmt, ...) test_emit_log(1, fmt, ##__VA_ARGS__)

/* A call that says it did not work is written down. */
static inline PT_Status test_send_all(PT_Context *ctx, unsigned char type,
                                      const void *data, size_t len)
{
    PT_Status failed = PT_OK;
    int i;

    /* to everybody, as include/peertalk.h says: PT_OK, or why not for one */
    for (i = 0; i < PT_GetPeerCount(ctx); i++) {
        PT_Peer *peer = PT_GetPeer(ctx, i);
        PT_Status st;

        if (PT_GetPeerState(peer) != PT_PEER_CONNECTED) continue;
        st = PT_Send(ctx, peer, type, data, len);
        if (st != PT_OK) failed = st;
    }
    return failed;
}

static inline void test_said(const char *what, PT_Status st)
{
    if (st != PT_OK) TEST_WARN("%s: %s", what, PT_ErrorString(st));
}

/* A check that failed.  Every verdict requires none: a test must not print
   PASS after one of these. */
#ifdef __GNUC__
__attribute__((unused))   /* not every test program counts failures */
#endif
static int g_test_failures = 0;
#define TEST_FAIL(fmt, ...) \
    do { g_test_failures++; \
         TEST_WARN("*** FAIL: " fmt " ***", ##__VA_ARGS__); } while (0)

static __attribute__((unused)) int test_verdict(int passed)
{
    return passed && g_test_failures == 0;
}

static __attribute__((unused)) void test_log_sink(const char *msg, int len,
                                                  void *ctx)
{
    PT_DebugSend((PT_Context *)ctx, msg, (size_t)len);
}

/* Before every line, to sort the machines' logs into one: minute and second
   of the hour by this machine's clock (set it), then its address. */
static char g_test_stamp[32];
static PT_Context *g_test_stamp_ctx = NULL;

/* Both clocks count whole hours from their epochs, so % 3600 agrees. */
static void test_stamp(void)
{
    unsigned long now;

    if (!g_test_stamp_ctx) return;
#ifdef PT_PLATFORM_POSIX
    now = (unsigned long)time(NULL);
#else
    GetDateTime(&now);
#endif
    sprintf(g_test_stamp, "%02lu:%02lu %-15.15s ", now / 60 % 60, now % 60,
            PT_GetLocalAddress(g_test_stamp_ctx));
}

/* Enable the UDP debug-broadcast log sink.  Call once, right after
   PT_Init, so that every later log line also goes to the host on port
   7356.  Harmless if nobody is listening. */
static __attribute__((unused)) void test_remote_log_enable(PT_Context *ctx)
{
    PT_StartDebugBroadcast(ctx, 0);
    clog_set_network_sink(test_log_sink, ctx);
    g_test_stamp_ctx = ctx;
    test_stamp();
    clog_set_stamp(g_test_stamp);
}

/* ------------------------------------------------------------------ */
/* Message type constants for test apps                                */
/* ------------------------------------------------------------------ */

#define MSG_POSITION  1
#define MSG_MOVE      2
#define MSG_CHAT      3
#define MSG_GAME_OVER 4

/* ------------------------------------------------------------------ */
/* Globals                                                             */
/* ------------------------------------------------------------------ */

static volatile int g_running = 1;

/* ------------------------------------------------------------------ */
/* Signal handler for clean shutdown                                   */
/* ------------------------------------------------------------------ */

static void test_signal_handler(int sig)
{
    (void)sig;
    g_running = 0;
}

static void test_install_signal_handler(void)
{
#ifdef PT_PLATFORM_POSIX
    signal(SIGINT, test_signal_handler);
    signal(SIGTERM, test_signal_handler);
#endif
}

/* ------------------------------------------------------------------ */
/* Classic Mac platform init (call FIRST in main, before everything)   */
/* ------------------------------------------------------------------ */

static void test_init_toolbox(void)
{
#if !defined(PT_PLATFORM_POSIX)
#if TARGET_API_MAC_CARBON
    /* Carbon (OS X / CarbonLib): the system initializes the Toolbox for us.
       The classic QuickDraw globals (qd) and the InitGraf/InitFonts/...
       sequence don't exist under Carbon; RetroConsole sets up its own
       window.  MaxApplZone/MoreMasters are classic Memory Manager calls
       that don't apply to the OS X memory model either. */
    InitCursor();
#else
    MaxApplZone();
    MoreMasters();
    MoreMasters();
    MoreMasters();
    MoreMasters();

    InitGraf(&qd.thePort);
    InitFonts();
    InitWindows();
    InitMenus();
    TEInit();
    InitDialogs(NULL);
    InitCursor();
#endif
#endif
}

/* ------------------------------------------------------------------ */
/* Logging init + status window (call after test_init_toolbox)         */
/* ------------------------------------------------------------------ */

static void test_init_logging(const char *app_name)
{
#if !defined(PT_PLATFORM_POSIX)
    clog_set_flush(CLOG_FLUSH_ALL);     /* the file is "<app_name> Log" */
#endif
    clog_init(app_name, CLOG_LVL_INFO);
#if !defined(PT_PLATFORM_POSIX)
    status_init(app_name);
#endif
}

static void test_shutdown_logging(void)
{
    /* Called right after PT_Shutdown, which frees the context the sink
       sends through. */
    g_test_stamp_ctx = NULL;
    clog_set_network_sink(NULL, NULL);
#if !defined(PT_PLATFORM_POSIX)
    /* Pause while window is still visible so user can read results.
     * Must happen BEFORE status_cleanup() disposes the window. */
    {
        EventRecord event;
        int i;
        status_linef("Press any key to exit.");
        for (i = 0; i < 600; i++) {
            WaitNextEvent(everyEvent, &event, 1, NULL);
            if (event.what == keyDown || event.what == autoKey) break;
        }
    }
    status_cleanup();
#endif
    clog_shutdown();
}

/* ------------------------------------------------------------------ */
/* Command-line argument parsing                                       */
/* ------------------------------------------------------------------ */

static const char *test_parse_name(int argc, char **argv)
{
    int i;
    for (i = 1; i < argc - 1; i++) {
        if (strcmp(argv[i], "--name") == 0) {
            return argv[i + 1];
        }
    }
    return "Unnamed";
}

/* ------------------------------------------------------------------ */
/* Platform-appropriate sleep                                          */
/* ------------------------------------------------------------------ */

static void test_sleep_ms(int ms)
{
    test_stamp();
#ifdef PT_PLATFORM_POSIX
    usleep((unsigned)(ms * 1000));
#else
    {
        EventRecord event;
        long ticks = ms / 16;
        if (ticks < 1) ticks = 1;
        WaitNextEvent(everyEvent, &event, ticks, NULL);
        if (event.what == keyDown || event.what == autoKey) {
            g_running = 0;
        }
    }
#endif
}

/* ------------------------------------------------------------------ */
/* Timestamp (seconds)                                                 */
/* ------------------------------------------------------------------ */

static unsigned long test_time_sec(void)
{
#ifdef PT_PLATFORM_POSIX
    return (unsigned long)time(NULL);
#else
    return (unsigned long)(TickCount() / 60);
#endif
}

/* ------------------------------------------------------------------ */
/* Disconnect reason string                                            */
/* ------------------------------------------------------------------ */

static const char *test_reason_str(PT_DisconnectReason reason)
{
    switch (reason) {
        case PT_QUIT:             return "QUIT";
        case PT_TIMEOUT:          return "TIMEOUT";
        case PT_DISCONNECT_ERROR: return "ERROR";
        default: return "UNKNOWN";
    }
}

/* ------------------------------------------------------------------ */
/* Solo-mode timeout: exit after N seconds if no peer connects.        */
/* ------------------------------------------------------------------ */

#define TEST_SOLO_TIMEOUT_SEC  60

static unsigned long g_test_start_time = 0;
static int g_ever_connected = 0;

static __attribute__((unused)) void test_mark_start(void)
{
    g_test_start_time = test_time_sec();
}

static __attribute__((unused)) void test_mark_connected(void)
{
    g_ever_connected = 1;
}

/* Returns 1 if the solo timeout has elapsed (no peer ever connected) */
static __attribute__((unused)) int test_solo_timeout(void)
{
    if (g_ever_connected) return 0;
    if (g_test_start_time == 0) return 0;
    return (test_time_sec() - g_test_start_time >= TEST_SOLO_TIMEOUT_SEC);
}

/* One poll of a test program's loop.  0 if the solo timeout has passed:
   the loop ends then. */
static __attribute__((unused)) int test_poll(PT_Context *ctx,
                                             unsigned long *count)
{
    PT_Poll(ctx);
    (*count)++;
    if (!test_solo_timeout()) return 1;
    TEST_LOG("Solo timeout (%ds). Exiting.", TEST_SOLO_TIMEOUT_SEC);
    return 0;
}

/* test_exit_pause removed -- pause is now inside test_shutdown_logging()
 * so the status window stays visible until keypress */

/* ------------------------------------------------------------------ */
/* Helper: should we call PT_Connect on this peer? (R47)               */
/* ------------------------------------------------------------------ */

static __attribute__((unused)) int test_should_connect(const PT_Peer *peer)
{
    PT_PeerState st = PT_GetPeerState(peer);
    return (st == PT_PEER_DISCOVERED || st == PT_PEER_DISCONNECTED);
}

/* ------------------------------------------------------------------ */
/* The start every two-machine test shares                             */
/* ------------------------------------------------------------------ */

static __attribute__((unused)) void test_on_error(PT_Peer *peer,
                                                  PT_Status error,
                                                  const char *desc,
                                                  void *data)
{
    (void)peer; (void)data;
    TEST_WARN("[ERROR] %d: %s", (int)error, desc ? desc : "");
}

/* Toolbox, log, PT_Init, the log over the network.  0 if PT_Init failed:
   all is shut down again then. */
static __attribute__((unused)) int test_start(PT_Context **ctx,
                                              const char *name,
                                              const char *test)
{
    test_install_signal_handler();
    test_init_toolbox();
    test_init_logging(test);

    TEST_LOG("=== %s ===", test);
    TEST_LOG("Name: %s", name);

    if (PT_Init(ctx, name) != PT_OK) {
        TEST_LOG("*** FAIL: PT_Init failed ***");
        test_shutdown_logging();
        return 0;
    }
    TEST_LOG("PT_Init OK");
    test_remote_log_enable(*ctx);
    PT_OnError(*ctx, test_on_error, NULL);
    return 1;
}

/* 0 if discovery did not start: all is shut down again then. */
static __attribute__((unused)) int test_discover(PT_Context *ctx)
{
    if (PT_StartDiscovery(ctx) != PT_OK) {
        TEST_LOG("*** FAIL: Discovery failed ***");
        PT_Shutdown(ctx);
        test_shutdown_logging();
        return 0;
    }
    TEST_LOG("Discovery started, waiting...");
    return 1;
}

#endif /* TEST_COMMON_H */
