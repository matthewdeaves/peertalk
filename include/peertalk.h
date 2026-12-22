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

typedef enum {
    PT_OK = 0,
    PT_ERR_INIT,
    PT_ERR_NOT_CONNECTED,
    PT_ERR_SEND_FAILED,
    PT_ERR_INVALID_ARG,
    PT_ERR_NO_ROOM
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
    PT_QUIT,
    PT_TIMEOUT,
    PT_DISCONNECT_ERROR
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

typedef void (*PT_ErrorCallback)(
    PT_Peer *peer,
    PT_Status error,
    const char *description,
    void *user_data
);

/* ------------------------------------------------------------------ */
/* Lifecycle (2)                                                       */
/* ------------------------------------------------------------------ */

/* An empty name (here or in PT_SetName) is replaced with "peer". */
/* On MacTCP and Open Transport, call PT_Shutdown on every way out of the
   application once PT_Init has succeeded, ExitToShell included: streams and
   endpoints left open keep calling into memory that is gone. There is no
   exit handler to do it for you. */
PT_Status PT_Init(PT_Context **ctx, const char *name);
void      PT_Shutdown(PT_Context *ctx);

/* ------------------------------------------------------------------ */
/* Discovery (2)                                                       */
/* ------------------------------------------------------------------ */

PT_Status PT_StartDiscovery(PT_Context *ctx);
void      PT_StopDiscovery(PT_Context *ctx);

/* ------------------------------------------------------------------ */
/* Connections (5)                                                     */
/* ------------------------------------------------------------------ */

/* PT_Disconnect and PT_DisconnectAll do not block. What is queued, then a
   goodbye, is sent in the background by later PT_Poll calls, for up to 8 s.
   PT_Shutdown is abortive, so after a disconnect keep calling PT_Poll for a
   moment (half a second on a healthy LAN) before shutting down. */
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
   limited to 1400 bytes. */
#define PT_MAX_MESSAGE_SIZE 4096

void      PT_RegisterMessage(PT_Context *ctx, unsigned char type,
                             PT_Transport transport);

PT_Status PT_Send(PT_Context *ctx, PT_Peer *peer,
                  unsigned char type, const void *data, size_t len);

PT_Status PT_Broadcast(PT_Context *ctx, unsigned char type,
                       const void *data, size_t len);

/* ------------------------------------------------------------------ */
/* Event loop (1)                                                      */
/* ------------------------------------------------------------------ */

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

PT_Status PT_SetName(PT_Context *ctx, const char *name);

/* ------------------------------------------------------------------ */
/* Peer info (7)                                                       */
/* ------------------------------------------------------------------ */

int              PT_GetPeerCount(const PT_Context *ctx);
PT_Peer         *PT_GetPeer(PT_Context *ctx, int index);
const char      *PT_PeerName(const PT_Peer *peer);
/* PT_PeerAddress returns the peer's own string: it lasts as long as the
   peer. PT_LocalAddress uses one static buffer. */
const char      *PT_PeerAddress(const PT_Peer *peer);
const char      *PT_LocalAddress(const PT_Context *ctx); /* static buf, valid until next call */
PT_Status        PT_SendUDPBroadcast(PT_Context *ctx, unsigned short port,
                                     const void *data, size_t len);
PT_PeerState     PT_GetPeerState(const PT_Peer *peer);
int              PT_GetPeerRank(const PT_Context *ctx,
                                const PT_Peer *peer);   /* NULL = local rank */

/* ------------------------------------------------------------------ */
/* Debug broadcast (3)                                                 */
/* ------------------------------------------------------------------ */

PT_Status PT_EnableDebugBroadcast(PT_Context *ctx, unsigned short port);
void      PT_DebugSend(PT_Context *ctx, const char *msg, size_t len);
void      PT_DisableDebugBroadcast(PT_Context *ctx);

#ifdef __cplusplus
}
#endif

#endif /* PEERTALK_H */
