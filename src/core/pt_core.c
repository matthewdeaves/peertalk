/*
 * pt_core.c -- PeerTalk core: init, shutdown, callbacks, peer management
 */

/* clock_gettime under -std=c90 */
#if defined(PT_PLATFORM_POSIX) && !defined(__APPLE__)
#define _POSIX_C_SOURCE 200112L /* NOLINT(bugprone-reserved-identifier,cert-dcl37-c,cert-dcl51-cpp) */
#endif

#include "pt_internal.h"

#include <stdlib.h> /* malloc, free */
#include <string.h>

#ifdef PT_PLATFORM_POSIX
#ifdef __APPLE__
#include <mach/mach_time.h> /* clock_gettime() only exists from 10.12 */
#else
#include <time.h>       /* clock_gettime() */
#endif
#include <sys/utsname.h> /* uname() */
#endif

#if defined(PT_PLATFORM_MACTCP) || defined(PT_PLATFORM_OT)
#include <Events.h>
#include <Memory.h>
#include <Gestalt.h>
#endif

/* ------------------------------------------------------------------ */
/* Time                                                                */
/* ------------------------------------------------------------------ */

/* Seconds from a clock nobody can set, never 0. */
static unsigned long pt_get_time(void)
{
#if defined(PT_PLATFORM_POSIX) && defined(__APPLE__)
    mach_timebase_info_data_t tb;
    mach_timebase_info(&tb);
    /* in double: ticks * numer overflows 64 bits within minutes on PPC */
    return (unsigned long)((double)mach_absolute_time() * tb.numer /
                           tb.denom / 1e9) + 1;
#elif defined(PT_PLATFORM_POSIX)
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (unsigned long)ts.tv_sec + 1;
#elif defined(PT_PLATFORM_MACTCP) || defined(PT_PLATFORM_OT)
    /* TickCount() returns ticks at ~60Hz, safe at main loop time */
    return (unsigned long)(TickCount() / 60 + 1);
#else
    return 0;
#endif
}

/* ------------------------------------------------------------------ */
/* Platform identification (R24)                                       */
/* ------------------------------------------------------------------ */

static void pt_log_platform_info(void)
{
#if defined(PT_PLATFORM_MACTCP) || defined(PT_PLATFORM_OT)
    /* Gestalt with predefined selectors is Table B-3 safe */
    long machine_type = 0;
    long proc_type = 0;
    long sys_ver = 0;

    if (Gestalt(gestaltMachineType, &machine_type) != noErr)
        machine_type = -1;
    if (Gestalt(gestaltProcessorType, &proc_type) != noErr)
        proc_type = -1;
    if (Gestalt(gestaltSystemVersion, &sys_ver) != noErr)
        sys_ver = 0;

    CLOG_INFO("Platform: machine=%ld, cpu=%ld, system=%lx",
              machine_type, proc_type, sys_ver);
#if defined(PT_PLATFORM_MACTCP)
    CLOG_INFO("Backend: MacTCP");
#else
    CLOG_INFO("Backend: Open Transport");
#endif

#elif defined(PT_PLATFORM_POSIX)
    {
        struct utsname u;
        if (uname(&u) == 0) {
            CLOG_INFO("Platform: %s %s %s", u.sysname, u.release,
                      u.machine);
        }
        CLOG_INFO("Backend: POSIX");
    }
#endif
}

/* ------------------------------------------------------------------ */
/* IP formatting                                                       */
/* ------------------------------------------------------------------ */

/* Compare two IPs held as network-order bytes (the first 4 bytes in memory,
   same convention as pt_format_ip).  Returns <0, 0, >0.  Comparing the
   unsigned longs numerically is wrong: on a little-endian host the first
   octet is the LOW byte, so hosts of different endianness would rank the
   same pair of addresses differently.  Byte-wise order is the same
   everywhere and needs no ntohl (absent on Retro68).

   Assumption: the address lives in the FIRST 4 bytes of the unsigned long.
   True for the 32-bit big-endian Mac backends (long is exactly the address)
   and for 64-bit little-endian POSIX (address in the low 4 bytes, in memory
   order).  NOT true for a 64-bit big-endian host (address would sit in the
   last 4 bytes); pt_format_ip shares the same limit.  No such target is
   supported, and C89 has no portable compile-time endianness test. */
int pt_ip_cmp(unsigned long a, unsigned long b)
{
    const unsigned char *pa = (const unsigned char *)&a;
    const unsigned char *pb = (const unsigned char *)&b;
    int i;

    for (i = 0; i < 4; i++) {
        if (pa[i] != pb[i]) return pa[i] < pb[i] ? -1 : 1;
    }
    return 0;
}

unsigned long pt_local_ip_for(const PT_Context_Internal *ctx,
                              unsigned long peer_ip)
{
    int i;
    for (i = 0; i < ctx->own_count; i++) {
        if (ctx->own_mask[i] != 0 &&
            ((ctx->own_ip[i] ^ peer_ip) & ctx->own_mask[i]) == 0) {
            return ctx->own_ip[i];
        }
    }
    return ctx->local_ip;
}

void pt_format_ip(unsigned long ip, char *buf)
{
    const unsigned char *b = (const unsigned char *)&ip;
    int i;
    int pos = 0;

    for (i = 0; i < 4; i++) {
        unsigned char val = b[i];
        if (val >= 100) {
            buf[pos++] = (char)('0' + val / 100);
            buf[pos++] = (char)('0' + (val / 10) % 10);
            buf[pos++] = (char)('0' + val % 10);
        } else if (val >= 10) {
            buf[pos++] = (char)('0' + val / 10);
            buf[pos++] = (char)('0' + val % 10);
        } else {
            buf[pos++] = (char)('0' + val);
        }
        if (i < 3) {
            buf[pos++] = '.';
        }
    }
    buf[pos] = '\0';
}

/* ------------------------------------------------------------------ */
/* Error firing                                                        */
/* ------------------------------------------------------------------ */

void pt_fire_error(PT_Context_Internal *ctx,
                   PT_Peer_Internal *peer,
                   PT_Status err, const char *desc)
{
    CLOG_WARN("Error %d: %s", (int)err, desc ? desc : "");
    if (ctx->callbacks.on_error) {
        ctx->callbacks.on_error((PT_Peer *)peer, err, desc,
                                ctx->callbacks.on_error_data);
    }
}

/* ------------------------------------------------------------------ */
/* Peer management                                                     */
/* ------------------------------------------------------------------ */

PT_Peer_Internal *pt_find_peer_by_ip(PT_Context_Internal *ctx,
                                     unsigned long ip)
{
    int i;
    for (i = 0; i < ctx->max_peers; i++) {
        if (ctx->peers[i].in_use && ctx->peers[i].ip_addr == ip) {
            return &ctx->peers[i];
        }
    }
    return NULL;
}

/* Drop any partly received TCP frame / chunked message.  Called wherever a
   slot gets a new transport or loses its old one, so no bytes from one
   connection can bleed into the next. */
void pt_peer_reset_rx(PT_Peer_Internal *peer)
{
    peer->tcp_recv_len = 0;
    peer->reassembly_total = 0;
    peer->reassembly_received = 0;
    peer->txq_head = 0;
    peer->txq_len = 0;
    peer->tx_failed = 0;
}

/* Cancel a dial in flight: release the half-open transport and clear the
   "dial in flight" marker.  Does not touch peer->state. */
void pt_abort_dial(PT_Context_Internal *ctx, PT_Peer_Internal *peer)
{
    ctx->platform_ops->tcp_disconnect(ctx, peer);
    peer->connect_start = 0;
}

/* An outbound dial failed or timed out: abort it, mark the peer
   DISCONNECTED and tell the app. */
static void pt_fail_dial(PT_Context_Internal *ctx, PT_Peer_Internal *peer,
                         const char *desc)
{
    pt_abort_dial(ctx, peer);
    peer->state = PT_PEER_DISCONNECTED;
    pt_fire_error(ctx, peer, PT_ERR_SEND_FAILED, desc);
}

PT_Peer_Internal *pt_alloc_peer(PT_Context_Internal *ctx)
{
    int i;
    for (i = 0; i < ctx->max_peers; i++) {
        if (!ctx->peers[i].in_use) {
            /* Clear non-buffer fields individually to preserve
               buffer pointers set during pt_memory_allocate */
            ctx->peers[i].name[0] = '\0';
            ctx->peers[i].state = PT_PEER_DISCOVERED;
            ctx->peers[i].ip_addr = 0;
            ctx->peers[i].addr_str[0] = '\0';
            ctx->peers[i].last_seen = 0;
            ctx->peers[i].last_tcp_activity = 0;
            ctx->peers[i].last_tcp_send = 0;
            ctx->peers[i].connect_start = 0;
            ctx->peers[i].inbound = 0;
            ctx->peers[i].in_use = 1;
            pt_peer_reset_rx(&ctx->peers[i]);
            ctx->peers[i].reassembly_type = 0;
            ctx->peers[i].reassembly_timer = 0;
#if defined(PT_PLATFORM_POSIX)
            ctx->peers[i].platform_peer.tcp_fd = -1;
#elif defined(PT_PLATFORM_MACTCP)
            ctx->peers[i].platform_peer.tcp_stream = NULL;
#elif defined(PT_PLATFORM_OT)
            ctx->peers[i].platform_peer.endpoint = NULL;
            ctx->peers[i].platform_peer.events = 0;
#endif
            return &ctx->peers[i];
        }
    }
    return NULL;
}

PT_Peer_Internal *pt_handle_incoming_connection(PT_Context_Internal *ctx,
                                                unsigned long peer_ip,
                                                const PT_PlatformPeer *ppeer)
{
    PT_Peer_Internal *peer;
    int swap = 0;   /* replacing a live transport -- do not re-fire callbacks */

    peer = pt_find_peer_by_ip(ctx, peer_ip);

    /* T020: peer already connected. */
    if (peer && peer->state == PT_PEER_CONNECTED) {
        /* Deterministic simultaneous-connect rule: the connection dialed
           BY THE LOWER-IP PEER wins.  The connect_start tiebreaker below
           only fires while OUR outbound is still pending; if our own
           outbound completed before this incoming arrived we land here
           instead.  If our live connection is that outbound and the
           remote has a lower IP, the remote keeps its outbound and drops
           ours -- so blindly rejecting here leaves each side holding a
           DIFFERENT connection and BOTH abort (~200ms later, reason 2),
           looping forever on slow links.  Adopt the incoming instead. */
        if (!peer->inbound && pt_ip_cmp(pt_local_ip_for(ctx, peer_ip), peer_ip) > 0) {
            CLOG_INFO("Tiebreaker: replacing our outbound with incoming "
                      "(lower IP wins)");
            ctx->platform_ops->tcp_disconnect(ctx, peer);
            swap = 1;
        } else if (peer->last_tcp_activity > 0 &&
                   PT_ELAPSED(ctx->current_time, peer->last_tcp_activity) >
                   PT_KEEPALIVE_INTERVAL + 1) {
            /* A live peer sends at least a keepalive per interval: this one
               restarted and the old connection is a corpse. */
            CLOG_INFO("%s reconnected, dropping the old link", peer->name);
            pt_handle_peer_disconnect(ctx, peer, PT_DISCONNECT_ERROR);
        } else {
            CLOG_INFO("Rejecting duplicate incoming from %s "
                      "(already connected)", peer->name);
            return NULL;
        }
    }

    /* T021/T022: IP tiebreaker -- our outbound still in progress */
    if (!swap && peer && peer->connect_start > 0) {
        if (pt_ip_cmp(pt_local_ip_for(ctx, peer_ip), peer_ip) == 0) {
            /* T022: Same IP (loopback) -- accept incoming */
            CLOG_INFO("Same-IP peer, accepting incoming");
            pt_abort_dial(ctx, peer);
        } else if (pt_ip_cmp(pt_local_ip_for(ctx, peer_ip), peer_ip) > 0) {
            /* We should NOT initiate (higher IP) -- cancel outgoing,
               accept incoming */
            CLOG_INFO("Tiebreaker: cancelling outgoing, accepting incoming");
            pt_abort_dial(ctx, peer);
        } else {
            /* We ARE the initiator (lower IP) -- reject incoming,
               let our outgoing complete */
            CLOG_INFO("Tiebreaker: rejecting incoming, keeping outgoing");
            return NULL;
        }
    }

    if (!peer) {
        /* Unknown peer connecting -- allocate new slot */
        peer = pt_alloc_peer(ctx);
        if (!peer) {
            /* No room. The transport in *ppeer was never adopted by a
               peer slot, so the platform layer that accepted it owns the
               teardown -- POSIX's accept path closes the fd when it finds
               no peer took it (T069 guard), MacTCP/OT tear down likewise.
               Core must NOT close here: a core-side POSIX close() would be
               a second close of the same fd (double-close / fd-reuse
               hazard) and would reach across the platform seam. */
            pt_fire_error(ctx, NULL, PT_ERR_NO_ROOM,
                          "No peer slots for incoming connection");
            return NULL;
        }
        peer->ip_addr = peer_ip;
        pt_format_ip(peer_ip, peer->addr_str);
        peer->name[0] = '\0';
        ctx->peer_count++;
    }

    /* Accept (or, on a swap, adopt) the connection.  Reset the receive
       and reassembly state so an adopted transport starts as clean as a
       freshly allocated one -- no bytes from the replaced connection can
       bleed into the new one. */
    peer->platform_peer = *ppeer;
    peer->state = PT_PEER_CONNECTED;
    peer->inbound = 1;
    peer->last_tcp_activity = ctx->current_time;
    peer->last_tcp_send = ctx->current_time;
    pt_peer_reset_rx(peer);
    peer->connect_start = 0;

    if (swap) {
        /* Transport swapped underneath an already-connected peer; the app
           already saw on_connected, so stay silent. */
        CLOG_INFO("Incoming TCP connection adopted (replaced our outbound)");
    } else {
        CLOG_INFO("Incoming TCP connection accepted");
        if (ctx->callbacks.on_connected) {
            ctx->callbacks.on_connected((PT_Peer *)peer,
                                        ctx->callbacks.on_connected_data);
        }
    }
    return peer;
}

void pt_handle_peer_disconnect(PT_Context_Internal *ctx,
                               PT_Peer_Internal *peer,
                               PT_DisconnectReason reason)
{
    if (peer->state != PT_PEER_CONNECTED) return;

    ctx->platform_ops->tcp_disconnect(ctx, peer);

    peer->state = PT_PEER_DISCONNECTED;
    pt_peer_reset_rx(peer);
    peer->connect_start = 0;

    CLOG_INFO("Peer %s disconnected (reason: %d)",
              peer->name, (int)reason);

    if (ctx->callbacks.on_disconnected) {
        ctx->callbacks.on_disconnected((PT_Peer *)peer, reason,
                                       ctx->callbacks.on_disconnected_data);
    }
}

/* Release whatever transport a peer slot still owns before it is freed:
   a CONNECTED peer is disconnected (fires on_disconnected), a dial in
   flight is aborted. */
static void pt_release_transport(PT_Context_Internal *ctx,
                                 PT_Peer_Internal *peer)
{
    if (peer->state == PT_PEER_CONNECTED) {
        pt_handle_peer_disconnect(ctx, peer, PT_DISCONNECT_ERROR);
    } else if (peer->connect_start > 0) {
        pt_abort_dial(ctx, peer);
    }
}

/* Fire on_peer_lost and free the slot.  A callback (on_disconnected during
   the release, or on_peer_lost itself) may call PT_Connect on the peer it
   was just told about, attaching a fresh transport to a slot that is about
   to be freed -- a leaked fd (POSIX) or stale owner pointer (MacTCP/OT).
   So release again right before the slot goes. */
void pt_remove_peer(PT_Context_Internal *ctx, PT_Peer_Internal *peer)
{
    pt_release_transport(ctx, peer);
    if (ctx->callbacks.on_peer_lost) {
        ctx->callbacks.on_peer_lost((PT_Peer *)peer,
                                    ctx->callbacks.on_peer_lost_data);
    }
    pt_release_transport(ctx, peer);
    peer->in_use = 0;
    ctx->peer_count--;
}

/* ------------------------------------------------------------------ */
/* Core-owned platform-event transitions                               */
/*                                                                      */
/* Backends used to inline these state changes inside their per-platform */
/* poll loops (one copy each).  Now the backend only reports an event via */
/* next_event() and core owns the transition in exactly one place.       */
/* ------------------------------------------------------------------ */

void pt_complete_connect(PT_Context_Internal *ctx,
                         PT_Peer_Internal *peer, int ok)
{
    if (!peer) return;

    peer->connect_start = 0;

    if (ok) {
        peer->state = PT_PEER_CONNECTED;
        peer->inbound = 0;
        peer->last_tcp_activity = ctx->current_time;
        peer->last_tcp_send = ctx->current_time;
        CLOG_INFO("TCP connected to %s", peer->name);
        if (ctx->callbacks.on_connected) {
            ctx->callbacks.on_connected(
                (PT_Peer *)peer,
                ctx->callbacks.on_connected_data);
        }
    } else {
        pt_fail_dial(ctx, peer, "TCP connect failed");
    }
}

void pt_drain_disconnect(PT_Context_Internal *ctx,
                         PT_Peer_Internal *peer)
{
    if (!peer) return;

    /* The adapter has already read any final bytes into tcp_recv_buf
       before reporting CLOSED (a buffered goodbye frame may still be
       in there).  Parse it first; a goodbye transitions the peer to
       DISCONNECTED with PT_QUIT and we must not also fire an error. */
    if (peer->tcp_recv_len > 0 && peer->state == PT_PEER_CONNECTED) {
        pt_messaging_process_tcp_data(ctx, peer);
    }
    if (peer->state == PT_PEER_CONNECTED) {
        pt_handle_peer_disconnect(ctx, peer, PT_DISCONNECT_ERROR);
    }
}

/* Apply one event reported by a backend's next_event(). */
static void pt_apply_platform_event(PT_Context_Internal *ctx,
                                    const PT_Event *ev)
{
    switch (ev->type) {
    case PT_EVT_CONNECTED:
        pt_complete_connect(ctx, ev->peer, ev->ok);
        break;
    case PT_EVT_DATA:
        if (ev->peer) {
            ev->peer->last_tcp_activity = ctx->current_time;
            pt_messaging_process_tcp_data(ctx, ev->peer);
        }
        break;
    case PT_EVT_CLOSED:
        pt_drain_disconnect(ctx, ev->peer);
        break;
    case PT_EVT_NONE:
    default:
        break;
    }
}

/* ------------------------------------------------------------------ */
/* Internal: send goodbye frame to a connected peer                    */
/* ------------------------------------------------------------------ */
/* Public API: Lifecycle                                               */
/* ------------------------------------------------------------------ */

PT_Status PT_Init(PT_Context **out_ctx, const char *name)
{
    PT_Context_Internal *ctx;
    size_t namelen;
    PT_Status status;

    if (!out_ctx || !name) return PT_ERR_INVALID_ARG;

    namelen = strlen(name);
    if (namelen > PT_NAME_MAX) return PT_ERR_INVALID_ARG;

#if defined(PT_PLATFORM_MACTCP) || defined(PT_PLATFORM_OT)
#if !TARGET_API_MAC_CARBON
    /* Extend heap BEFORE any allocation (R17).
     * Must be the first Memory Manager call in the application.
     * Without this, the heap stays at SIZE resource minimum and
     * NewPtrClear below will fail or leave no room for buffers.
     * Carbon (OS X): the classic application heap model doesn't apply and
     * MaxApplZone/MoreMasters aren't provided -- the OS X allocator backs
     * NewPtrClear directly. */
    MaxApplZone();
    MoreMasters();
    MoreMasters();
    MoreMasters();
    MoreMasters();
#endif

    ctx = (PT_Context_Internal *)NewPtrClear(
        (Size)sizeof(PT_Context_Internal));
#else
    ctx = (PT_Context_Internal *)malloc(sizeof(PT_Context_Internal));
    if (ctx) memset(ctx, 0, sizeof(PT_Context_Internal));
#endif
    if (!ctx) return PT_ERR_INIT;

    memcpy(ctx->name, name, namelen + 1);
    pt_discovery_build_packet(ctx);

    /* Default all message types to PT_RELIABLE */
    {
        int i;
        for (i = 0; i < 256; i++) {
            ctx->message_types[i] = PT_RELIABLE;
        }
    }

    /* Allocate memory (Classic Mac overrides sizes via FreeMem) */
    if (pt_memory_allocate(ctx, PT_DEFAULT_MAX_PEERS,
                           PT_DEFAULT_TCP_RECV, PT_DEFAULT_TCP_SEND,
                           PT_DEFAULT_UDP_BUF,
                           PT_DEFAULT_REASSEMBLY) != 0) {
#if defined(PT_PLATFORM_MACTCP) || defined(PT_PLATFORM_OT)
        DisposePtr((Ptr)ctx);
#else
        free(ctx);
#endif
        return PT_ERR_INIT;
    }

    /* Get platform ops */
#if defined(PT_PLATFORM_POSIX)
    ctx->platform_ops = posix_get_ops();
#elif defined(PT_PLATFORM_MACTCP)
    ctx->platform_ops = mactcp_get_ops();
#elif defined(PT_PLATFORM_OT)
    ctx->platform_ops = ot_get_ops();
#endif

    status = ctx->platform_ops->init(ctx);
    if (status != PT_OK) {
        pt_memory_free(ctx);
#if defined(PT_PLATFORM_MACTCP) || defined(PT_PLATFORM_OT)
        DisposePtr((Ptr)ctx);
#else
        free(ctx);
#endif
        return status;
    }

    ctx->current_time = pt_get_time();

    pt_log_platform_info();
    CLOG_INFO("PeerTalk initialized: name='%s', max_peers=%d",
              ctx->name, ctx->max_peers);

    *out_ctx = (PT_Context *)ctx;
    return PT_OK;
}

void PT_Shutdown(PT_Context *pub_ctx)
{
    PT_Context_Internal *ctx = (PT_Context_Internal *)pub_ctx;
    int i;

    if (!ctx) return;

    /* Broadcast leave on the discovery channel so lobby peers
     * remove us immediately instead of waiting for the 15s timeout.
     * Must happen before callbacks are cleared and UDP is torn down. */
    pt_discovery_broadcast_leave(ctx);

    /* FR-012: Clear all callbacks before teardown so no callbacks
       fire during shutdown (T024) */
    memset(&ctx->callbacks, 0, sizeof(ctx->callbacks));

    /* Disconnect all connected peers.  Do NOT send goodbye frames here:
     * on MacTCP the send (mactcp_tcp_send) is SYNCHRONOUS with a 60s ULP
     * timeout, so a goodbye to a dead or simultaneously-quitting peer would
     * hang the whole machine for up to a minute.  tcp_disconnect therefore
     * closes gracelessly on every backend (OT: OTSndDisconnect / MacTCP:
     * TCPAbort -> RST; POSIX: close() -> FIN) with no goodbye in flight.
     *
     * Consequence (by design, uniform across all three platforms): a peer
     * still connected when we shut down observes on_disconnected with reason
     * PT_DISCONNECT_ERROR, NOT PT_QUIT -- PT_QUIT requires a buffered goodbye
     * frame, which only PT_Disconnect / PT_DisconnectAll send (mid-run, when
     * the peer is known live).  The CLEAN-QUIT signal at shutdown is instead
     * the UDP leave broadcast above (PT_DISCOVERY_FLAG_LEAVE): it fires the
     * partner's on_peer_lost.  On the partner, handling our RST sets its slot
     * for us to DISCONNECTED but leaves in_use set (pt_handle_peer_disconnect),
     * so its leave handler still finds us whichever of the RST and the leave
     * arrives first: on_peer_lost fires either way.  What DOES depend on the
     * order is the TCP side.  If the leave beats the TCP close, the partner
     * tears the connection down itself (pt_release_transport) with reason
     * ERROR, and any TCP data it has not yet read (including a goodbye) is
     * discarded -- so there it sees ERROR, not QUIT, and may lose in-flight
     * messages.  Documented, not redesigned.  Reporting a graceless close as
     * ERROR is truthful; delivering QUIT here would need either a per-platform
     * orderly release (OT-only -> breaks Principle VI cross-platform parity)
     * or a safe MacTCP goodbye (reintroduces the 60s freeze).  See the memory
     * note ot-shutdown-goodbye-abortive-close for the full analysis. */
    for (i = 0; i < ctx->max_peers; i++) {
        if (ctx->peers[i].in_use &&
            ctx->peers[i].state == PT_PEER_CONNECTED) {
            ctx->platform_ops->tcp_disconnect(ctx, &ctx->peers[i]);
        }
    }

    ctx->platform_ops->shutdown(ctx);
    pt_memory_free(ctx);

    CLOG_INFO("PeerTalk shutdown complete");

#if defined(PT_PLATFORM_MACTCP) || defined(PT_PLATFORM_OT)
    DisposePtr((Ptr)ctx);
#else
    free(ctx);
#endif
}

/* ------------------------------------------------------------------ */
/* Public API: Discovery                                               */
/* ------------------------------------------------------------------ */

/* True if any peer is connected or being dialled. */
static int pt_has_live_transport(const PT_Context_Internal *ctx)
{
    int i;
    for (i = 0; i < ctx->max_peers; i++) {
        if (ctx->peers[i].in_use &&
            (ctx->peers[i].state == PT_PEER_CONNECTED ||
             ctx->peers[i].connect_start > 0)) {
            return 1;
        }
    }
    return 0;
}

PT_Status PT_StartDiscovery(PT_Context *pub_ctx)
{
    PT_Context_Internal *ctx = (PT_Context_Internal *)pub_ctx;
    PT_Status status;

    if (!ctx) return PT_ERR_INVALID_ARG;

    /* If rediscovering after a previous session, release old streams
     * and create fresh ones.  MacTCP requires explicit TCPRelease/
     * UDPRelease before reusing stream slots -- aborted-but-not-released
     * streams corrupt the driver's internal state on PPC.
     * Ref: MacTCP Programmer's Guide (1989) line 1853:
     * "UDP Release must be called to release memory held by the driver.
     *  Failure to do so may produce unpredictable results." */
    if (ctx->discovery_listening && ctx->platform_ops->cleanup_streams &&
        !pt_has_live_transport(ctx)) {
        ctx->platform_ops->cleanup_streams(ctx);
    }

    ctx->discovery_active = 1;
    ctx->discovery_listening = 1;
    ctx->discovery_timer = 0;

    status = ctx->platform_ops->udp_listen(ctx, PT_DISCOVERY_PORT);
    if (status != PT_OK) return status;

    status = ctx->platform_ops->udp_listen(ctx, PT_UDP_MSG_PORT);
    if (status != PT_OK) return status;

    status = ctx->platform_ops->tcp_listen(ctx);
    if (status != PT_OK) return status;

    CLOG_INFO("Discovery started");
    return PT_OK;
}

void PT_StopDiscovery(PT_Context *pub_ctx)
{
    PT_Context_Internal *ctx = (PT_Context_Internal *)pub_ctx;
    if (!ctx) return;

    ctx->discovery_active = 0;
    CLOG_INFO("Discovery broadcasting stopped (still listening)");
}

/* ------------------------------------------------------------------ */
/* Public API: Connections                                             */
/* ------------------------------------------------------------------ */

PT_Status PT_Connect(PT_Context *pub_ctx, PT_Peer *pub_peer)
{
    PT_Context_Internal *ctx = (PT_Context_Internal *)pub_ctx;
    PT_Peer_Internal *peer = (PT_Peer_Internal *)pub_peer;
    PT_Status status;

    if (!ctx || !peer) return PT_ERR_INVALID_ARG;

    if (peer->state != PT_PEER_DISCOVERED &&
        peer->state != PT_PEER_DISCONNECTED) {
        return PT_ERR_NOT_CONNECTED;
    }

    if (peer->connect_start > 0) return PT_OK; /* already dialling */

    pt_peer_reset_rx(peer);

    status = ctx->platform_ops->tcp_connect(ctx, peer);
    if (status != PT_OK) return status;

    /* connect_start == 0 means "no dial in flight", but current_time can
       legitimately be 0 (just after boot / a TickCount wrap): never store 0. */
    peer->connect_start = ctx->current_time ? ctx->current_time : 1;
    CLOG_INFO("Connecting to %s...", peer->name);
    return PT_OK;
}

void PT_Disconnect(PT_Context *pub_ctx, PT_Peer *pub_peer)
{
    PT_Context_Internal *ctx = (PT_Context_Internal *)pub_ctx;
    PT_Peer_Internal *peer = (PT_Peer_Internal *)pub_peer;

    if (!ctx || !peer) return;
    if (peer->state != PT_PEER_CONNECTED) return;

    pt_messaging_send_goodbye(ctx, peer);

    pt_handle_peer_disconnect(ctx, peer, PT_QUIT);
}

void PT_DisconnectAll(PT_Context *pub_ctx)
{
    PT_Context_Internal *ctx = (PT_Context_Internal *)pub_ctx;
    int i;
    int count = 0;

    if (!ctx) return;

    for (i = 0; i < ctx->max_peers; i++) {
        if (ctx->peers[i].in_use &&
            ctx->peers[i].state == PT_PEER_CONNECTED) {
            pt_messaging_send_goodbye(ctx, &ctx->peers[i]);
            pt_handle_peer_disconnect(ctx, &ctx->peers[i], PT_QUIT);
            count++;
        }
    }

    if (count > 0) {
        CLOG_INFO("Disconnected all peers (%d)", count);
    }
}

/* ------------------------------------------------------------------ */
/* Public API: Messaging (stubs -- implemented in pt_messaging.c)      */
/* ------------------------------------------------------------------ */

void PT_RegisterMessage(PT_Context *pub_ctx, unsigned char type,
                        PT_Transport transport)
{
    PT_Context_Internal *ctx = (PT_Context_Internal *)pub_ctx;
    if (!ctx) return;
    if (type == PT_MSG_TYPE_GOODBYE || type == PT_MSG_TYPE_KEEPALIVE) {
        CLOG_WARN("Cannot register reserved message type %d", (int)type);
        return;
    }
    ctx->message_types[type] = transport;
}

/* PT_Send and PT_Broadcast are defined in pt_messaging.c */

/* ------------------------------------------------------------------ */
/* Public API: Event Loop                                              */
/* ------------------------------------------------------------------ */

unsigned long pt_clamp_stamp(unsigned long then, unsigned long now)
{
    if (then > now) return now ? now : 1UL;
    return then;
}

/* Fixed-interval timer.  Returns 1 and re-arms *next to now + interval when
   it is due, else 0.  A *next armed further ahead than one interval means
   the clock stepped back (or TickCount wrapped); re-arm rather than stay
   silent for the whole step. */
int pt_interval_due(unsigned long *next, unsigned long now,
                    unsigned long interval)
{
    if (*next > now + interval) *next = 0;
    if (now < *next) return 0;
    *next = now + interval;
    return 1;
}

/* Per-peer connect/keepalive/inactivity sweep.  Split out of PT_Poll so
   the core-logic unit tests can drive it directly by setting
   ctx->current_time -- matching pt_discovery_check_timeouts() and
   pt_messaging_check_reassembly_timeouts(), the sibling sweeps. */
void pt_check_peer_timeouts(PT_Context_Internal *ctx)
{
    int i;

    for (i = 0; i < ctx->max_peers; i++) {
        if (!ctx->peers[i].in_use) continue;

        ctx->peers[i].connect_start =
            pt_clamp_stamp(ctx->peers[i].connect_start, ctx->current_time);
        ctx->peers[i].last_tcp_send =
            pt_clamp_stamp(ctx->peers[i].last_tcp_send, ctx->current_time);
        ctx->peers[i].last_tcp_activity =
            pt_clamp_stamp(ctx->peers[i].last_tcp_activity, ctx->current_time);

        /* TCP connect timeout */
        if (ctx->peers[i].connect_start > 0 &&
            PT_ELAPSED(ctx->current_time, ctx->peers[i].connect_start) >=
                PT_CONNECT_TIMEOUT) {
            CLOG_WARN("Connect timeout for %s", ctx->peers[i].name);
            pt_fail_dial(ctx, &ctx->peers[i], "Connection timeout");
        }

        /* TCP keepalive — send if no TCP data sent recently */
        if (ctx->peers[i].state == PT_PEER_CONNECTED &&
            ctx->peers[i].last_tcp_send > 0 &&
            PT_ELAPSED(ctx->current_time, ctx->peers[i].last_tcp_send) >=
                PT_KEEPALIVE_INTERVAL) {
            pt_messaging_send_keepalive(ctx, &ctx->peers[i]);
        }

        /* TCP inactivity timeout */
        if (ctx->peers[i].state == PT_PEER_CONNECTED &&
            ctx->peers[i].last_tcp_activity > 0 &&
            PT_ELAPSED(ctx->current_time, ctx->peers[i].last_tcp_activity) >=
                PT_TCP_TIMEOUT) {
            CLOG_WARN("TCP timeout for %s", ctx->peers[i].name);
            pt_handle_peer_disconnect(ctx, &ctx->peers[i],
                                      PT_TIMEOUT);
        }
    }
}

/* Auto-mesh dial sweep.  When enabled, keep a connection open to every
   discovered peer this node should dial.  Gated on a retry timer so a
   peer whose dial fails instantly (connection refused) is not re-dialed
   every poll -- PT_CONNECT_TIMEOUT / connect_start throttles an in-flight
   dial, and this timer throttles the retry after it clears.  Each pair is
   dialed from one side only (PT_ShouldInitiate: byte-wise local < peer), so
   two peers never dial each other at once: the simultaneous-connect race
   is impossible by construction and the mesh self-heals after any drop. */
void pt_mesh_dial_sweep(PT_Context_Internal *ctx)
{
    int i;

    if (!ctx->auto_mesh) return;
    if (!pt_interval_due(&ctx->mesh_dial_timer, ctx->current_time,
                         PT_MESH_RETRY_INTERVAL)) return;

    for (i = 0; i < ctx->max_peers; i++) {
        PT_Peer_Internal *p = &ctx->peers[i];
        if (!p->in_use) continue;
        /* Only idle, dialable peers we are the designated initiator for.
           connect_start == 0 means no dial is in flight for this peer. */
        if (p->connect_start != 0) continue;
        if (p->state != PT_PEER_DISCOVERED &&
            p->state != PT_PEER_DISCONNECTED) continue;
        if (!PT_ShouldInitiate((const PT_Context *)ctx,
                               (const PT_Peer *)p)) continue; /* higher listens */
        PT_Connect((PT_Context *)ctx, (PT_Peer *)p);
    }
}

/* Push queued bytes, and report peers whose link could not keep them.
   Done here, not in PT_Send, so no callback runs inside a send. */
static void pt_flush_peers(PT_Context_Internal *ctx)
{
    int i;
    for (i = 0; i < ctx->max_peers; i++) {
        PT_Peer_Internal *p = &ctx->peers[i];
        if (!p->in_use || p->state != PT_PEER_CONNECTED) continue;
        pt_txq_flush(ctx, p);
        if (p->tx_failed) {
            pt_handle_peer_disconnect(ctx, p, PT_DISCONNECT_ERROR);
        }
    }
}

void PT_Poll(PT_Context *pub_ctx)
{
    PT_Context_Internal *ctx = (PT_Context_Internal *)pub_ctx;

    if (!ctx) return;

    ctx->current_time = pt_get_time();

    /* Discovery broadcast timer */
    if (ctx->discovery_active &&
        pt_interval_due(&ctx->discovery_timer, ctx->current_time,
                        PT_DISCOVERY_INTERVAL)) {
        pt_discovery_broadcast(ctx);
    }

    /* Platform poll.  Backends drain one event at a time via next_event()
       and core applies each transition. */
    {
        PT_Event ev;
        int guard = 0;
        while (guard++ < PT_MAX_EVENTS_PER_POLL &&
               ctx->platform_ops->next_event(ctx, &ev)) {
            pt_apply_platform_event(ctx, &ev);
        }
    }

    /* Timeout sweeps: discovery, per-peer connect/keepalive/inactivity,
       reassembly.  All three are extracted so the core-logic unit tests
       can drive each directly with a hand-set ctx->current_time. */
    pt_discovery_check_timeouts(ctx);
    pt_flush_peers(ctx);
    pt_check_peer_timeouts(ctx);
    pt_messaging_check_reassembly_timeouts(ctx);

    /* Maintain the full mesh (no-op unless PT_EnableAutoMesh was called). */
    pt_mesh_dial_sweep(ctx);
}

/* ------------------------------------------------------------------ */
/* Public API: Callback Registration                                   */
/* ------------------------------------------------------------------ */

void PT_OnPeerDiscovered(PT_Context *pub_ctx, PT_PeerCallback cb,
                         void *user_data)
{
    PT_Context_Internal *ctx = (PT_Context_Internal *)pub_ctx;
    if (!ctx) return;
    ctx->callbacks.on_peer_discovered = cb;
    ctx->callbacks.on_peer_discovered_data = user_data;
}

void PT_OnPeerLost(PT_Context *pub_ctx, PT_PeerCallback cb,
                   void *user_data)
{
    PT_Context_Internal *ctx = (PT_Context_Internal *)pub_ctx;
    if (!ctx) return;
    ctx->callbacks.on_peer_lost = cb;
    ctx->callbacks.on_peer_lost_data = user_data;
}

void PT_OnConnected(PT_Context *pub_ctx, PT_PeerCallback cb,
                    void *user_data)
{
    PT_Context_Internal *ctx = (PT_Context_Internal *)pub_ctx;
    if (!ctx) return;
    ctx->callbacks.on_connected = cb;
    ctx->callbacks.on_connected_data = user_data;
}

void PT_OnDisconnected(PT_Context *pub_ctx, PT_DisconnectCallback cb,
                       void *user_data)
{
    PT_Context_Internal *ctx = (PT_Context_Internal *)pub_ctx;
    if (!ctx) return;
    ctx->callbacks.on_disconnected = cb;
    ctx->callbacks.on_disconnected_data = user_data;
}

void PT_OnMessage(PT_Context *pub_ctx, unsigned char type,
                  PT_MessageCallback cb, void *user_data)
{
    PT_Context_Internal *ctx = (PT_Context_Internal *)pub_ctx;
    if (!ctx) return;
    ctx->callbacks.on_message[type] = cb;
    ctx->callbacks.on_message_data[type] = user_data;
}

void PT_OnError(PT_Context *pub_ctx, PT_ErrorCallback cb,
                void *user_data)
{
    PT_Context_Internal *ctx = (PT_Context_Internal *)pub_ctx;
    if (!ctx) return;
    ctx->callbacks.on_error = cb;
    ctx->callbacks.on_error_data = user_data;
}

/* ------------------------------------------------------------------ */
/* Public API: Peer Info                                               */
/* ------------------------------------------------------------------ */

int PT_GetPeerCount(const PT_Context *pub_ctx)
{
    const PT_Context_Internal *ctx = (const PT_Context_Internal *)pub_ctx;
    if (!ctx) return 0;
    return ctx->peer_count;
}

PT_Peer *PT_GetPeer(PT_Context *pub_ctx, int index)
{
    PT_Context_Internal *ctx = (PT_Context_Internal *)pub_ctx;
    int count = 0;
    int i;

    if (!ctx || index < 0) return NULL;

    for (i = 0; i < ctx->max_peers; i++) {
        if (ctx->peers[i].in_use) {
            if (count == index) {
                return (PT_Peer *)&ctx->peers[i];
            }
            count++;
        }
    }
    return NULL;
}

const char *PT_PeerName(const PT_Peer *pub_peer)
{
    const PT_Peer_Internal *peer = (const PT_Peer_Internal *)pub_peer;
    if (!peer) return "";
    return peer->name;
}

const char *PT_PeerAddress(const PT_Peer *pub_peer)
{
    const PT_Peer_Internal *peer = (const PT_Peer_Internal *)pub_peer;
    if (!peer) return "";
    return peer->addr_str;
}

const char *PT_LocalAddress(const PT_Context *pub_ctx)
{
    static char local_addr_str[16];
    const PT_Context_Internal *ctx = (const PT_Context_Internal *)pub_ctx;
    if (!ctx || ctx->local_ip == 0) return "";
    pt_format_ip(ctx->local_ip, local_addr_str);
    return local_addr_str;
}

PT_Status PT_SendUDPBroadcast(PT_Context *pub_ctx, unsigned short port,
                              const void *data, size_t len)
{
    PT_Context_Internal *ctx = (PT_Context_Internal *)pub_ctx;
    if (!ctx) return PT_ERR_INVALID_ARG;
    if (!data && len > 0) return PT_ERR_INVALID_ARG;
    return ctx->platform_ops->udp_broadcast(ctx, port, data, len);
}

PT_PeerState PT_GetPeerState(const PT_Peer *pub_peer)
{
    const PT_Peer_Internal *peer = (const PT_Peer_Internal *)pub_peer;
    if (!peer) return PT_PEER_DISCONNECTED;
    return peer->state;
}

PT_Status PT_SetName(PT_Context *pub_ctx, const char *name)
{
    PT_Context_Internal *ctx = (PT_Context_Internal *)pub_ctx;
    size_t namelen;
    if (!ctx || !name) return PT_ERR_INVALID_ARG;
    namelen = strlen(name);
    if (namelen > PT_NAME_MAX) return PT_ERR_INVALID_ARG;
    memcpy(ctx->name, name, namelen + 1);
    pt_discovery_build_packet(ctx);

    /* Rebuild debug prefix if debug broadcast is active */
    if (ctx->debug_port != 0) {
        PT_EnableDebugBroadcast((PT_Context *)ctx, ctx->debug_port);
    }
    return PT_OK;
}

/* ------------------------------------------------------------------ */
/* Public API: Peer Ranking                                            */
/* ------------------------------------------------------------------ */

int PT_ShouldInitiate(const PT_Context *pub_ctx, const PT_Peer *pub_peer)
{
    const PT_Context_Internal *ctx = (const PT_Context_Internal *)pub_ctx;
    const PT_Peer_Internal *peer = (const PT_Peer_Internal *)pub_peer;

    if (!ctx || !peer) return 0;

    /* Lower IP dials, higher IP listens. Consistent with the tiebreaker's
       "lower-IP-dialed connection wins" rule (pt_handle_incoming_connection),
       so gating every PT_Connect on this means a pair is never dialed from
       both sides at once -- the simultaneous-connect race cannot arise. */
    return pt_ip_cmp(pt_local_ip_for(ctx, peer->ip_addr),
                     peer->ip_addr) < 0;
}

void PT_EnableAutoMesh(PT_Context *pub_ctx, int enable)
{
    PT_Context_Internal *ctx = (PT_Context_Internal *)pub_ctx;
    if (!ctx) return;
    ctx->auto_mesh = enable ? 1 : 0;
    /* Dial ASAP on the next poll rather than after a full retry interval. */
    ctx->mesh_dial_timer = 0;
    CLOG_INFO("Auto-mesh %s", enable ? "enabled" : "disabled");
}

int PT_GetPeerRank(const PT_Context *pub_ctx, const PT_Peer *pub_peer)
{
    const PT_Context_Internal *ctx = (const PT_Context_Internal *)pub_ctx;
    const PT_Peer_Internal *peer = (const PT_Peer_Internal *)pub_peer;
    unsigned long target_ip;
    unsigned long self_ip;
    int rank = 0;
    int i;

    if (!ctx) return -1;

    /* The address the others know us by: the one on their subnet. */
    self_ip = ctx->local_ip;
    for (i = 0; i < ctx->max_peers; i++) {
        if (ctx->peers[i].in_use &&
            ctx->peers[i].state == PT_PEER_CONNECTED) {
            self_ip = pt_local_ip_for(ctx, ctx->peers[i].ip_addr);
            break;
        }
    }

    if (peer) {
        if (peer->state != PT_PEER_CONNECTED) return -1;
        target_ip = peer->ip_addr;
    } else {
        target_ip = self_ip;
    }

    /* Count connected peers + self with IP below target */
    if (pt_ip_cmp(self_ip, target_ip) < 0) rank++;

    for (i = 0; i < ctx->max_peers; i++) {
        if (!ctx->peers[i].in_use) continue;
        if (ctx->peers[i].state != PT_PEER_CONNECTED) continue;
        if (peer && pt_ip_cmp(ctx->peers[i].ip_addr, target_ip) == 0) continue;
        if (pt_ip_cmp(ctx->peers[i].ip_addr, target_ip) < 0) rank++;
    }

    return rank;
}

/* ------------------------------------------------------------------ */
/* Public API: Debug Broadcast                                         */
/* ------------------------------------------------------------------ */

static void pt_build_debug_prefix(PT_Context_Internal *ctx)
{
    char ip_buf[16];
    int pos = 0;
    const char *s;

    pt_format_ip(ctx->local_ip, ip_buf);

    ctx->debug_prefix[pos++] = '[';
    s = ctx->name;
    while (*s && pos < 33) {
        ctx->debug_prefix[pos++] = *s++;
    }
    ctx->debug_prefix[pos++] = '@';
    s = ip_buf;
    while (*s && pos < 49) {
        ctx->debug_prefix[pos++] = *s++;
    }
    ctx->debug_prefix[pos++] = ']';
    ctx->debug_prefix[pos++] = ' ';
    ctx->debug_prefix[pos] = '\0';
    ctx->debug_prefix_len = pos;
}

PT_Status PT_EnableDebugBroadcast(PT_Context *pub_ctx, unsigned short port)
{
    PT_Context_Internal *ctx = (PT_Context_Internal *)pub_ctx;
    if (!ctx) return PT_ERR_INVALID_ARG;

    ctx->debug_port = port ? port : PT_DEBUG_PORT;
    pt_build_debug_prefix(ctx);

    CLOG_INFO("Debug broadcast enabled on port %u", ctx->debug_port);
    return PT_OK;
}

void PT_DebugSend(PT_Context *pub_ctx, const char *msg, size_t len)
{
    PT_Context_Internal *ctx = (PT_Context_Internal *)pub_ctx;
    static char debug_buf[256];
    int total;
    int avail;

    if (!ctx || !ctx->debug_port || !msg || len == 0) return;

    /* Build: prefix + message + newline */
    memcpy(debug_buf, ctx->debug_prefix, (size_t)ctx->debug_prefix_len);
    total = ctx->debug_prefix_len;

    avail = (int)sizeof(debug_buf) - total - 2; /* room for msg + newline */
    if (len > (size_t)avail) len = (size_t)avail;
    memcpy(debug_buf + total, msg, len);
    total += (int)len;
    debug_buf[total++] = '\n';

    ctx->platform_ops->udp_broadcast(ctx, ctx->debug_port,
                                     debug_buf, (size_t)total);
}

void PT_DisableDebugBroadcast(PT_Context *pub_ctx)
{
    PT_Context_Internal *ctx = (PT_Context_Internal *)pub_ctx;
    if (!ctx) return;

    if (ctx->debug_port != 0) {
        CLOG_INFO("Debug broadcast disabled");
    }
    ctx->debug_port = 0;
}
