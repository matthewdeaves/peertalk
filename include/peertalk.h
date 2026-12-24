/*
 * peertalk.h -- PeerTalk LAN peer-to-peer SDK
 *
 * C89-compatible public header. No stdint.h, no bool.
 * Include this single header to use the SDK.
 *
 * Threading model: PeerTalk is NOT thread-safe. All PT_* functions
 * must be called from a single thread (the main loop). Do not call
 * PT_Poll(), PT_Send(), or callback registration from different threads.
 *
 * Do not call PT_Poll() from inside a callback. PT_Shutdown() may be
 * called from one: it takes effect when the PT_ call that ran the
 * callback returns, so do not use ctx afterwards, and do not quit the
 * application from inside that same callback.
 *
 * Peer pointers: a PT_Peer * stays good until the PT_OnPeerLost callback for
 * it returns (or PT_Shutdown). After that its slot may be given to another
 * machine, so drop every copy you kept. A disconnect does not lose a peer.
 *
 * Every other pointer a callback is given (message data, error description)
 * is valid only until the callback returns. Copy what you want to keep.
 *
 * Payloads are sent as the bytes you give, with no conversion. 68k and PPC
 * Macs are big-endian; Intel and ARM machines are little-endian. Pick one
 * order for every number you send, and build or read it byte by byte (or
 * with htons/htonl). Do not send structs as they lie in memory.
 */

#ifndef PEERTALK_H
#define PEERTALK_H

#include <stddef.h> /* size_t */

#ifdef __cplusplus
extern "C" {
#endif

/* ------------------------------------------------------------------ */
/* Opaque types                                                        */
/* ------------------------------------------------------------------ */

typedef struct PT_Context PT_Context;
typedef struct PT_Peer    PT_Peer;

/* ------------------------------------------------------------------ */
/* Enums                                                               */
/* ------------------------------------------------------------------ */

/* What a call returns. PT_OK from a send means the message was accepted,
   not that the other end has it. */
typedef enum {
    PT_OK = 0,
    PT_ERR_INIT,          /* no memory or no network at start-up, or a port
                             is taken; the log says which */
    PT_ERR_NOT_CONNECTED, /* PT_Send: no connection to this peer.
                             PT_Connect: the peer is already connected */
    PT_ERR_SEND_FAILED,   /* the network would not take it: the link is
                             broken or not keeping up, or a fast message is
                             over 1400 bytes */
    PT_ERR_INVALID_ARG,   /* NULL, a name over 31 bytes, a reserved message
                             type, or PT_Connect to a lost peer */
    PT_ERR_NO_ROOM        /* reliable message over PT_MAX_MESSAGE_SIZE, or
                             (PT_OnError) no free peer slot */
} PT_Status;

typedef enum {
    PT_PEER_DISCOVERED,
    PT_PEER_CONNECTED,
    PT_PEER_DISCONNECTED
} PT_PeerState;

typedef enum {
    PT_FAST,
    PT_RELIABLE
} PT_Transport;

typedef enum {
    PT_QUIT,            /* either side disconnected, or the peer shut down */
    PT_TIMEOUT,         /* nothing heard for 8 s (20 s if fast messages
                           still arrive) */
    PT_DISCONNECT_ERROR /* the link broke, or could not keep up */
} PT_DisconnectReason;

/* ------------------------------------------------------------------ */
/* Callback typedefs                                                   */
/* ------------------------------------------------------------------ */

typedef void (*PT_PeerCallback)(
    PT_Peer *peer,
    void *user_data
);

typedef void (*PT_DisconnectCallback)(
    PT_Peer *peer,
    PT_DisconnectReason reason,
    void *user_data
);

typedef void (*PT_MessageCallback)(
    PT_Peer *peer,
    const void *data,
    size_t len,
    void *user_data
);

/* peer is NULL when the error is not about one (no free slot). */
typedef void (*PT_ErrorCallback)(
    PT_Peer *peer,
    PT_Status error,
    const char *description,
    void *user_data
);

/* ------------------------------------------------------------------ */
/* Lifecycle (2)                                                       */
/* ------------------------------------------------------------------ */

/* The name is what other machines show: at most 31 bytes, copied; an empty
   one (here or in PT_SetName) is replaced with "peer". One context per
   application, one application using PeerTalk per machine. All memory is
   taken here. PeerTalk logs through the logging library it is built with;
   initialise that first to see why a call failed (see
   docs/troubleshooting.md). */
/* On MacTCP and Open Transport, call PT_Shutdown on every way out of the
   application once PT_Init has succeeded, ExitToShell included: streams and
   endpoints left open keep calling into memory that is gone. There is no
   exit handler to do it for you. PT_Shutdown tells the other machines this
   one is leaving, fires no callbacks and frees ctx. */
PT_Status PT_Init(PT_Context **ctx, const char *name);
void      PT_Shutdown(PT_Context *ctx);

/* ------------------------------------------------------------------ */
/* Discovery (2)                                                       */
/* ------------------------------------------------------------------ */

/* Announces this machine every 2 s and listens for others on the local
   subnet, and accepts their connections. A peer that is not connected is
   lost after 15 s without an announcement, or at once when it shuts down.
   PT_StopDiscovery only stops announcing: it still listens, and others will
   drop this machine after 15 s unless connected to it. */
PT_Status PT_StartDiscovery(PT_Context *ctx);
void      PT_StopDiscovery(PT_Context *ctx);

/* ------------------------------------------------------------------ */
/* Connections (5)                                                     */
/* ------------------------------------------------------------------ */

/* PT_Disconnect and PT_DisconnectAll do not block. What is queued, then a
   goodbye, is sent in the background by later PT_Poll calls, for up to 8 s.
   PT_Shutdown is abortive, so after a disconnect keep calling PT_Poll for a
   moment (half a second on a healthy LAN) before shutting down.
   PT_OnDisconnected fires with PT_QUIT before PT_Disconnect returns.

   PT_Connect only starts the dial: PT_OnConnected reports success,
   PT_OnError failure (after 15 s at the latest). PT_OK also means a dial is
   already under way. On a connected peer it does nothing and returns
   PT_ERR_NOT_CONNECTED. */
PT_Status PT_Connect(PT_Context *ctx, PT_Peer *peer);
void      PT_Disconnect(PT_Context *ctx, PT_Peer *peer);
void      PT_DisconnectAll(PT_Context *ctx);

/* Deterministic mesh-connect direction. Returns 1 if THIS node is the one that
   should PT_Connect to `peer` (this node has the lower IP), or 0 if it should
   instead wait to receive `peer`'s incoming connection (peer has the lower IP
   and will dial). In a full-mesh app, gate every PT_Connect with this so each
   pair is dialed from exactly ONE side: no two peers ever connect to each other
   simultaneously, which eliminates the simultaneous-connect tiebreaker race by
   construction. The lower-IP initiator matches the tiebreaker's own
   "lower-IP-dialed connection wins" rule, so the two are consistent. The
   listening side needs no discovery of the initiator -- accept is passive --
   and the initiator's normal reconnect-on-failure covers transient drops. */
int       PT_ShouldInitiate(const PT_Context *ctx, const PT_Peer *peer);

/* Automatic full-mesh maintenance. When enabled, PeerTalk keeps a TCP
   connection open to every peer it has discovered, without the app calling
   PT_Connect at all: each poll it dials any discovered-but-unconnected peer
   for which this node is the designated initiator (PT_ShouldInitiate), and
   re-dials after a drop. So a pair does not race, and the mesh self-heals.
   If no link has come after 10 s the higher IP dials as well, in case the
   lower one cannot reach it (a firewall that refuses inbound TCP).

   This is the topology layer any full-mesh LAN app needs (the app decides
   WHEN to play and WHO is who; PeerTalk decides who is connected to whom).
   It is opt-in and composes with the primitives: an app wanting a different
   topology (e.g. a star/host model) simply leaves it off and calls PT_Connect
   itself. Enable once after PT_Init; PT_StartDiscovery still gates which peers
   become known. enable=0 turns it off (existing connections are left intact;
   use PT_Disconnect/PT_DisconnectAll to tear them down). */
void      PT_EnableAutoMesh(PT_Context *ctx, int enable);

/* ------------------------------------------------------------------ */
/* Messaging (3)                                                       */
/* ------------------------------------------------------------------ */

/* The largest reliable message, the same between any two peers: a 4 MB
   Mac has to be able to receive it. PT_Send and PT_Broadcast refuse a
   longer one with PT_ERR_NO_ROOM and queue nothing. Fast messages are
   limited to 1400 bytes; a longer one is refused with
   PT_ERR_SEND_FAILED. */
#define PT_MAX_MESSAGE_SIZE 4096

/* type is yours to choose, 0 to 253. 254 and 255 are PeerTalk's own:
   registering one does nothing and sending one returns PT_ERR_INVALID_ARG.
   PT_RELIABLE (TCP) arrives whole and in order. PT_FAST (UDP) may be lost
   or arrive out of order. A type you never register is PT_RELIABLE. It is
   the sender's registration that counts, and a message arriving with no
   PT_OnMessage callback for its type is dropped silently. */
void      PT_RegisterMessage(PT_Context *ctx, unsigned char type,
                             PT_Transport transport);

/* To one connected peer. data is copied or sent before the call returns. If
   the peer stops keeping up and the send queue fills, the link is dropped
   rather than a reliable message lost. */
PT_Status PT_Send(PT_Context *ctx, PT_Peer *peer,
                  unsigned char type, const void *data, size_t len);

/* PT_Send to every connected peer (not to peers only discovered). PT_OK if
   at least one took it, or if none is connected; PT_ERR_SEND_FAILED if none
   took it. Not the same as PT_SendUDPBroadcast or PT_DebugSend below. */
PT_Status PT_Broadcast(PT_Context *ctx, unsigned char type,
                       const void *data, size_t len);

/* ------------------------------------------------------------------ */
/* Event loop (1)                                                      */
/* ------------------------------------------------------------------ */

/* Does all the work and runs all the callbacks. Call it on every pass of
   your main loop: on a classic Mac nothing moves between calls, and a peer
   silent for 8 s is dropped. */
void PT_Poll(PT_Context *ctx);

/* ------------------------------------------------------------------ */
/* Callback registration (6)                                           */
/* ------------------------------------------------------------------ */

void PT_OnPeerDiscovered(PT_Context *ctx, PT_PeerCallback cb,
                         void *user_data);

void PT_OnPeerLost(PT_Context *ctx, PT_PeerCallback cb,
                   void *user_data);

void PT_OnConnected(PT_Context *ctx, PT_PeerCallback cb,
                    void *user_data);

void PT_OnDisconnected(PT_Context *ctx, PT_DisconnectCallback cb,
                       void *user_data);

void PT_OnMessage(PT_Context *ctx, unsigned char type,
                  PT_MessageCallback cb, void *user_data);

void PT_OnError(PT_Context *ctx, PT_ErrorCallback cb,
                void *user_data);

/* ------------------------------------------------------------------ */
/* Configuration (1)                                                   */
/* ------------------------------------------------------------------ */

/* As for PT_Init. Others see the new name at the next announcement. */
PT_Status PT_SetName(PT_Context *ctx, const char *name);

/* ------------------------------------------------------------------ */
/* Peer info (7)                                                       */
/* ------------------------------------------------------------------ */

/* Every peer known, connected or not: at most 32 on Mac OS X and POSIX, 7
   on classic Macs and Carbon (fewer when short of memory, never under 2).
   Index 0 to count-1, NULL outside that; an index is not a lasting handle,
   as it moves when a peer is lost. */
int              PT_GetPeerCount(const PT_Context *ctx);
PT_Peer         *PT_GetPeer(PT_Context *ctx, int index);

/* PT_PeerName and PT_PeerAddress return the peer's own strings: they last
   as long as the peer, and the name may change when it is announced again.
   The name is "" for a peer that connected before being discovered.
   PT_LocalAddress uses one static buffer, overwritten by the next call. */
const char      *PT_PeerName(const PT_Peer *peer);
const char      *PT_PeerAddress(const PT_Peer *peer);
const char      *PT_LocalAddress(const PT_Context *ctx);

/* Your own datagram, as it is, to every machine on the subnet. It is not a
   PeerTalk message: PT_OnMessage never sees it and you read it with your own
   socket. Do not use ports 7353 to 7355. */
PT_Status        PT_SendUDPBroadcast(PT_Context *ctx, unsigned short port,
                                     const void *data, size_t len);

PT_PeerState     PT_GetPeerState(const PT_Peer *peer);

/* Position by IP address among this machine and its connected peers, lowest
   first, from 0; NULL asks for this machine's. -1 if peer is not connected.
   Machines agree once all are connected to each other. */
int              PT_GetPeerRank(const PT_Context *ctx,
                                const PT_Peer *peer);

/* ------------------------------------------------------------------ */
/* Debug broadcast (3)                                                 */
/* ------------------------------------------------------------------ */

/* Log lines broadcast on the subnet for another machine to read (port 0
   means 7356). PT_DebugSend adds "[name@address] " and a newline, cuts the
   line to fit 255 bytes, and does nothing unless enabled. Peers do not
   receive it as a message. */
PT_Status PT_EnableDebugBroadcast(PT_Context *ctx, unsigned short port);
void      PT_DebugSend(PT_Context *ctx, const char *msg, size_t len);
void      PT_DisableDebugBroadcast(PT_Context *ctx);

#ifdef __cplusplus
}
#endif

#endif /* PEERTALK_H */
