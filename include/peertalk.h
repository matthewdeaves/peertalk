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
 * Do not call PT_Poll() from inside a callback (it does nothing there but
 * log an error). PT_Shutdown() may be called from one: it takes effect when
 * the PT_ call that ran the callback returns, so do not use ctx afterwards,
 * and do not quit the application from inside that same callback.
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

/* No machine knows more peers than this (a classic Mac, 15). */
#define PT_MAX_PEERS 32

/* GCC and clang then name every call whose answer a program drops. */
#ifdef __GNUC__
#define PT_MUST_CHECK __attribute__((warn_unused_result))
#else
#define PT_MUST_CHECK
#endif

/* ------------------------------------------------------------------ */
/* Enums                                                               */
/* ------------------------------------------------------------------ */

/* What a call returns. PT_OK from a send means the message was accepted,
   not that the other end has it. */
typedef enum {
    PT_OK = 0,
    PT_ERR_INIT,          /* PeerTalk could not start or listen, for a cause
                             with no code of its own below; the log says */
    PT_ERR_NOT_CONNECTED, /* PT_Send: no connection to this peer */
    PT_ERR_SEND_FAILED,   /* a send: the link is broken, or there is no
                             network */
    PT_ERR_INVALID_ARG,   /* NULL, a name over 31 bytes, a reserved message
                             type, PT_Connect to a lost peer, or an identity
                             PT_SetAppID will not take */
    PT_ERR_NO_ROOM,       /* no free connection for a dial, here or (PT_OnError)
                             at the far end, or (PT_OnError) no free peer slot */
    PT_ERR_QUEUE_FULL,    /* a send: nothing was taken and nothing is wrong
                             with the link.  Try later, after PT_Poll */
    PT_ERR_DIAL_FAILED,   /* (PT_Connect, PT_OnError) a dial failed */
    PT_ERR_SLOW_QUIT,     /* (PT_OnError, classic Mac) a warning at the first
                             PT_Poll: PT_Shutdown may wait for the network */
    PT_ERR_NO_MEMORY,     /* PT_Init: not enough memory */
    PT_ERR_NO_NETWORK,    /* PT_Init, classic Mac: no network driver, or no
                             address */
    PT_ERR_PORT_TAKEN,    /* PT_Init, PT_StartDiscovery: another program has
                             one of PeerTalk's ports */
    PT_ERR_ALREADY_RUNNING, /* PT_Init: this program has a context already */
    PT_ERR_TOO_LONG       /* a message over PT_MAX_MESSAGE_SIZE (reliable) or
                             PT_MAX_FAST_SIZE (fast), to send or (PT_OnError)
                             received.  Sending it again will not help */
} PT_Status;

/* One plain sentence for a status, for a person to read; "Unknown error" for a
   number that is none. Never NULL. The sentences are linked into a program
   only if it calls this. */
const char *PT_ErrorString(PT_Status status);

typedef enum {
    PT_PEER_DISCOVERED,   /* known and not connected, even if a dial is under
                             way or has failed: never connected, or heard
                             announcing again since the link went */
    PT_PEER_CONNECTED,    /* PT_Send works */
    PT_PEER_DISCONNECTED  /* the link has just gone.  The peer's next
                             announcement (usually within 2 s) makes it
                             DISCOVERED again, with no callback, so note who
                             dropped out in PT_OnDisconnected.  Also what a
                             NULL peer gives */
} PT_PeerState;

typedef enum {
    PT_FAST,
    PT_RELIABLE
} PT_Transport;

typedef enum {
    PT_QUIT,            /* either side disconnected, or the peer shut down */
    PT_TIMEOUT,         /* nothing heard for 8 s (20 s if fast messages
                           still arrive) */
    PT_DISCONNECT_ERROR /* the link broke */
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
    unsigned char type,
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
/* Lifecycle                                                           */
/* ------------------------------------------------------------------ */

/* The name is what other machines show: at most 31 bytes, copied; an empty
   one (here or in PT_SetName) is replaced with "peer". One context per
   application, one application using PeerTalk per machine. All memory is
   taken here: on a classic Mac allocate what your application must have
   before this call, as PeerTalk sizes itself from what is left. A call that
   fails sets *ctx to NULL. PeerTalk logs through the logging library it is
   built with; initialise that first to see why a call failed (see
   docs/troubleshooting.md).

   On a classic Mac (not Carbon) call InitGraf(&qd.thePort) first, as any
   program with a window does. PeerTalk gives the system time while it quits,
   and without InitGraf the system reads a pointer that was never set: on a
   68000 that can be a bomb. A Retro68 CONSOLE program has called it once it
   has printed something. */

/* The release is in the linked name, so that a program built from objects of
   two releases does not link (and does not jump into nothing when run). */
#define PT_Init PT_Init_3_0
PT_MUST_CHECK PT_Status PT_Init(PT_Context **ctx, const char *name);

/* PT_Shutdown tells the other machines this one is leaving, fires no
   callbacks and frees ctx. The others report it as PT_QUIT and drop whatever
   of yours they have not read yet. It says so in one datagram before it
   drops the links: a machine that loses that one may see its link end as
   PT_DISCONNECT_ERROR instead.

   On MacTCP and Open Transport streams and endpoints left open keep calling
   into memory that is gone, so call it on every way out. A program forced to
   quit, or one that calls ExitToShell itself, is caught: PeerTalk patches
   that trap and shuts down on the way through. Not on Carbon, which has no
   trap patches: there, call it yourself. */
void      PT_Shutdown(PT_Context *ctx);

/* ------------------------------------------------------------------ */
/* Discovery                                                           */
/* ------------------------------------------------------------------ */

/* Announces this machine every 2 s and listens for others on the local
   subnet, and accepts their connections. A peer that is not connected is
   lost after 15 s without an announcement, or at once when it shuts down.
   PT_StopAnnouncing does only that: we still listen, and others will drop
   this machine after 15 s unless connected to it. It also ends the healing
   of the mesh: once both ends have stopped, a link cut for more than 15 s
   does not come back until one of them starts again. PT_Shutdown needs no
   call to it first. To close a lobby while a game runs, PT_Disconnect
   whoever connects, in on_connected: he does not dial straight back.
   Nothing is reported, and no connection accepted, before
   PT_StartDiscovery.

   PT_OK means the ports are open and announcing has begun. It does not mean
   the network is up: an announcement that cannot be sent is logged (at most
   once a minute) and the next one goes out as usual, so peers appear when
   the network does.

   PT_ERR_PORT_TAKEN means another program has one of the ports (the log
   says which), PT_ERR_INIT that one could not be opened for another
   cause. Announcing has begun all the same, and PT_Poll asks for the port
   again every 5 s. So tell the user; once PT_IsListening returns 1, remove
   your message. To give up instead, call PT_Shutdown.

   This call finds peers. It does not connect to them: call PT_Connect, or
   PT_EnableAutoMesh. */
PT_MUST_CHECK PT_Status PT_StartDiscovery(PT_Context *ctx);

/* 1 once PT_StartDiscovery has all its ports, else 0. */
int       PT_IsListening(const PT_Context *ctx);
/* Stop announcing this machine. Links stay, and others are still heard. */
void      PT_StopAnnouncing(PT_Context *ctx);

/* Say which program this is, so that other PeerTalk programs on the network
   are left alone: the normal way. Call it before PT_StartDiscovery. app_id is
   copied, at most PT_APP_ID_MAX bytes; put your protocol version in it
   ("chess 2") if builds that speak differently should not meet. NULL or ""
   sets none. PT_ERR_INVALID_ARG,
   logged, if it is too long or discovery has begun: look, or a long identity
   leaves the program with none.

   Peers whose identity differs, "none" included, are not reported or dialled,
   and their connections are refused.

   The refusal goes by announcements; a connection carries no identity. A
   program that has just started may accept one from another program before
   hearing it announce, and drops it when it does (within 2 s). The other
   program only tries if this address was running its own kind of program
   moments ago. */
#define PT_APP_ID_MAX 15
PT_MUST_CHECK PT_Status PT_SetAppID(PT_Context *ctx, const char *app_id);

/* ------------------------------------------------------------------ */
/* Connections                                                         */
/* ------------------------------------------------------------------ */

/* PT_Disconnect and PT_DisconnectAll do not block. What is queued, then a
   goodbye, is sent in the background by later PT_Poll calls, for up to 8 s.
   PT_Shutdown is abortive, so before it leave with PT_Leave.
   PT_OnDisconnected fires with PT_QUIT before PT_Disconnect returns. On a
   peer that is not connected PT_Disconnect does nothing, save that a dial
   which has connected and not yet heard the far end is dropped, with no
   callback.

   A disconnect holds under auto-mesh. Neither machine's auto-mesh dials
   the other again until its own app calls PT_Connect for that peer or
   PT_EnableAutoMesh(ctx, 1), or the peer is lost and found again. (The
   machine with the higher address then dials after 10 s if the other has
   not.) It is not a block: a link the other machine makes is still
   accepted, and a peer found later is dialled as usual.

   PT_Connect only starts the dial: PT_OnConnected reports success,
   PT_OnError failure. It succeeds when the far end has been heard on the
   link. A far end
   that takes the call and closes without a word (it has no free link, or
   has stopped answering) is a failed dial, and neither PT_OnConnected nor
   PT_OnDisconnected runs. It is PT_ERR_NO_ROOM where the far end said it
   is full, PT_ERR_DIAL_FAILED otherwise. After such a dial auto-mesh waits
   2 s before the next, then twice as long each time up to 60 s, until a
   link to that peer is heard from; PT_Connect dials at once. A call can be
   refused while the far end is taking others, so after PT_OnError with
   PT_ERR_DIAL_FAILED an app that dials by itself may call PT_Connect again
   after some seconds. A dial is
   given up after 15 s; one asked for while the last link to that peer is
   still closing waits for that first (up to 8 s more). PT_OK also means a
   dial is already under way, or the peer is already connected (then nothing
   is done and nothing fires). Any other status means no dial was started.

   A classic Mac knows up to 15 peers and links up to 8 of them (eight
   players and a server; fewer with little memory), whichever it heard
   first. With every link taken PT_Connect returns PT_ERR_NO_ROOM,
   auto-mesh leaves the rest alone and a ninth caller is refused. Other
   machines know up to PT_MAX_PEERS, so size an array indexed by
   PT_GetPeerCount with that. */
PT_MUST_CHECK PT_Status PT_Connect(PT_Context *ctx, PT_Peer *peer);
void      PT_Disconnect(PT_Context *ctx, PT_Peer *peer);
void      PT_DisconnectAll(PT_Context *ctx);

/* To leave: stops auto-mesh, disconnects all and returns 1 while a link is
   still closing.  So a program ends with

       while (PT_Leave(ctx)) PT_Poll(ctx);
       PT_Shutdown(ctx);

   At once on a healthy LAN; a machine that is frozen or gone holds the loop
   8 s at the most.  What PT_Send took is sent first, then the goodbye. */
int       PT_Leave(PT_Context *ctx);

/* 1 while a link you closed is still sending what was queued on it, or its
   goodbye, or waiting for the far end to close too; else 0. */
int       PT_IsClosing(const PT_Context *ctx);

/* ------------------------------------------------------------------ */
/* Who dials whom                                                      */
/* ------------------------------------------------------------------ */

/* 1 if this machine is the one of the pair that should dial peer: the one
   with the lower IP address. Call PT_Connect only when this is 1 and no two
   machines dial each other at once. (If they do, both keep the link that the
   lower address dialled, so nothing breaks.) Auto-mesh does this for you. */
int       PT_ShouldInitiate(const PT_Context *ctx, const PT_Peer *peer);

/* Automatic full-mesh maintenance. When enabled, PeerTalk keeps a TCP
   connection open to every peer it has discovered, without the app calling
   PT_Connect at all: every 2 s, in PT_Poll, it dials each discovered peer it
   is not connected to and for which this node is the designated initiator
   (PT_ShouldInitiate), and so re-dials after a drop. A pair does not race,
   and the mesh self-heals.
   If no link has come after 10 s the higher IP dials as well, in case the
   lower one cannot reach it (a firewall that refuses inbound TCP).

   This is the topology layer any full-mesh LAN app needs (the app decides
   WHEN to play and WHO is who; PeerTalk decides who is connected to whom).
   It dials the peers discovery knows: after PT_StopAnnouncing on both ends
   there are none within 15 s, and a lost link stays lost until
   PT_StartDiscovery is called again.

   It is opt-in and composes with the primitives: an app wanting a different
   topology (e.g. a star/host model) simply leaves it off and calls PT_Connect
   itself. Enable once after PT_Init; PT_StartDiscovery still gates which peers
   become known. enable=0 turns it off (existing connections are left intact;
   use PT_Disconnect/PT_DisconnectAll to tear them down). A dial that fails
   is tried again; its failures are reported to PT_OnError at most once a
   minute for each peer. A peer that either app disconnected is left alone,
   as said at PT_Disconnect; enable=1 ends that for every peer. */
void      PT_EnableAutoMesh(PT_Context *ctx, int enable);

/* ------------------------------------------------------------------ */
/* Messaging                                                           */
/* ------------------------------------------------------------------ */

/* The largest reliable message, the same between any two peers: a 4 MB
   Mac has to be able to receive it. PT_Send refuses a longer one with
   PT_ERR_TOO_LONG and queues nothing. */
#define PT_MAX_MESSAGE_SIZE 4096
/* The largest fast message, refused the same way. */
#define PT_MAX_FAST_SIZE    1400

/* type is yours to choose, 0 to 253. 254 and 255 are PeerTalk's own:
   registering one does nothing and sending one returns PT_ERR_INVALID_ARG.
   PT_RELIABLE (TCP) arrives whole and in order. PT_FAST (UDP) may be lost
   or arrive out of order. A type you never register is PT_RELIABLE. It is
   the sender's registration that counts, and a message arriving with no
   PT_OnMessage callback for its type is dropped silently. */
void      PT_RegisterMessage(PT_Context *ctx, unsigned char type,
                             PT_Transport transport);

/* To one connected peer. data is copied or sent before the call returns.
   PT_OK is not delivery: when PT_OnDisconnected fires, take anything sent
   lately as perhaps not arrived. peer must still be good: drop kept
   pointers in PT_OnPeerLost.

   Anything but PT_OK: the message is NOT sent. PeerTalk keeps no copy and
   will not try again, so look at the answer. A fast message can usually be
   let go, as the next one replaces it. A reliable one is yours to send
   again: keep it and offer it after a later PT_Poll, or, where one cannot
   be kept, note the peer, and from your main loop PT_Disconnect him,
   PT_Connect him, and when he is connected tell him everything, as you
   would somebody who has just come.

   PT_ERR_QUEUE_FULL: nothing was taken and the link is as it was. The peer
   takes data more slowly than it is sent, or on MacTCP the three fast
   datagrams that can be on their way at once are (so one fast message to
   each of more than three peers may miss some). Try later, after PT_Poll: a
   peer that has stopped altogether is dropped by the time-out.

   Reliable messages wait in a queue for each link. One of
   PT_MAX_MESSAGE_SIZE always fits an empty queue. It holds about 73 KB on
   Mac OS X and POSIX. A classic Mac sizes it from the memory free at
   PT_Init (the table in docs/details.md); with the least, a second long
   message sent before a PT_Poll may well be refused. */
PT_MUST_CHECK PT_Status PT_Send(PT_Context *ctx, PT_Peer *peer,
                  unsigned char type, const void *data, size_t len);

/* To everybody, send to each connected peer and use each answer; one full
   queue then holds up nobody:

       for (i = 0; i < PT_GetPeerCount(ctx); i++) {
           PT_Peer *peer = PT_GetPeer(ctx, i);

           if (PT_GetPeerState(peer) != PT_PEER_CONNECTED) continue;
           if (PT_Send(ctx, peer, type, data, len) != PT_OK) {
               ... keep it for this peer, as said above, or let a fast one go
           }
       } */

/* ------------------------------------------------------------------ */
/* Event loop                                                          */
/* ------------------------------------------------------------------ */

/* Does all the work and runs all the callbacks. Call it on every pass of
   your main loop: on a classic Mac nothing moves between calls, and a peer
   silent for 8 s is dropped. So never let more than 5 s pass between two
   calls, in menus and long loads too; a message waits until the next one.
   It never waits, so a loop with nothing else to
   do needs a pause of its own. Not from inside a callback: that call does
   nothing and logs an error, so a loop there that waits for a PeerTalk
   event never ends. */
void PT_Poll(PT_Context *ctx);

/* The pause between two polls for a program on Linux or Mac OS X. It sleeps
   until the network wants a PT_Poll, until input can be read (a descriptor
   such as 0, the keyboard; -1 for none), or for ms milliseconds, and never
   more than 1000, so that PT_Poll's timers are met. Returns 1 if input can
   be read, else 0; call PT_Poll after it either way.

   A classic Mac has no such call: WaitNextEvent is the pause. On System 7 or
   later PeerTalk ends that sleep early when bytes arrive on a link or a link
   ends, so a long sleep does not hold a reliable message. Over MacTCP a
   caller and a fast message still wait for the sleep to end. */
int PT_Wait(const PT_Context *ctx, int input, int ms);

/* ------------------------------------------------------------------ */
/* Callback registration                                               */
/* ------------------------------------------------------------------ */

/* Callbacks run inside PT_Poll, except where noted. One of each kind (one
   per type for messages): registering again replaces it, NULL removes it.
   Register before PT_StartDiscovery. */

/* A machine is here: it has announced itself, or connected to us. Said once
   for each, until PT_OnPeerLost: not again when its connection ends or a dial
   to it fails. Auto-mesh dials it again by itself; a program that does its own
   dialling calls PT_Connect again, after a pause.
   It always comes before PT_OnConnected, also for a machine that connects
   to us before we hear it: PT_Connect does nothing for that one. */
void PT_OnPeerDiscovered(PT_Context *ctx, PT_PeerCallback cb,
                         void *user_data);

/* The peer is gone: it quit, or was not connected and not heard for 15 s. A
   connected peer gets PT_OnDisconnected first. A dial still under way is
   dropped without PT_OnError. peer is good until this returns: drop every
   copy you kept. Not called by PT_Shutdown, nor for a machine never
   reported found. */
void PT_OnPeerLost(PT_Context *ctx, PT_PeerCallback cb,
                   void *user_data);

/* A connection is up, whether you dialled or they did. PT_Send works from
   now until PT_OnDisconnected.

   If you dialled, the far end has been heard on the link by now.

   The peer has its name here: the one who dials says it on the link. */
void PT_OnConnected(PT_Context *ctx, PT_PeerCallback cb,
                    void *user_data);

/* Only after PT_OnConnected, once. The peer stays known and may be dialled
   again; PT_OnPeerLost follows if the machine goes. A link that is
   replaced is reported here and then in PT_OnConnected. Also runs inside
   PT_Disconnect and PT_DisconnectAll, before they return. */
void PT_OnDisconnected(PT_Context *ctx, PT_DisconnectCallback cb,
                       void *user_data);

/* From a connected peer only: after PT_OnConnected, never after
   PT_OnDisconnected. Reliable messages arrive in the order sent. Types 254
   and 255 are PeerTalk's own: nothing is registered for them. One function
   may be registered for many types: it is told which. cb may be NULL. */
void PT_OnMessage(PT_Context *ctx, unsigned char type,
                  PT_MessageCallback cb, void *user_data);
/* An error here, "... is not a function", means that cb has the wrong form:
   the message type is its second argument. A C compiler
   would only warn and the program would read the wrong arguments. The call
   behind `0 ?` is checked and never made. */
#define PT_OnMessage(ctx, type, cb, user_data) \
    ((0 ? (0 ? (cb) : (PT_MessageCallback)0)( \
              (PT_Peer *)0, 0, (const void *)0, 0, (void *)0) : (void)0), \
     (PT_OnMessage)((ctx), (type), (cb), (user_data)))

/* error and description say which:
     PT_ERR_DIAL_FAILED  a dial failed (peer set): "Connection refused",
                         "Peer unreachable", "Connection timed out", or
                         "Connection failed" when the system gives no reason
     PT_ERR_NO_ROOM      "Too many machines: no room for another", for a
                         dial (peer set) or for a peer or caller there is no
                         room for (peer NULL, at most once a minute)
     PT_ERR_TOO_LONG     "Incoming ... too large" (peer set; a message from a
                         build with a larger limit is reported at most once a
                         minute)
     PT_ERR_SLOW_QUIT    "No system heap: quitting may wait for the network"
                         (MacTCP only, peer NULL, once, at the first PT_Poll).
                         PeerTalk works; PT_Shutdown may not return until the
                         user restarts, so warn them if that matters
   Every dial you make with PT_Connect is reported; auto-mesh's are limited as
   above. Failed sends are not reported here: PT_Send returns them. */
void PT_OnError(PT_Context *ctx, PT_ErrorCallback cb,
                void *user_data);

/* ------------------------------------------------------------------ */
/* This machine                                                        */
/* ------------------------------------------------------------------ */

/* As for PT_Init. Others see the new name at the next announcement. */
PT_Status PT_SetName(PT_Context *ctx, const char *name);

/* This machine's IPv4 address as peer sees it, as a number with the first
   part highest (10.0.0.2 is 0x0A000002) on every machine, so it can be
   compared, sent or used as a key. With peer NULL it is the address the
   peers see: that of a connected one, else of a known one, else the one
   announcements leave from. Ask when you need it, not once at start-up: a
   machine with a VPN or a second network has several addresses, and only a
   peer settles which is meant. 0 without a context or a network; a loopback
   address only for a peer on loopback. */
unsigned long    PT_GetLocalIP(const PT_Context *ctx, const PT_Peer *peer);

/* PT_GetLocalIP(ctx, NULL) as text, "" for 0. One static buffer, overwritten by
   the next call. */
const char      *PT_GetLocalAddress(const PT_Context *ctx);

/* ------------------------------------------------------------------ */
/* Peers                                                               */
/* ------------------------------------------------------------------ */

/* Every peer known, connected or not: at most 32 on Mac OS X and POSIX, 15
   on classic Macs and Carbon (PT_Connect says how many can be linked).
   Index 0 to count-1, NULL outside that; an index is not a lasting handle,
   as it moves when a peer is lost. */
int              PT_GetPeerCount(const PT_Context *ctx);
PT_Peer         *PT_GetPeer(PT_Context *ctx, int index);

/* The peer's own strings: they last as long as the peer, and the name may
   change when it is announced again. The name is "" if the
   peer was given none. */
const char      *PT_GetPeerName(const PT_Peer *peer);
const char      *PT_GetPeerAddress(const PT_Peer *peer);
unsigned long    PT_GetPeerIP(const PT_Peer *peer); /* as PT_GetLocalIP */

PT_PeerState     PT_GetPeerState(const PT_Peer *peer);

/* A pointer of your own on a peer, for what you keep about that machine.
   PeerTalk never reads or frees it. NULL for a new peer; it stays through
   disconnects and reconnects and goes with the peer, so free what it points
   at in PT_OnPeerLost, where it can still be read. PT_Shutdown calls nothing:
   free before it. A NULL peer is ignored, and gives NULL. */
void             PT_SetPeerData(PT_Peer *peer, void *data);
void            *PT_GetPeerData(const PT_Peer *peer);

/* For what a game must settle without sending a word, such as who takes
   which seat: every machine works it out alike. It is the position by IP
   address among this machine and its connected peers, lowest
   first, from 0; NULL asks for this machine's. -1 if peer is not connected.
   Machines agree once all are connected to each other. */
int              PT_GetPeerRank(const PT_Context *ctx,
                                const PT_Peer *peer);

/* ------------------------------------------------------------------ */
/* Debug broadcast                                                     */
/* ------------------------------------------------------------------ */

/* Log lines broadcast on the subnet for another machine to read (port 0
   means 7356). PT_DebugSend adds "[name@address] " and a newline, cuts the
   line to fit 255 bytes, and does nothing unless started. Peers do not
   receive it as a message. */
PT_Status PT_StartDebugBroadcast(PT_Context *ctx, unsigned short port);
void      PT_DebugSend(PT_Context *ctx, const char *msg, size_t len);
void      PT_StopDebugBroadcast(PT_Context *ctx);

#ifdef __cplusplus
}
#endif

#endif /* PEERTALK_H */
