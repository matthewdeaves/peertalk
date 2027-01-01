/*
 * pt_mac.h -- what the Classic Mac platform layer and its network backends
 * agree on.
 */

#ifndef PT_MAC_H
#define PT_MAC_H

/* What the MacTCP backend takes for its two UDP streams when it has to use
   the application heap.  pt_mactcp.c checks this against the real size. */
#define PT_MACTCP_UDP_BYTES 24576L

/* A program forced to quit, or ended by its debugger, leaves through
   ExitToShell and never reaches PT_Shutdown; the driver would then call into
   memory that is gone.  Between these two calls PeerTalk shuts itself down
   on the way out.  Not on Carbon, which has no trap patches. */
void pt_mac_leave_watch(PT_Context_Internal *ctx);
void pt_mac_leave_unwatch(void);

#endif
