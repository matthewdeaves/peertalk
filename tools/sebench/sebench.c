/* What an empty PT_Poll costs on a Mac: run on a Mac SE or its emulator.
   The answer is written beside the program, in "PeerTalk Bench Report". */

#include <Events.h>
#include <stdio.h>
#include "peertalk.h"

#define POLLS 600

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
    FILE *out = fopen("PeerTalk Bench Report", "w");

    if (!out) return 1;
    status = PT_Init(&ctx, "Bench");
    if (status != PT_OK) {
        fprintf(out, "PT_Init failed: %d\n", (int)status);
    } else {
        time_polls(out, "idle", ctx);
        PT_StartDiscovery(ctx);
        time_polls(out, "discovery on", ctx);
        PT_Shutdown(ctx);
    }
    fclose(out);
    return 0;
}
