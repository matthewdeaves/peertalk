/*
 * pt_internal.h -- PeerTalk internal types and macros
 *
 * This header is private to the SDK. Never include from peertalk.h.
 */

#ifndef PT_INTERNAL_H
#define PT_INTERNAL_H

#include "peertalk.h"

/* As PT_Init, for the library's own objects: core and platform both use it. */
#define pt_platform_time pt_platform_time_2_0

#include "clog.h"

#include <string.h> /* memcpy, memset */

/* ------------------------------------------------------------------ */
/* Wire protocol constants                                             */
/* ------------------------------------------------------------------ */

/* test_seam builds with other ports, to run beside a real PeerTalk. */
#ifndef PT_DISCOVERY_PORT
#define PT_DISCOVERY_PORT   7353
#define PT_TCP_PORT         7354
#define PT_UDP_MSG_PORT     7355
#endif

#define PT_MAGIC_0  0x50  /* 'P' */
#define PT_MAGIC_1  0x54  /* 'T' */
#define PT_MAGIC_2  0x4C  /* 'L' */
#define PT_MAGIC_3  0x4B  /* 'K' */

#define PT_WIRE_VERSION     3
#define PT_MSG_TYPE_KEEPALIVE 254
#define PT_MSG_TYPE_GOODBYE   255

#define PT_DISCOVERY_FLAG_ANNOUNCE 0x00
#define PT_DISCOVERY_FLAG_LEAVE    0x01
#define PT_DISCOVERY_FLAG_FULL     0x02  /* an announcement from one with no
                                           link free for a caller */

#define PT_NAME_MAX         31
#define PT_DISCOVERY_RUN    6   /* where the sender's run number lies */
#define PT_DISCOVERY_HEADER 7   /* 4 magic + 1 version + 1 flags + 1 run */
/* header, then an empty string and the app identity if there is one, then
   the name; each string with its NUL */
#define PT_DISCOVERY_MAX    (PT_DISCOVERY_HEADER + 1 + PT_APP_ID_MAX + 1 + \
                             PT_NAME_MAX + 1)
#define PT_OTHER_APPS       16  /* addresses remembered as other programs */

#define PT_TCP_HEADER_SIZE      4   /* 2 len + 1 type + 1 flags */
#define PT_TCP_CHUNK_HEADER     8   /* 2 len + 1 type + 1 flags + 2 seq + 2 total */
#define PT_UDP_HEADER_SIZE      3   /* 2 len + 1 type */

#define PT_CHUNK_FLAG           0x01

#define PT_DISCOVERY_INTERVAL   2   /* seconds between broadcasts */
#define PT_LISTEN_RETRY         5   /* seconds before a port is asked for again */
#define PT_DEFAULT_NAME      "peer"  /* used for an empty name */
#define PT_DISCOVERY_TIMEOUT    15  /* seconds before peer lost */
#define PT_WARN_INTERVAL        60  /* seconds between repeats of a warning */
#define PT_TCP_TIMEOUT          8  /* seconds of TCP inactivity */
#define PT_TCP_STALLED          20 /* the same, while UDP still arrives */
#define PT_KEEPALIVE_INTERVAL   2  /* seconds between TCP keepalives */
#define PT_KEEPALIVE_SPARSE     5  /* while fast messages go to the peer */
#define PT_KEEPALIVE_SIZE       6  /* payload of an idle keepalive */
#define PT_CONNECT_TIMEOUT      15  /* seconds to establish TCP */
#define PT_MESH_RETRY_INTERVAL  2   /* seconds between auto-mesh dial sweeps */
#define PT_MESH_FALLBACK        10  /* then the higher IP dials too */
#define PT_DIAL_STUCK           4   /* then a pending dial yields to theirs */

#define PT_DEBUG_PORT           7356 /* default debug broadcast port */

/* POSIX defaults */
#define PT_DEFAULT_TCP_RECV     8192
#define PT_DEFAULT_TCP_SEND     4096
#define PT_DEFAULT_BACKLOG      65536 /* sizes the send queue */

/* Per-peer queue of framed reliable bytes the transport has not taken yet.
   Holds at least one message of PT_MAX_MESSAGE_SIZE with its chunk
   headers, so the backlog passed here must not be smaller than that. */
#define PT_TXQ_SIZE(backlog)    ((backlog) + (backlog) / 8 + 1024)
/* The buffer each MacTCP stream is given, by the most a link sends at once:
   4 KB, MacTCP's least, where memory is short, else the 8 KB Apple
   recommends.  On an emulated SE the 4 KB was no slower. */
#define PT_MACTCP_STREAM_BUF(tcp_send)  ((tcp_send) > 1024 ? 8192 : 4096)
/* A classic Mac: links it can hold at once, 8 players and a server (a build
   may set less to save memory), and machines it knows of. */
#ifndef PT_MAC_MAX_PEERS
#define PT_MAC_MAX_PEERS        8
#endif
#define PT_MAC_MAX_KNOWN        15
#define PT_MAX_IFACES           8     /* POSIX: local interfaces tracked */

/* Seconds elapsed since `then`, or 0 if `then` is ahead of `now`.  The
   platform clock only goes forward, but classic Mac's TickCount()/60 wraps,
   and unsigned subtraction would then time out every peer. */
#define PT_ELAPSED(now, then) ((now) >= (then) ? (now) - (then) : 0UL)

/* A stored timestamp ahead of `now` (classic Mac's TickCount()/60
   wrapped) reads as 0 elapsed above and would freeze its
   timer for the whole step.  Each sweep passes its stamps through this so
   the stall lasts at most one interval.  Never returns 0 for a stamp that
   was non-zero, since 0 means "unset" to the sweeps. */
unsigned long pt_clamp_stamp(unsigned long then, unsigned long now);
/* Seconds since *stamp, which is first clamped: one from before the clock
   wrapped counts from now rather than staying 0 for years. */
unsigned long pt_age(unsigned long *stamp, unsigned long now);
int pt_interval_due(unsigned long *next, unsigned long now,
                    unsigned long interval);

/* Several steps of the core below are called from one file only and are
   not static because the white-box tests (tests/test_seam.c) drive them:
   an analyser that does not read the tests says they could be. */

/* ------------------------------------------------------------------ */
/* Forward declarations                                                */
/* ------------------------------------------------------------------ */

struct PT_Context_Internal;
struct PT_Peer_Internal;

/* Why a dial failed, when the platform can tell. */
#define PT_WHY_UNKNOWN     0
#define PT_WHY_REFUSED     1
#define PT_WHY_UNREACHABLE 2
#define PT_WHY_TIMEOUT     3
#define PT_WHY_FULL        4    /* it said it has no link for us */
/* A backend says why a dial failed.  "Full", once heard, stands: the far end
   closes behind it, and that close says nothing more. */
#define PT_DIAL_FAILED(peer, why) do {                              \
        if ((peer)->dial_why != PT_WHY_FULL) {                      \
            (peer)->dial_why = (unsigned char)(why);                \
        }                                                           \
    } while (0)

/* Seconds auto-mesh waits, at most, after links that ended before the far
   end said anything.  It starts at 2 and doubles. */
#define PT_BACKOFF_MAX     60

/* ------------------------------------------------------------------ */
/* Platform events (the "one card at a time" the adapter hands core)    */
/* ------------------------------------------------------------------ */

#define PT_MAX_EVENTS_PER_POLL 4096 /* runaway guard for the drain loop */

typedef enum {
    PT_EVT_NONE = 0,
    PT_EVT_CONNECTED,   /* outgoing connect finished; ok = success */
    PT_EVT_DATA,        /* adapter read bytes into peer->tcp_recv_buf */
    PT_EVT_CLOSED       /* peer connection closed/terminated */
} PT_EventType;

typedef struct PT_Event {
    PT_EventType             type;
    struct PT_Peer_Internal *peer; /* CONNECTED / DATA / CLOSED */
    int                      ok;   /* CONNECTED: 1 = success, 0 = failed */
} PT_Event;

/* ------------------------------------------------------------------ */
/* Platform operations vtable                                          */
/* ------------------------------------------------------------------ */

typedef struct PT_PlatformOps {
    PT_Status (*init)(struct PT_Context_Internal *ctx);
    void      (*shutdown)(struct PT_Context_Internal *ctx);
    PT_Status (*udp_broadcast)(struct PT_Context_Internal *ctx,
                               unsigned short port,
                               const void *data, size_t len);
    PT_Status (*udp_send)(struct PT_Context_Internal *ctx,
                          const struct PT_Peer_Internal *peer,
                          unsigned short port,
                          const void *data, size_t len);
    PT_Status (*udp_listen)(struct PT_Context_Internal *ctx,
                            unsigned short port);
    PT_Status (*tcp_listen)(struct PT_Context_Internal *ctx);
    PT_Status (*tcp_connect)(struct PT_Context_Internal *ctx,
                             struct PT_Peer_Internal *peer);
    /* Hand the transport more of a peer's byte stream.  Never blocks.
       Returns how many bytes it took (0..len; it owns those now) or -1 if
       the connection is broken.  Core keeps the rest and offers it again. */
    long      (*tcp_send)(struct PT_Context_Internal *ctx,
                          struct PT_Peer_Internal *peer,
                          const void *data, size_t len);
    void      (*tcp_disconnect)(struct PT_Context_Internal *ctx,
                                struct PT_Peer_Internal *peer);
    /* Append what has already arrived to the peer's receive buffer, as far
       as it fits.  Never blocks.  Returns the bytes taken, or -1 once there
       are none and the link has ended. */
    long      (*tcp_read)(struct PT_Context_Internal *ctx,
                          struct PT_Peer_Internal *peer);
    void      (*cleanup_streams)(struct PT_Context_Internal *ctx);
    /* Event-driven seam: return 1 and fill *out with the next event, or
       0 when this poll round is drained.  Every backend implements this;
       core drains it each PT_Poll round. */
    int       (*next_event)(struct PT_Context_Internal *ctx,
                            struct PT_Event *out);
    /* the backend's pool, where the closes under way are: PT_IsClosing */
    const struct PT_LinkPool *links;
} PT_PlatformOps;

/* ------------------------------------------------------------------ */
/* Platform peer state (union across platforms)                         */
/* ------------------------------------------------------------------ */

typedef struct PT_PlatformPeer {
#if defined(PT_PLATFORM_POSIX)
    int tcp_fd;           /* -1 if not connected */
#elif defined(PT_PLATFORM_MACTCP)
    void *tcp_stream;     /* pointer to TCPStreamSlot, NULL if not connected */
#elif defined(PT_PLATFORM_OT)
    void *endpoint;       /* OTEndpointSlot, NULL if not connected */
#endif
} PT_PlatformPeer;

/* ------------------------------------------------------------------ */
/* Callbacks struct                                                     */
/* ------------------------------------------------------------------ */

typedef struct PT_Callbacks {
    PT_PeerCallback       on_peer_discovered;
    void                 *on_peer_discovered_data;
    PT_PeerCallback       on_peer_lost;
    void                 *on_peer_lost_data;
    PT_PeerCallback       on_connected;
    void                 *on_connected_data;
    PT_DisconnectCallback on_disconnected;
    void                 *on_disconnected_data;
    PT_MessageCallback    on_message[256];
    void                 *on_message_data[256];
    PT_ErrorCallback      on_error;
    void                 *on_error_data;
    int                 (*on_other_app)(const char *app_id, void *user_data);
    void                 *on_other_app_data;
} PT_Callbacks;

/* ------------------------------------------------------------------ */
/* PT_Peer_Internal                                                    */
/* ------------------------------------------------------------------ */

/* What we are doing about calling a peer, beside its public state.  Idle
   may become either of the others, and each of those only idle again.  Idle
   is 0 and the others lie either side, so that a 68000 tests each state as
   cheaply as a flag. */
#define PT_DIAL_WAITING (-1)  /* PT_Connect waits for a link to finish closing */
#define PT_DIAL_IDLE    0
#define PT_DIAL_PENDING 1     /* tcp_connect is in flight, since connect_start */

#ifdef __GNUC__
#define PT_NOINLINE __attribute__((noinline))
#else
#define PT_NOINLINE
#endif

typedef struct PT_Peer_Internal {
    /* Public-facing (cast to PT_Peer*) */
    char          name[PT_NAME_MAX + 1];
    PT_PeerState  state;
    unsigned long ip_addr;          /* network byte order */
    char          addr_str[16];     /* dotted-quad string */
    void         *app_data;         /* PT_SetPeerData's */
    unsigned long last_seen;        /* timestamp (seconds) */
    unsigned long last_tcp_activity;/* for TCP inactivity timeout */
    unsigned long last_udp;         /* last fast message from it */
    unsigned long last_tcp_send;    /* for keepalive scheduling */
    unsigned long last_fast;        /* last fast message to it */
    unsigned char run;              /* its run, as it last announced it; 0
                                       unknown */
    unsigned char spare;            /* a record of 188 bytes: a 68000
                                       indexes it faster than 186 */
    unsigned long connect_start;    /* when the pending dial was made */
    unsigned long mesh_wait;        /* auto-mesh: waiting for their dial */
    int           in_use;
    int           inbound;          /* 1 = we accepted it, 0 = we dialed */

    /* Per-peer buffers (pointers into memory_block) */
    unsigned char *tcp_recv_buf;
    size_t         tcp_recv_size;
    size_t         tcp_recv_len;    /* bytes currently buffered */

    unsigned char *tcp_send_buf;
    size_t         tcp_send_size;


    /* Outbound reliable queue (ring).  tx_failed: the link can no longer
       keep its delivery promise; PT_Poll disconnects the peer. */
    unsigned char *txq;
    size_t         txq_size;
    size_t         txq_head;
    size_t         txq_len;
    int            tx_failed;
    const void    *txq_holder;  /* the PT_Parting reading the queue (or send
                                   buffer) in the background; do not reuse */
    int           dial;         /* PT_DIAL_* */
    int           linked;      /* the app has been told of a link to it: 0
                                  on a CONNECTED peer until his name comes */
    int           auto_dial;   /* the dial is auto-mesh's, not the app's */
    unsigned char held;        /* an app disconnected: auto-mesh leaves it */
    unsigned char reported;    /* PT_OnPeerDiscovered has had it */
    unsigned char dial_why;    /* PT_WHY_* of the last dial */
    unsigned char backoff;     /* seconds auto-mesh waits after silent_at */
    unsigned long dial_warned; /* last report of a failed auto dial */
    unsigned long silent_at;   /* a link to it ended unheard: when */

    unsigned char *reassembly_buf;
    size_t         reassembly_buf_size;
    unsigned char  reassembly_type;
    unsigned short reassembly_received;
    unsigned short reassembly_total;
    size_t         reassembly_stride; /* payload size of first chunk */

    /* Platform-specific per-peer state */
    PT_PlatformPeer platform_peer;
} PT_Peer_Internal;

/* One sentence for a user, whichever table or pool is full. */
#define PT_RUNNING_TEXT "PeerTalk is already running: one context a program"
#define PT_NO_ROOM_TEXT "Too many machines: no room for another"

/* A link the application has been told of: connected, and he has been heard.
   Nothing is sent over, or counted on, any other. */
#define PT_LINK_UP(p) ((p)->state == PT_PEER_CONNECTED && (p)->linked)

/* ------------------------------------------------------------------ */
/* PT_Context_Internal                                                 */
/* ------------------------------------------------------------------ */

typedef struct PT_Context_Internal {
    char          name[PT_NAME_MAX + 1];
    char          app_id[PT_APP_ID_MAX + 1];   /* "" none */
    /* addresses whose latest announcement was another program's; 0 free */
    unsigned long other_app[PT_OTHER_APPS];
    int           other_next;       /* the slot to overwrite next */
    unsigned long local_ip;         /* network byte order */

    /* Every address of this host and its netmask (POSIX and OT fill these;
       empty on MacTCP, where local_ip is the only one). */
    unsigned long own_ip[PT_MAX_IFACES];
    unsigned long own_mask[PT_MAX_IFACES];
    int           own_count;

    /* Set only by tests that run both ends on one machine: take peers on
       127/8. */
    int           loopback_peers;

    /* Platform abstraction */
    PT_PlatformOps *platform_ops;

    /* Peer management */
    PT_Peer_Internal *peers;
    int               max_peers;    /* records: machines known at once */
    int               peer_top;     /* above this no record was ever used:
                                       the loops of a poll stop here */
    int               max_links;    /* buffer sets: links held at once */
    int               peer_count;

    /* Message type registry */
    unsigned char message_types[256];    /* a PT_Transport each */

    /* Callbacks */
    PT_Callbacks  callbacks;

    /* Discovery state */
    int           discovery_active;    /* broadcasting? */
    int           discovery_listening; /* receiving? */
    int           listen_pending;      /* a port would not open: try again */
    unsigned long listen_timer;        /* ... at this time */
    unsigned long discovery_timer;     /* next broadcast time */

    /* Auto-mesh state (opt-in full-mesh topology maintenance) */
    int           auto_mesh;           /* dial discovered peers automatically? */
    int           api_depth;           /* PT calls running callbacks */
    int           shutdown_pending;    /* PT_Shutdown from a callback */
    int           tx_dirty;            /* a send queue may hold bytes */
    int           adopting;            /* a caller's link is in hand */
    unsigned long mesh_dial_timer;     /* next auto-mesh dial sweep time */
    unsigned char discovery_pkt[PT_DISCOVERY_MAX]; /* pre-built packet */
    size_t        discovery_pkt_len;               /* cached length */

    /* Memory */
    void         *memory_block;

    /* Time tracking */
    unsigned long current_time;        /* updated each PT_Poll */
    unsigned long swept;               /* when the timeouts were last seen to */
    unsigned long version_warned;      /* last "wrong wire version" log */
    unsigned long announce_warned;     /* ... "announcement not sent" */
    unsigned long slots_warned;        /* ... "no peer slots" */
    unsigned long chunk_warned;        /* ... "bad chunk sequence" */
    unsigned long big_warned;          /* ... "incoming message too large" */
    unsigned long app_warned;          /* ... "another program" */
    unsigned long nest_warned;         /* ... "PT_Poll inside a callback" */
    unsigned long pool_warned;         /* ... "cannot reopen a stream" */

    /* UDP send buffer (R48: moved from PT_Send stack to avoid
       68k stack overflow on Mac SE with ~8KB stack) */
    unsigned char udp_send_buf[1 + PT_UDP_HEADER_SIZE + PT_MAX_FAST_SIZE];

    /* Inbound PT_FAST payloads are handed to callbacks from here: they sit
       at an odd offset in the datagram, which faults a 68000. */
    union {
        long          align;
        unsigned char b[PT_MAX_FAST_SIZE];
    } udp_rx;

    /* Debug broadcast (Option C: network pipe, no clog coupling) */
    unsigned short debug_port;       /* 0 = disabled */
} PT_Context_Internal;

/* ------------------------------------------------------------------ */
/* Internal helpers (implemented in various .c files)                   */
/* ------------------------------------------------------------------ */

/* pt_memory.c */
int    pt_memory_allocate(PT_Context_Internal *ctx);
void   pt_memory_free(PT_Context_Internal *ctx);
/* Where there are more records than links, a record borrows the buffers of
   one that holds no link.  lend: 1 if `to` has buffers now.  closing: 1 if
   buffers are about to come free, held by a close that is still sending. */
int    pt_memory_lend(PT_Context_Internal *ctx, PT_Peer_Internal *to);
int    pt_memory_closing(const PT_Context_Internal *ctx);

/* The platform layer (pt_posix.c, or pt_mac_system.c for both Mac
   backends): what differs by system and is needed besides moving bytes. */
typedef struct {
    int    max_peers;   /* links: how many sets of buffers */
    int    max_known;   /* peer records, if more than links; else 0 */
    size_t tcp_recv;    /* receive buffer per peer */
    size_t tcp_send;    /* largest run of the stream framed at once */
    size_t send_buf;    /* bytes per peer the backend sends from; 0 = none */
    size_t backlog;     /* sizes the send queue */
} PT_Sizes;

/* pt_memory.c: the buffers of one link */
size_t pt_link_bytes(const PT_Sizes *s);

void   pt_platform_prepare(void);          /* before the first allocation */
void   pt_platform_sizes(PT_Sizes *s);     /* in: defaults */
/* PT_Init only.  Nothing may count on zeroes: clearing a Mac SE's 240 KB of
   buffers held it 0.6 s, so the Macs do not (POSIX does). */
void  *pt_sys_alloc(size_t n);
void   pt_sys_free(void *p);
unsigned long pt_platform_time(void);      /* seconds, never 0 or set back */
void   pt_platform_log_info(void);
void   pt_platform_peer_clear(PT_PlatformPeer *p);

/* pt_discovery.c */
void      pt_discovery_build_packet(PT_Context_Internal *ctx);
void      pt_discovery_broadcast(PT_Context_Internal *ctx);
void      pt_discovery_broadcast_flag(PT_Context_Internal *ctx, int flag);
void      pt_discovery_receive(PT_Context_Internal *ctx,
                               const void *data, size_t len,
                               unsigned long source_ip);
int       pt_discovery_is_other_app(const PT_Context_Internal *ctx,
                                    unsigned long ip);
void      pt_discovery_check_timeouts(PT_Context_Internal *ctx);

/* pt_messaging.c */
void      pt_txq_flush(PT_Context_Internal *ctx, PT_Peer_Internal *peer);

/* What a connection closed by us still has to send.  A backend that closes
   in the background takes this at tcp_disconnect, before core resets the
   peer, reads the remaining bytes from the queue's own memory, and releases
   it once nothing reads that memory any more. */
typedef struct {
    PT_Peer_Internal *peer;
    size_t         head, left;
    unsigned long  since;       /* when the close began */
} PT_Parting;

void      pt_parting_begin(PT_Parting *p,
                           PT_Peer_Internal *peer);
void      pt_parting_release(const PT_Parting *p);
/* Next contiguous run still to send; 0 when there is none. */
size_t    pt_parting_next(const PT_Parting *p, const unsigned char **buf);
void      pt_parting_took(PT_Parting *p, size_t n);
/* 1 if the close must be cut short: it has had PT_TCP_TIMEOUT seconds, or
   the queue memory it still reads went to a newer connection. */
int       pt_parting_over(PT_Parting *p,
                          const PT_Context_Internal *ctx);
/* pt_link.c: whether a close of this peer's link is made in the background,
   for every backend: the link is up as far as the transport knows, and
   PeerTalk has not given it up.  Else it is aborted at once. */
int       pt_close_parts(const PT_Peer_Internal *peer, int link_healthy);

/* pt_link.c: the life of one TCP stream or endpoint, the same on every
   transport that keeps a pool of them.  Only pt_link_to changes the state. */
enum {
    PT_LINK_FREE,       /* idle, ready for a dial or a call */
    PT_LINK_LISTENING,  /* waiting for a call (MacTCP) */
    PT_LINK_DIALING,
    PT_LINK_ACCEPTING,  /* a call taken, not yet open (Open Transport) */
    PT_LINK_OPEN,
    PT_LINK_PARTING,    /* no owner; an orderly close is under way */
    PT_LINK_BROKEN,     /* unusable until the backend has repaired it */
    PT_LINK_STATES
};

typedef struct {
    unsigned char     state;    /* PT_LINK_ */
    PT_Peer_Internal *owner;    /* NULL if no peer has it */
    PT_Parting        parting;  /* valid while PT_LINK_PARTING */
} PT_Link;

/* What a backend lends so that core can apply the rules to its pool. */
typedef struct PT_LinkPool {
    int      count;
    PT_Link *(*at)(int i);      /* NULL if slot i holds no stream */
    void     (*abort)(int i);   /* reset it: PT_LINK_FREE or _BROKEN */
    void     (*step)(int i);    /* carry its close on without waiting */
} PT_LinkPool;

void      pt_link_to(PT_Link *link, int state);
/* A slot to use, or -1.  A close under way is given up for it rather than
   refuse a connection. */
int       pt_link_take(const PT_LinkPool *pool);
/* The app's link to peer in slot i is to go: in the background if it is open
   and healthy, else at once.  A peer has at most one close under way. */
void      pt_link_close(const PT_LinkPool *pool, int i,
                        PT_Peer_Internal *peer, int healthy);
/* One poll's work on a PT_LINK_PARTING slot. */
void      pt_link_service(const PT_LinkPool *pool, int i,
                          const PT_Context_Internal *ctx);

void      pt_messaging_send_goodbye(PT_Context_Internal *ctx,
                                    PT_Peer_Internal *peer);
void      pt_messaging_send_hello(PT_Context_Internal *ctx,
                                  PT_Peer_Internal *peer);
/* Call PT_OnPeerDiscovered. */
void      pt_report_found(PT_Context_Internal *ctx, PT_Peer_Internal *peer);
void      pt_announce(PT_Context_Internal *ctx, PT_Peer_Internal *peer);
void      pt_messaging_send_keepalive(PT_Context_Internal *ctx,
                                      PT_Peer_Internal *peer);
void      pt_messaging_process_tcp_data(PT_Context_Internal *ctx,
                                        PT_Peer_Internal *peer);
void      pt_messaging_process_udp_data(PT_Context_Internal *ctx,
                                        const void *data, size_t len,
                                        unsigned long source_ip);

/* pt_core.c */
void      pt_format_ip(unsigned long ip, char *buf);
/* 1 at most once per PT_WARN_INTERVAL: a fault that repeats with every
   announcement must not be logged (a file write) every time. */
int       pt_warn_due(const PT_Context_Internal *ctx, unsigned long *last);

/* A peer in a log line: its name, or the address of one not yet announced. */
const char *pt_who(const PT_Peer_Internal *peer);

void      pt_fire_error(PT_Context_Internal *ctx,
                        PT_Peer_Internal *peer,
                        PT_Status err, const char *desc);
/* No room for another machine: tell the app, once a minute. */
void      pt_no_room(PT_Context_Internal *ctx);
/* Every link is taken: tell the network, and the app once a minute. */
void      pt_no_link(PT_Context_Internal *ctx);
/* May a peer be at this address?  Not at none, loopback, multicast or a broadcast address, nor at one of our own. */
int pt_ip_may_be_peer(const PT_Context_Internal *ctx, unsigned long ip);

/* An address as a number that sorts and masks the same on every machine. */
unsigned long pt_ip_number(unsigned long ip);

PT_Peer_Internal *pt_find_peer_by_ip(PT_Context_Internal *ctx,
                                     unsigned long ip);
PT_Peer_Internal *pt_alloc_peer(PT_Context_Internal *ctx);
void      pt_peer_reset_rx(PT_Peer_Internal *peer);
/* n, or limit if that is less. */
size_t    pt_at_most(size_t n, size_t limit);
void      pt_remove_peer(PT_Context_Internal *ctx, PT_Peer_Internal *peer);
/* Returns the peer slot that adopted *ppeer's transport, or NULL if core
   rejected it (duplicate, lost tiebreak, no room).  The accepting backend
   owns teardown of a rejected transport.  A re-entrant on_connected may
   already have released the adopted transport (PT_Disconnect) and even
   dialled another peer that reuses the same handle, so the caller checks
   that the returned slot still holds its own handle and must not tear
   down a handle another slot now owns. */
PT_Peer_Internal *pt_handle_incoming_connection(PT_Context_Internal *ctx,
                                                unsigned long peer_ip,
                                                const PT_PlatformPeer *ppeer);
void      pt_handle_peer_disconnect(PT_Context_Internal *ctx,
                                    PT_Peer_Internal *peer,
                                    PT_DisconnectReason reason);
/* Per-peer connect/keepalive/inactivity timeout sweep.  Called from
   PT_Poll each round; driven directly (with ctx->current_time set by
   hand) from the core-logic unit tests. */
void      pt_check_peer_timeouts(PT_Context_Internal *ctx);
/* Auto-mesh dial sweep.  When enabled (PT_EnableAutoMesh), periodically
   dials every discovered peer this node is the designated initiator for.
   Called from PT_Poll; driven directly (with ctx->current_time set by
   hand) from the core-logic unit tests, matching the other sweeps. */
void      pt_mesh_dial_sweep(PT_Context_Internal *ctx);
/* Core-owned platform-event transitions (called from PT_Poll's drain
   loop).  Adapters emit events; core applies them here. */
void      pt_complete_connect(PT_Context_Internal *ctx,
                              PT_Peer_Internal *peer, int ok);
void      pt_drain_disconnect(PT_Context_Internal *ctx,
                              PT_Peer_Internal *peer);
/* Platform init functions */
#if defined(PT_PLATFORM_POSIX)
PT_PlatformOps *posix_get_ops(void);
#define PT_PLATFORM_OPS() posix_get_ops()
#elif defined(PT_PLATFORM_MACTCP)
PT_PlatformOps *mactcp_get_ops(void);
#define PT_PLATFORM_OPS() mactcp_get_ops()
#elif defined(PT_PLATFORM_OT)
PT_PlatformOps *ot_get_ops(void);
#define PT_PLATFORM_OPS() ot_get_ops()
#endif

#endif /* PT_INTERNAL_H */
