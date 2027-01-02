/*
 * peertalk_server.h -- for a server on Linux: one program that is a machine
 * of several PeerTalk programs at once, one context each, on one network
 * interface.  A game needs only peertalk.h.
 *
 * Link the CMake target peertalk_server in place of peertalk.  Call
 * PT_ServerOpen, then for each program served PT_Init, PT_SetAppID with its
 * name and PT_StartDiscovery (without it a context hears nobody).  Each context sees only the machines that run its program;
 * the others are left alone.  Everything else is peertalk.h.
 *
 * The loop:
 *
 *     n = PT_ServerWatch(fds, max, &timeout);     what should wake you
 *     poll(fds, n, timeout);
 *     PT_ServerReceive();                         then PT_Poll each context
 */
#ifndef PEERTALK_SERVER_H
#define PEERTALK_SERVER_H

#include <poll.h>

#include "peertalk.h"

#define PT_SERVER_CONTEXTS 8    /* one PT_Init more is PT_ERR_NO_ROOM */
#define PT_SERVER_CALLS    8    /* connections taken a second from one
                                   address; more are closed unread */

/* Open PeerTalk's three ports on this interface only.  PT_ERR_INVALID_ARG:
   no such interface.  PT_ERR_NO_NETWORK: it has no IPv4 address.
   PT_ERR_PORT_TAKEN or PT_ERR_INIT: a port would not open.
   PT_ERR_ALREADY_RUNNING: open already.  The log says more. */
PT_MUST_CHECK PT_Status PT_ServerOpen(const char *interface_name);

/* After every context's PT_Shutdown. */
void PT_ServerClose(void);

/* NULL while the ports are open; else why not, in words a person can act on.
   Valid until the next PT_ServerReceive. */
const char *PT_ServerClosed(void);

/* Fill fds with what should wake the loop and return how many; max is at
   least 3.  *timeout_ms, which may be -1, is lowered while something waits to
   be written or a connection is closing. */
int PT_ServerWatch(struct pollfd *fds, int max, int *timeout_ms);

/* Hand every waiting datagram and connection to the context it belongs to.
   Reopens the ports when the interface has been made anew.  Call it before
   PT_Poll, so that a machine that says it is leaving has quit. */
void PT_ServerReceive(void);

/* Stop reading from one machine (peer), or from all of a context's (peer
   NULL): their links fill and they slow down.  The two are kept apart:
   unmuting the context leaves a muted machine muted.

   A machine's mute ends when you call this with muted 0, and with its link:
   the next link is read.  It needs a link, so for a machine with none this
   does nothing.  A machine muted on its own looks silent: it is dropped after
   8 s (20 s while its fast messages arrive), so keep the mute shorter.

   peer NULL mutes the whole context, until muted 0: use it while you do not
   call PT_Poll. */
void PT_ServerMute(PT_Context *ctx, const PT_Peer *peer, int muted);

/* Called as PeerTalk notes a machine running another program than this
   context's: nonzero says "that one is served", and no "Ignoring" line is
   logged.  It must not call PeerTalk.  cb NULL ends it. */
typedef int (*PT_OtherAppCallback)(const char *app_id, void *user_data);
void PT_OnOtherApp(PT_Context *ctx, PT_OtherAppCallback cb, void *user_data);

#endif /* PEERTALK_SERVER_H */
