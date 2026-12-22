/*
 * pt_mac.h -- what the Classic Mac platform layer and its network backends
 * agree on.
 */

#ifndef PT_MAC_H
#define PT_MAC_H

/* What the MacTCP backend takes for its two UDP streams when it has to use
   the application heap.  pt_mactcp.c checks this against the real size. */
#define PT_MACTCP_UDP_BYTES 16384L

#endif
