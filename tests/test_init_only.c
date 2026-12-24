/*
 * test_init_only.c -- Minimal PT_Init / PT_Shutdown test
 *
 * Purpose: isolate whether the crash is in the SDK init or later code.
 * Uses full Toolbox init like v1 working apps, then calls PT_Init,
 * logs result to PT_Log, and exits. No networking, no event loop.
 *
 * If this crashes, the bug is in PT_Init or platform init.
 * If this works, the bug is in the event loop or later code.
 */

#include <stdio.h>
#include <string.h>

/* Classic Mac Toolbox */
#include <Quickdraw.h>
#include <Fonts.h>
#include <Windows.h>
#include <Menus.h>
#include <TextEdit.h>
#include <Dialogs.h>
#include <Memory.h>
#include <Events.h>

#include "peertalk.h"
#include "clog.h"

#define MSG_CHAT 3

static int g_passed, g_tried;

static void check(const char *what, int ok)
{
    g_tried++;
    if (ok) g_passed++;
    CLOG_INFO("%s: %s", what, ok ? "OK" : "FAIL");
}

/* Returns FreeMem() from before the Toolbox init. */
static long start_toolbox(void)
{
    long free_before;

    /* Extend the heap first (before any other call).  Carbon has neither
       the heap calls nor the Toolbox init below. */
#if !TARGET_API_MAC_CARBON
    MaxApplZone();
    MoreMasters();
    MoreMasters();
    MoreMasters();
    MoreMasters();
#endif

    free_before = FreeMem();

    /* Full Toolbox init (v1 pattern) */
#if !TARGET_API_MAC_CARBON
    InitGraf(&qd.thePort);
    InitFonts();
    InitWindows();
    InitMenus();
    TEInit();
    InitDialogs(NULL);
#endif
    InitCursor();
    return free_before;
}

/* 20 polls, half a second apart, with discovery on. */
static void poll_a_while(PT_Context *ctx)
{
    int i;
    for (i = 0; i < 20; i++) {
        long ticks;
        PT_Poll(ctx);
        if (i % 5 == 0) {
            CLOG_INFO("Poll %d OK, FreeMem: %ld, peers: %d",
                      i, FreeMem(), PT_GetPeerCount(ctx));
        }
        Delay(30, &ticks);
    }
    CLOG_INFO("Poll loop complete! Final FreeMem: %ld", FreeMem());
}

/* Returns 1 if every bad call is refused as the header says. */
static int error_paths(PT_Context *ctx)
{
    const char *here = PT_LocalAddress(ctx);
    const char *nowhere = PT_LocalAddress(NULL);

    CLOG_INFO("=== Error path tests ===");
    check("PT_Send(NULL peer)",
          PT_Send(ctx, NULL, MSG_CHAT, "test", 4) == PT_ERR_INVALID_ARG);
    check("PT_Connect(NULL peer)",
          PT_Connect(ctx, NULL) == PT_ERR_INVALID_ARG);
    check("PT_Broadcast(no peers)",
          PT_Broadcast(ctx, MSG_CHAT, "test", 4) == PT_OK);
    check("PT_Broadcast(NULL ctx)",
          PT_Broadcast(NULL, MSG_CHAT, "test", 4) == PT_ERR_INVALID_ARG);
    check("PT_LocalAddress", here && here[0] != '\0');
    check("PT_LocalAddress(NULL)", nowhere && nowhere[0] == '\0');
    check("PT_SendUDPBroadcast(NULL ctx)",
          PT_SendUDPBroadcast(NULL, 7355, "test", 4) == PT_ERR_INVALID_ARG);
    check("PT_SendUDPBroadcast(NULL data)",
          PT_SendUDPBroadcast(ctx, 7355, NULL, 10) == PT_ERR_INVALID_ARG);
    check("PT_SendUDPBroadcast(valid)",
          PT_SendUDPBroadcast(ctx, 7355, "hello", 5) == PT_OK);
    CLOG_INFO("Error paths: %d/%d passed", g_passed, g_tried);
    return g_passed == g_tried;
}

/* Returns 1 if every step passed. */
static int run(PT_Context *ctx)
{
    PT_RegisterMessage(ctx, MSG_CHAT, PT_RELIABLE);

    CLOG_INFO("Calling PT_StartDiscovery...");
    if (PT_StartDiscovery(ctx) != PT_OK) {
        CLOG_INFO("PT_StartDiscovery FAILED");
        return 0;
    }
    CLOG_INFO("PT_StartDiscovery OK! FreeMem: %ld", FreeMem());

    poll_a_while(ctx);
    return error_paths(ctx);
}

int main(void)
{
    PT_Context *ctx;
    long free_before = start_toolbox();
    long ticks;
    int ok;

    clog_set_file("PT_Log");
    clog_set_flush(CLOG_FLUSH_ALL);
    clog_init("test_init", CLOG_LVL_INFO);

    CLOG_INFO("=== test_init_only starting ===");
    CLOG_INFO("FreeMem before toolbox: %ld", free_before);
    CLOG_INFO("FreeMem after toolbox: %ld", FreeMem());

    CLOG_INFO("Calling PT_Init...");
    if (PT_Init(&ctx, "InitTest") != PT_OK) {
        CLOG_INFO("PT_Init FAILED");
        clog_shutdown();
        return 1;
    }
    CLOG_INFO("PT_Init OK! FreeMem after: %ld", FreeMem());

    ok = run(ctx);

    CLOG_INFO("Calling PT_Shutdown...");
    PT_Shutdown(ctx);
    CLOG_INFO("PT_Shutdown OK. FreeMem: %ld", FreeMem());
    CLOG_INFO(ok ? "=== test_init_only PASSED ==="
                 : "=== test_init_only FAILED ===");
    clog_shutdown();

    Delay(60, &ticks);  /* brief pause so the log flushes */
    return ok ? 0 : 1;
}
