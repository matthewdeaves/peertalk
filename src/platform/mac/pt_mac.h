/*
 * pt_mac.h -- what the Classic Mac platform layer and its network backends
 * agree on.
 */

#ifndef PT_MAC_H
#define PT_MAC_H

#include <Processes.h>

/* What the MacTCP backend takes for its two UDP streams when it has to use
   the application heap.  pt_mactcp.c checks this against the real size. */
#define PT_MACTCP_UDP_BYTES 24576L

/* A program forced to quit, or ended by its debugger, leaves through
   ExitToShell and never reaches PT_Shutdown; the driver would then call into
   memory that is gone.  Between these two calls PeerTalk shuts itself down
   on the way out.  Not on Carbon, which has no trap patches. */
void pt_mac_leave_watch(PT_Context_Internal *ctx);
void pt_mac_leave_unwatch(void);

/* What ends the program's WaitNextEvent sleep early (System 7 and later).
   An ASR or a notifier may call pt_mac_wake: it reads nothing but what it is
   given, as code at interrupt time on a 68k must. */
typedef struct {
    ProcessSerialNumber psn;
    char can;
} PT_Wake;

void pt_mac_wake_init(PT_Wake *w);
void pt_mac_wake(const PT_Wake *w);

#endif
