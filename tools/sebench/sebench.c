/* What an empty PT_Poll costs on a Mac, and how long the calls that open and
   close hold it: run on a Mac SE or its emulator. The answer is written beside
   the program, in "PeerTalk Bench Report". */

#include <Devices.h>
#include <Events.h>
#include <Quickdraw.h>
#include <stdio.h>
#include "peertalk.h"

#define POLLS 600

/* A call that held the machine since `from`, in ms (to the tick) */
static void held(FILE *out, const char *what, unsigned long from)
{
    fprintf(out, "%s held %lu ms\n", what, (TickCount() - from) * 16667UL / 1000);
}

static void time_polls(FILE *out, const char *what, PT_Context *ctx)
{
    unsigned long from = TickCount();
    int i;

    for (i = 0; i < POLLS; i++) PT_Poll(ctx);
    fprintf(out, "%s: %lu us a poll\n", what,
            (TickCount() - from) * 16667UL / POLLS);
}

int main(void)
{
    PT_Context *ctx = NULL;
    PT_Status status;
    unsigned long from;
    FILE *out;

    /* PT_Shutdown may yield with SystemTask, which saves and restores the
       current port: a Mac program has to set QuickDraw up before that. */
    InitGraf(&qd.thePort);
    out = fopen("PeerTalk Bench Report", "w");
    if (!out) return 1;
    /* MacTCP loading itself, which only a program's first user of it pays */
    {
        short ref;

        from = TickCount();
        if (OpenDriver("\p.IPP", &ref) == noErr) held(out, "MacTCP's driver", from);
    }
    from = TickCount();
    status = PT_Init(&ctx, "Bench");
    held(out, "PT_Init", from);
    if (status != PT_OK) {
        fprintf(out, "PT_Init failed: %d\n", (int)status);
    } else {
        time_polls(out, "idle", ctx);
        from = TickCount();
        status = PT_StartDiscovery(ctx);
        held(out, "PT_StartDiscovery", from);
        if (status != PT_OK) fprintf(out, "PT_StartDiscovery failed\n");
        time_polls(out, "discovery on", ctx);
        from = TickCount();
        PT_StopAnnouncing(ctx);
        held(out, "PT_StopAnnouncing", from);
        from = TickCount();
        PT_Shutdown(ctx);
        held(out, "PT_Shutdown", from);
    }
    fclose(out);
    return 0;
}
