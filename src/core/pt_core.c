/*
 * pt_core.c -- PeerTalk core: init, shutdown, callbacks, peer management
 */

#include "pt_internal.h"

#include <string.h>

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
static int pt_ip_cmp(unsigned long a, unsigned long b)
{
    return memcmp(&a, &b, 4);   /* four bytes, in network order */
}

/* 127.0.0.1, in network byte order like every address here. */
static unsigned long pt_loopback_ip(void)
{
    /* the byte a first value would set is written below */
    unsigned long ip = 0;   /* mull-ignore: cxx_init_const */
    unsigned char *b = (unsigned char *)&ip;

    b[0] = 127;
    b[3] = 1;
    return ip;
}

static unsigned long pt_local_ip_for(const PT_Context_Internal *ctx,
                              unsigned long peer_ip)
{
    int i;

    /* only a peer on loopback (the tests) sees us there */
    if (*(const unsigned char *)&peer_ip == 127) return pt_loopback_ip();
    for (i = 0; i < ctx->own_count; i++) {
        if (ctx->own_mask[i] != 0 &&
            ((ctx->own_ip[i] ^ peer_ip) & ctx->own_mask[i]) == 0) {
            return ctx->own_ip[i];
        }
    }
    return ctx->local_ip;
}

/* The address the peers see: of a connected one, else of any known one,
   else the one announcements leave from (0 with no network). */
static unsigned long pt_self_ip(const PT_Context_Internal *ctx)
{
    const PT_Peer_Internal *any = NULL;
    int i;

    for (i = 0; i < ctx->peer_top; i++) {
        const PT_Peer_Internal *p = &ctx->peers[i];

        if (!p->in_use) continue;
        if (p->state == PT_PEER_CONNECTED) {
            return pt_local_ip_for(ctx, p->ip_addr);
        }
        if (!any) any = p;
    }
    return any ? pt_local_ip_for(ctx, any->ip_addr) : ctx->local_ip;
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

const char *pt_who(const PT_Peer_Internal *peer)
{
    return peer->name[0] != '\0' ? peer->name : peer->addr_str;
}

/* ------------------------------------------------------------------ */
/* Error firing                                                        */
/* ------------------------------------------------------------------ */

void pt_fire_error(PT_Context_Internal *ctx,
                   PT_Peer_Internal *peer,
                   PT_Status err, const char *desc)
{
    CLOG_WARN("Error %d: %s %s", (int)err, desc ? desc : "",
              peer ? peer->addr_str : "");
    if (ctx->callbacks.on_error) {
        ctx->callbacks.on_error((PT_Peer *)peer, err, desc,
                                ctx->callbacks.on_error_data);
    }
}

int pt_warn_due(const PT_Context_Internal *ctx, unsigned long *last)
{
    if (pt_age(last, ctx->current_time) < PT_WARN_INTERVAL && *last != 0) {
        return 0;
    }
    *last = ctx->current_time;
    return 1;
}

/* ------------------------------------------------------------------ */
/* Peer management                                                     */
/* ------------------------------------------------------------------ */

PT_Peer_Internal *pt_find_peer_by_ip(PT_Context_Internal *ctx,
                                     unsigned long ip)
{
    int i;
    for (i = 0; i < ctx->peer_top; i++) {
        if (ctx->peers[i].in_use && ctx->peers[i].ip_addr == ip) {
            return &ctx->peers[i];
        }
    }
    return NULL;
}

size_t pt_at_most(size_t n, size_t limit)
{
    /* at the limit both give the same */
    return n > limit ? limit : n;   /* mull-ignore: cxx_gt_to_ge */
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
    peer->last_fast = 0;
}

/* Cancel a dial in flight: release the half-open transport.  Does not touch peer->state. */
static void pt_abort_dial(PT_Context_Internal *ctx, PT_Peer_Internal *peer)
{
    ctx->platform_ops->tcp_disconnect(ctx, peer);
    peer->dial = PT_DIAL_IDLE;
}

static const char *pt_dial_text(const PT_Peer_Internal *peer,
                                PT_Status status)
{
    static const char *const why[] = {
        "Connection failed", "Connection refused", "Peer unreachable",
        "Connection timed out"
    };
    return status == PT_ERR_NO_ROOM ? PT_NO_ROOM_TEXT
                                    : why[peer->dial_why];
}

/* Tell the app a dial failed.  One it asked for is always reported; auto-mesh
   retries every 2 s, so its failures are reported once a minute a peer. */
static void pt_report_dial(PT_Context_Internal *ctx, PT_Peer_Internal *peer,
                           PT_Status status)
{
    if (peer->auto_dial && !pt_warn_due(ctx, &peer->dial_warned)) return;
    if (peer->dial_why == PT_WHY_FULL) status = PT_ERR_NO_ROOM;
    pt_fire_error(ctx, peer, status, pt_dial_text(peer, status));
}

/* An outbound dial failed or timed out: abort it, mark the peer
   DISCONNECTED and tell the app. */
static void pt_fail_dial(PT_Context_Internal *ctx, PT_Peer_Internal *peer,
                         PT_Status status)
{
    pt_abort_dial(ctx, peer);
    peer->state = PT_PEER_DISCONNECTED;
    pt_report_dial(ctx, peer, status);
}

/* We connected, and the link ended before the far end said a word: a full
   Mac, for one.  To the application the dial failed; auto-mesh waits longer
   each time. */
static void pt_silent_dial(PT_Context_Internal *ctx, PT_Peer_Internal *peer)
{
    peer->silent_at = ctx->current_time;
    peer->backoff = (unsigned char)(peer->backoff == 0 ? 2 :
        pt_at_most((size_t)peer->backoff * 2, PT_BACKOFF_MAX));
    pt_report_dial(ctx, peer, PT_ERR_DIAL_FAILED);
}

PT_Peer_Internal *pt_alloc_peer(PT_Context_Internal *ctx)
{
    int i;
    for (i = 0; i < ctx->max_peers; i++) {
        PT_Peer_Internal *p = &ctx->peers[i];
        if (!p->in_use) {
            /* Clear non-buffer fields individually to preserve
               buffer pointers set during pt_memory_allocate */
            p->name[0] = '\0';
            p->state = PT_PEER_DISCOVERED;
            p->ip_addr = 0;
            p->addr_str[0] = '\0';
            p->app_data = NULL;
            p->last_seen = 0;
            p->last_tcp_activity = 0;
            p->last_udp = 0;
            p->last_tcp_send = 0;
            p->connect_start = 0;
            p->mesh_wait = 0;
            p->dial = PT_DIAL_IDLE;
            p->inbound = 0;
            p->linked = 0;
            p->auto_dial = 0;
            p->held = 0;
            p->reported = 0;
            p->dial_why = PT_WHY_UNKNOWN;
            p->dial_warned = 0;
            p->backoff = 0;
            p->in_use = 1;
            if (i >= ctx->peer_top) ctx->peer_top = i + 1;
            pt_peer_reset_rx(p);
            p->reassembly_type = 0;
            pt_platform_peer_clear(&p->platform_peer);
            return p;
        }
    }
    return NULL;
}

/* A new call from a peer we are connected to.  What it sent on the old link
   first, a goodbye above all, may still be unread: between two polls it can
   have left and called again.  One receive buffer of it is read at once; a
   link with more stays, PT_Poll reads on, and the peer calls again. */
static void pt_read_old_link(PT_Context_Internal *ctx, PT_Peer_Internal *peer)
{
    size_t got = 0;

    while (peer->state == PT_PEER_CONNECTED && got < peer->tcp_recv_size) {
        long n = ctx->platform_ops->tcp_read(ctx, peer);
        if (n == 0) break;
        if (n < 0) {   /* mull-ignore: cxx_lt_to_le, 0 has just left */
            pt_drain_disconnect(ctx, peer);
            break;
        }
        got += (size_t)n;
        pt_messaging_process_tcp_data(ctx, peer);
    }
}

/* A live peer sends a keepalive at least every interval.  It sends them
   further apart while its fast messages arrive, so those count for it
   too. */
static int pt_link_quiet(const PT_Context_Internal *ctx,
                         const PT_Peer_Internal *peer)
{
    if (peer->last_udp != 0 &&
        PT_ELAPSED(ctx->current_time, peer->last_udp) <=
            PT_KEEPALIVE_INTERVAL + 1) return 0;
    return PT_ELAPSED(ctx->current_time, peer->last_tcp_activity) >
           PT_KEEPALIVE_INTERVAL + 1;
}

/* T020: peer already connected.  Two cases replace the link, and both
   report it: whatever was queued on the old one is lost. Returns 0 if the
   old link stays. */
static int pt_drop_for_incoming(PT_Context_Internal *ctx,
                                PT_Peer_Internal *peer,
                                unsigned long peer_ip)
{
    /* Deterministic simultaneous-connect rule: the connection dialed
       BY THE LOWER-IP PEER wins.  The connect_start tiebreaker below
       only fires while OUR outbound is still pending; if our own
       outbound completed before this incoming arrived we land here
       instead.  If our live connection is that outbound and the
       remote has a lower IP, the remote keeps its outbound and drops
       ours -- so blindly rejecting here leaves each side holding a
       DIFFERENT connection and BOTH abort (~200ms later, reason 2),
       looping forever on slow links.  Adopt the incoming instead. */
    if (!peer->inbound &&
        pt_ip_cmp(pt_local_ip_for(ctx, peer_ip), peer_ip) > 0) {
        CLOG_INFO("Tiebreaker: replacing our outbound with incoming "
                  "(lower IP wins)");
    } else if (pt_link_quiet(ctx, peer)) {
        /* A live peer sends at least a keepalive per interval: this one
           restarted and the old connection is a corpse. */
        CLOG_INFO("%s reconnected, dropping the old link", pt_who(peer));
    } else {
        CLOG_INFO("Rejecting duplicate incoming from %s "
                  "(already connected)", pt_who(peer));
        return 0;
    }
    /* a link of ours that never spoke is no failed dial: theirs is here */
    pt_handle_peer_disconnect(ctx, peer, peer->linked ? PT_DISCONNECT_ERROR
                                                      : PT_QUIT);
    return 1;
}

/* 1 once the connected peer's slot is free for the link in hand. */
static int pt_clear_for_incoming(PT_Context_Internal *ctx,
                                 PT_Peer_Internal *peer,
                                 unsigned long peer_ip)
{
    int clear = 1;

    /* callbacks run in here while the new link belongs to no peer yet:
       nothing they call may free that link */
    ctx->adopting = 1;
    pt_read_old_link(ctx, peer);
    if (peer->state == PT_PEER_CONNECTED) {
        clear = pt_drop_for_incoming(ctx, peer, peer_ip);
    }
    ctx->adopting = 0;
    return clear;
}

/* Our own dial to a caller is still under way, and only one of the two
   links may stay.  1 if it is ours that goes. */
static int pt_dial_gives_way(PT_Context_Internal *ctx, PT_Peer_Internal *peer,
                             unsigned long peer_ip)
{
    if (pt_ip_cmp(pt_local_ip_for(ctx, peer_ip), peer_ip) >= 0) {
        /* We should NOT initiate (higher IP, or the same: loopback) --
           cancel outgoing, accept incoming */
        CLOG_INFO("Tiebreaker: cancelling outgoing, accepting incoming");
    } else if (PT_ELAPSED(ctx->current_time, peer->connect_start) >=
               PT_DIAL_STUCK) {
        /* On a LAN a dial this old is not getting through (their end
           blocks it), and theirs has. */
        CLOG_INFO("Our dial is stuck, accepting incoming");
    } else {
        /* We ARE the initiator (lower IP) -- reject incoming,
           let our outgoing complete */
        CLOG_INFO("Tiebreaker: rejecting incoming, keeping outgoing");
        return 0;
    }
    pt_abort_dial(ctx, peer);
    return 1;
}

/* No room for another machine, whether a slot or a link: tell the app,
   once a minute. */
void pt_no_room(PT_Context_Internal *ctx)
{
    if (pt_warn_due(ctx, &ctx->slots_warned)) {
        pt_fire_error(ctx, NULL, PT_ERR_NO_ROOM, PT_NO_ROOM_TEXT);
    }
}

/* Every link is taken: tell the network, and the app once a minute. */
void pt_no_link(PT_Context_Internal *ctx)
{
    pt_discovery_broadcast_flag(ctx, PT_DISCOVERY_FLAG_FULL);
    pt_no_room(ctx);
}

/* A slot for a caller never heard of; NULL if every one is taken, or no
   peer can be at its address. */
static PT_Peer_Internal *pt_new_caller(PT_Context_Internal *ctx,
                                       unsigned long peer_ip)
{
    PT_Peer_Internal *peer;

    if (!pt_ip_may_be_peer(ctx, peer_ip)) return NULL;
    peer = pt_alloc_peer(ctx);
    if (!peer) {
        /* No room. The transport was never adopted by a peer slot, so the
           platform layer that accepted it owns the teardown -- POSIX's
           accept path closes the fd when it finds no peer took it (T069
           guard), MacTCP/OT tear down likewise.  Core must NOT close here:
           a core-side POSIX close() would be a second close of the same fd
           (double-close / fd-reuse hazard) and would reach across the
           platform seam. */
        pt_no_room(ctx);
        return NULL;
    }
    if (!pt_memory_lend(ctx, peer)) {
        peer->in_use = 0;   /* before the app looks at its peer list */
        pt_no_link(ctx);       /* a stranger we cannot hold is not kept */
        return NULL;
    }
    peer->ip_addr = peer_ip;
    pt_format_ip(peer_ip, peer->addr_str);
    peer->run = 0;                  /* it has not announced to us */
    ctx->peer_count++;
    return peer;
}

/* Tell the app the link is up.  A caller it has not had yet is found first,
   and what it does then may leave nothing to tell. */
void pt_announce(PT_Context_Internal *ctx, PT_Peer_Internal *peer)
{
    if (!peer->reported) {
        pt_report_found(ctx, peer);
        if (peer->state != PT_PEER_CONNECTED) return;
    }
    peer->linked = 1;
    peer->backoff = 0;
    if (ctx->callbacks.on_connected) {
        ctx->callbacks.on_connected((PT_Peer *)peer,
                                    ctx->callbacks.on_connected_data);
    }
}

PT_Peer_Internal *pt_handle_incoming_connection(PT_Context_Internal *ctx,
                                                unsigned long peer_ip,
                                                const PT_PlatformPeer *ppeer)
{
    PT_Peer_Internal *peer;

    /* not before PT_StartDiscovery: Open Transport listens from PT_Init */
    if (!ctx->discovery_listening) return NULL;

    if (pt_discovery_is_other_app(ctx, peer_ip)) {
        CLOG_DEBUG("Refusing a connection from another program");
        return NULL;
    }

    peer = pt_find_peer_by_ip(ctx, peer_ip);

    if (peer && peer->state == PT_PEER_CONNECTED &&
        !pt_clear_for_incoming(ctx, peer, peer_ip)) return NULL;

    /* T021/T022: IP tiebreaker -- our outbound still in progress */
    if (peer && peer->dial > PT_DIAL_IDLE &&
        !pt_dial_gives_way(ctx, peer, peer_ip)) return NULL;

    if (!peer) peer = pt_new_caller(ctx, peer_ip);
    else if (!pt_memory_lend(ctx, peer)) {
        pt_no_link(ctx);
        return NULL;
    }
    if (!peer) return NULL;

    /* Accept the connection.  A slot without a link has empty buffers: a
       new one, or left so by pt_handle_peer_disconnect. */
    peer->platform_peer = *ppeer;
    peer->state = PT_PEER_CONNECTED;
    peer->txq_holder = NULL;    /* the new link takes the queue over */
    peer->dial = PT_DIAL_IDLE;
    peer->inbound = 1;
    peer->last_tcp_activity = ctx->current_time;
    peer->last_tcp_send = ctx->current_time;
    peer->mesh_wait = 0;
    peer->held = 0;

    CLOG_INFO("Incoming TCP connection from %s accepted", pt_who(peer));
    /* a caller not found yet: his first frame has his name */
    if (peer->reported) pt_announce(ctx, peer);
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
    /* discovery may have been stopped for a while: give the peer the full
       time to be redialled before it counts as lost.  Not after a link that
       never spoke: a frozen program's system accepts those for ever */
    if (peer->linked || !peer->last_seen) peer->last_seen = ctx->current_time;

    CLOG_INFO("Peer %s disconnected (reason: %d)",
              pt_who(peer), (int)reason);

    /* a link that ends before anything was heard was never told of */
    if (!peer->linked) {
        if (!peer->inbound && reason != PT_QUIT) pt_silent_dial(ctx, peer);
    } else if (ctx->callbacks.on_disconnected) {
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
        /* one never heard was still a dial: dropped without a word */
        pt_handle_peer_disconnect(ctx, peer, peer->linked
                                  ? PT_DISCONNECT_ERROR : PT_QUIT);
    } else if (peer->dial > PT_DIAL_IDLE) {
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
    /* lost only if found: a silent caller goes as he came */
    if (ctx->callbacks.on_peer_lost && peer->reported) {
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

    peer->dial = PT_DIAL_IDLE;

    if (ok) {
        peer->state = PT_PEER_CONNECTED;
        peer->inbound = 0;
        peer->linked = 0;       /* until he says something */
        peer->last_tcp_activity = ctx->current_time;
        CLOG_INFO("TCP connected to %s", pt_who(peer));
        pt_messaging_send_hello(ctx, peer);
    } else {
        pt_fail_dial(ctx, peer, PT_ERR_DIAL_FAILED);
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
    if (peer->state == PT_PEER_CONNECTED) {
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
/* Public API: Lifecycle                                               */
/* ------------------------------------------------------------------ */

/* Copy name, or the default for "", into dst (PT_NAME_MAX + 1 bytes).
   0 if it is too long, which leaves dst alone. */
static int copy_name(char *dst, const char *name)
{
    if (strlen(name) > PT_NAME_MAX) {
        CLOG_ERR("Name too long (%d bytes at most): %.40s", PT_NAME_MAX, name);
        return 0;
    }
    if (name[0] == '\0') name = PT_DEFAULT_NAME;
    memcpy(dst, name, strlen(name) + 1);
    return 1;
}

PT_Status PT_Init(PT_Context **out_ctx, const char *name)
{
    PT_Context_Internal *ctx;
    char checked[PT_NAME_MAX + 1];
    PT_Status status;

    if (!out_ctx) return PT_ERR_INVALID_ARG;
    *out_ctx = NULL;
    if (!name || !copy_name(checked, name)) return PT_ERR_INVALID_ARG;

    /* Toolbox set-up on a Mac, nothing here: no stand-in can tell */
    pt_platform_prepare();   /* mull-ignore: cxx_remove_void_call */

    ctx = (PT_Context_Internal *)pt_sys_alloc(sizeof(PT_Context_Internal));
    if (!ctx) {
        CLOG_ERR("PT_Init: out of memory");
        return PT_ERR_NO_MEMORY;
    }
    memset(ctx, 0, sizeof(*ctx));

    memcpy(ctx->name, checked, strlen(checked) + 1);
    /* this run's number: never 0, which is "unknown" */
    ctx->discovery_pkt[PT_DISCOVERY_RUN] = (unsigned char)pt_platform_time();
    if (ctx->discovery_pkt[PT_DISCOVERY_RUN] == 0) {
        ctx->discovery_pkt[PT_DISCOVERY_RUN] = 1;
    }
    pt_discovery_build_packet(ctx);

    /* Default all message types to PT_RELIABLE */
    memset(ctx->message_types, PT_RELIABLE, sizeof(ctx->message_types));

    /* The platform may size these from the memory it has. */
    if (pt_memory_allocate(ctx) != 0) {
        CLOG_ERR("PT_Init: out of memory for the peer buffers");
        pt_sys_free(ctx);
        return PT_ERR_NO_MEMORY;
    }

    ctx->platform_ops = PT_PLATFORM_OPS();

    status = ctx->platform_ops->init(ctx);
    if (status != PT_OK) {
        pt_memory_free(ctx);
        pt_sys_free(ctx);
        return status;
    }

    pt_platform_log_info();   /* mull-ignore: cxx_remove_void_call, a log line */
    CLOG_INFO("PeerTalk initialized: name='%s', max_peers=%d",
              ctx->name, ctx->max_peers);

    *out_ctx = (PT_Context *)ctx;
    return PT_OK;
}

/* PT_Poll, PT_Disconnect and PT_DisconnectAll run app callbacks, and a
   callback may call PT_Shutdown.  Each brackets its work with these, and
   the teardown waits until the outermost one returns. */
static void pt_shutdown_now(PT_Context_Internal *ctx);

static void pt_api_enter(PT_Context_Internal *ctx)
{
    ctx->api_depth++;
}

static void pt_api_leave(PT_Context_Internal *ctx)
{
    if (--ctx->api_depth == 0 && ctx->shutdown_pending) pt_shutdown_now(ctx);
}

void PT_Shutdown(PT_Context *pub_ctx)
{
    PT_Context_Internal *ctx = (PT_Context_Internal *)pub_ctx;

    if (!ctx) return;

    if (ctx->api_depth > 0) {
        /* no more callbacks: the app is finished with us */
        memset(&ctx->callbacks, 0, sizeof(ctx->callbacks));
        ctx->shutdown_pending = 1;
        return;
    }
    pt_shutdown_now(ctx);
}

static void pt_shutdown_now(PT_Context_Internal *ctx)
{
    /* Broadcast leave on the discovery channel so lobby peers
     * remove us immediately instead of waiting for the 15s timeout.
     * Must happen before callbacks are cleared and UDP is torn down. */
    pt_discovery_broadcast_flag(ctx, PT_DISCOVERY_FLAG_LEAVE);

    /* FR-012: Clear all callbacks before teardown so no callbacks
       fire during shutdown (T024) */
    memset(&ctx->callbacks, 0, sizeof(ctx->callbacks));
    /* and stop the debug channel: a log sink calling PT_DebugSend must not
       send through streams the backend has released */
    ctx->debug_port = 0;

    /* The links are not closed one by one: nothing polls after this, so a
       close could not be completed, and waiting for one would hang the
       machine.  The backend drops them all (OT OTSndDisconnect, MacTCP
       TCPAbort, POSIX close()).  The leave broadcast above is what makes the
       partner report PT_QUIT; it releases the connection on hearing it and
       may discard TCP data it had not read. */
    ctx->platform_ops->shutdown(ctx);
    pt_memory_free(ctx);

    CLOG_INFO("PeerTalk shutdown complete");

    pt_sys_free(ctx);
}

/* ------------------------------------------------------------------ */
/* Public API: Discovery                                               */
/* ------------------------------------------------------------------ */

/* True if any peer is connected or being dialled, or a caller's link is
   about to be adopted. */
static int pt_has_live_transport(const PT_Context_Internal *ctx)
{
    int i;
    if (ctx->adopting) return 1;
    for (i = 0; i < ctx->peer_top; i++) {
        if (ctx->peers[i].in_use &&
            (ctx->peers[i].state == PT_PEER_CONNECTED ||
             ctx->peers[i].dial > PT_DIAL_IDLE)) {
            return 1;
        }
    }
    return 0;
}

/* Returns the first failure. */
static PT_Status pt_listen_all(PT_Context_Internal *ctx)
{
    PT_Status disc, msg, tcp;

    disc = ctx->platform_ops->udp_listen(ctx, PT_DISCOVERY_PORT);
    msg = ctx->platform_ops->udp_listen(ctx, PT_UDP_MSG_PORT);
    tcp = ctx->platform_ops->tcp_listen(ctx);
    if (disc != PT_OK) return disc;
    return msg != PT_OK ? msg : tcp;
}

PT_Status PT_SetAppID(PT_Context *pub_ctx, const char *app_id)
{
    PT_Context_Internal *ctx = (PT_Context_Internal *)pub_ctx;
    size_t len;

    if (!ctx) return PT_ERR_INVALID_ARG;
    if (!app_id) app_id = "";
    len = strlen(app_id);
    if (ctx->discovery_listening || len > PT_APP_ID_MAX) {
        CLOG_ERR("PT_SetAppID refused (%d bytes at most, before discovery): "
                 "%.40s", PT_APP_ID_MAX, app_id);
        return PT_ERR_INVALID_ARG;
    }
    memcpy(ctx->app_id, app_id, len + 1);
    pt_discovery_build_packet(ctx);
    return PT_OK;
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
    /* any time that has passed: due at once */
    ctx->discovery_timer = 0;   /* mull-ignore: cxx_assign_const */

    /* Ask for all three whatever fails: a backend heals only what it has
       been asked for, and a peer announced without a listener is one nobody
       can call. */
    status = pt_listen_all(ctx);
    ctx->listen_pending = status != PT_OK;
    if (status != PT_OK) {
        ctx->listen_timer = pt_platform_time() + PT_LISTEN_RETRY;
        return status;
    }

    CLOG_INFO("Discovery started");
    return PT_OK;
}

int PT_IsListening(const PT_Context *pub_ctx)
{
    const PT_Context_Internal *ctx = (const PT_Context_Internal *)pub_ctx;
    return ctx && ctx->discovery_listening && !ctx->listen_pending;
}

/* What a failed PT_StartDiscovery could not open, now and then again. */
static void pt_listen_again(PT_Context_Internal *ctx)
{
    if (!pt_interval_due(&ctx->listen_timer, ctx->current_time,
                         PT_LISTEN_RETRY) ||
        pt_listen_all(ctx) != PT_OK) return;
    ctx->listen_pending = 0;
    CLOG_INFO("Discovery started");
}

void PT_StopAnnouncing(PT_Context *pub_ctx)
{
    PT_Context_Internal *ctx = (PT_Context_Internal *)pub_ctx;
    if (!ctx) return;

    ctx->discovery_active = 0;
    CLOG_INFO("Discovery broadcasting stopped (still listening)");
}

/* ------------------------------------------------------------------ */
/* Public API: Connections                                             */
/* ------------------------------------------------------------------ */

static PT_Status pt_dial(PT_Context_Internal *ctx, PT_Peer_Internal *peer)
{
    PT_Status status;

    peer->dial_why = PT_WHY_UNKNOWN;

    status = ctx->platform_ops->tcp_connect(ctx, peer);
    if (status != PT_OK) return status;

    /* the clock as it is now: the last poll may be long past */
    peer->connect_start = pt_platform_time();
    peer->dial = PT_DIAL_PENDING;
    CLOG_INFO("Connecting to %s...", pt_who(peer));
    return PT_OK;
}

/* Dial unless there is a link, or a dial, already.  Kept out of line: put
   into PT_Connect too it is 170 bytes more code on a 68000. */
static PT_NOINLINE PT_Status pt_connect(PT_Context_Internal *ctx,
                                        PT_Peer_Internal *peer)
{
    if (peer->state == PT_PEER_CONNECTED) return PT_OK;

    if (peer->dial != PT_DIAL_IDLE) return PT_OK;   /* already dialling */
    /* a new link reuses the queue the old one is still draining */
    if (peer->txq_holder) {
        peer->dial = PT_DIAL_WAITING;
        return PT_OK;
    }
    if (!pt_memory_lend(ctx, peer)) {
        if (!pt_memory_closing(ctx)) return PT_ERR_NO_ROOM;
        peer->dial = PT_DIAL_WAITING;   /* a link is on its way out */
        return PT_OK;
    }
    return pt_dial(ctx, peer);
}

PT_Status PT_Connect(PT_Context *pub_ctx, PT_Peer *pub_peer)
{
    PT_Context_Internal *ctx = (PT_Context_Internal *)pub_ctx;
    PT_Peer_Internal *peer = (PT_Peer_Internal *)pub_peer;
    PT_Status status;

    if (!ctx || !peer || !peer->in_use) return PT_ERR_INVALID_ARG;

    peer->auto_dial = 0;
    peer->held = 0;
    status = pt_connect(ctx, peer);
    /* only a log line hangs on it: the failure was reported already */
    if (status != PT_OK) {   /* mull-ignore: cxx_ne_to_eq */
        CLOG_WARN("Cannot dial %s: %s", peer->addr_str,
                  pt_dial_text(peer, status));
    }
    return status;
}

void PT_Disconnect(PT_Context *pub_ctx, PT_Peer *pub_peer)
{
    PT_Context_Internal *ctx = (PT_Context_Internal *)pub_ctx;
    PT_Peer_Internal *peer = (PT_Peer_Internal *)pub_peer;

    if (!ctx || !peer) return;
    if (peer->state != PT_PEER_CONNECTED) return;

    pt_api_enter(ctx);
    pt_messaging_send_goodbye(ctx, peer);
    peer->held = 1;     /* before the callback, which may call PT_Connect */
    pt_handle_peer_disconnect(ctx, peer, PT_QUIT);
    pt_api_leave(ctx);
}

void PT_DisconnectAll(PT_Context *pub_ctx)
{
    PT_Context_Internal *ctx = (PT_Context_Internal *)pub_ctx;
    int i;

    if (!ctx) return;

    pt_api_enter(ctx);
    for (i = 0; i < ctx->peer_top; i++) {
        if (ctx->peers[i].in_use) {
            PT_Disconnect(pub_ctx, (PT_Peer *)&ctx->peers[i]);
        }
    }
    pt_api_leave(ctx);
}

int PT_Leave(PT_Context *pub_ctx)
{
    if (!pub_ctx) return 0;
    PT_EnableAutoMesh(pub_ctx, 0);
    PT_DisconnectAll(pub_ctx);
    return PT_IsClosing(pub_ctx);
}

/* ------------------------------------------------------------------ */
/* Public API: Messaging                                               */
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

/* PT_Send is defined in pt_messaging.c */

/* ------------------------------------------------------------------ */
/* Public API: Event Loop                                              */
/* ------------------------------------------------------------------ */

unsigned long pt_clamp_stamp(unsigned long then, unsigned long now)
{
    /* equal times give the same answer either way; now is never 0 */
    return then > now ? now : then;   /* mull-ignore: cxx_gt_to_ge */
}

unsigned long pt_age(unsigned long *stamp, unsigned long now)
{
    *stamp = pt_clamp_stamp(*stamp, now);
    return now - *stamp;
}

/* Fixed-interval timer.  Returns 1 and re-arms *next to now + interval when
   it is due, else 0.  A *next armed further ahead than one interval means
   the clock stepped back (or TickCount wrapped); re-arm rather than stay
   silent for the whole step. */
int pt_interval_due(unsigned long *next, unsigned long now,
                    unsigned long interval)
{
    if (now < *next && *next - now <= interval) return 0;
    *next = now + interval;
    return 1;
}

/* 1 once a link counts as dead.  A TCP that backs off between resends can be
   silent for longer than PT_TCP_TIMEOUT on a lossy network, so a peer whose
   fast messages still arrive gets PT_TCP_STALLED seconds. */
static int pt_link_dead(const PT_Context_Internal *ctx,
                        const PT_Peer_Internal *peer)
{
    unsigned long silent;

    if (peer->last_tcp_activity == 0) return 0;
    silent = PT_ELAPSED(ctx->current_time, peer->last_tcp_activity);
    if (silent < PT_TCP_TIMEOUT) return 0;
    if (silent >= PT_TCP_STALLED || peer->last_udp == 0) return 1;
    return PT_ELAPSED(ctx->current_time, peer->last_udp) >= PT_TCP_TIMEOUT;
}

/* Seconds of TCP silence before a keepalive.  A peer that our fast messages
   reach has another sign of life and needs fewer. */
static unsigned long pt_keepalive_due(const PT_Context_Internal *ctx,
                                      const PT_Peer_Internal *peer)
{
    /* a stamp ahead of the clock wraps to a long time ago: the safe side */
    if (peer->last_fast != 0 &&
        ctx->current_time - peer->last_fast < PT_KEEPALIVE_INTERVAL)
        return PT_KEEPALIVE_SPARSE;
    return PT_KEEPALIVE_INTERVAL;
}

/* Per-peer connect/keepalive/inactivity sweep.  Split out of PT_Poll so
   the core-logic unit tests can drive it directly by setting
   ctx->current_time, as with pt_discovery_check_timeouts(). */
void pt_check_peer_timeouts(PT_Context_Internal *ctx)
{
    int i;

    for (i = 0; i < ctx->peer_top; i++) {
        if (!ctx->peers[i].in_use) continue;

        /* A dial made since this poll began is ahead of current_time, and
           rightly; only one ahead of the clock itself is stale. */
        if (ctx->peers[i].connect_start > ctx->current_time &&   /* mull-ignore: cxx_gt_to_ge, clamping now gives now */
            ctx->peers[i].connect_start > pt_platform_time()) {
            ctx->peers[i].connect_start =
                pt_clamp_stamp(ctx->peers[i].connect_start, ctx->current_time);
        }
        ctx->peers[i].last_tcp_send =
            pt_clamp_stamp(ctx->peers[i].last_tcp_send, ctx->current_time);
        ctx->peers[i].last_tcp_activity =
            pt_clamp_stamp(ctx->peers[i].last_tcp_activity, ctx->current_time);
        ctx->peers[i].last_udp =
            pt_clamp_stamp(ctx->peers[i].last_udp, ctx->current_time);

        /* TCP connect timeout */
        if (ctx->peers[i].dial > PT_DIAL_IDLE &&
            PT_ELAPSED(ctx->current_time, ctx->peers[i].connect_start) >=
                PT_CONNECT_TIMEOUT) {
            CLOG_WARN("Connect timeout for %s", pt_who(&ctx->peers[i]));
            ctx->peers[i].dial_why = PT_WHY_TIMEOUT;
            pt_fail_dial(ctx, &ctx->peers[i], PT_ERR_DIAL_FAILED);
        }

        /* TCP keepalive — send if no TCP data sent recently */
        if (ctx->peers[i].state == PT_PEER_CONNECTED &&
            PT_ELAPSED(ctx->current_time, ctx->peers[i].last_tcp_send) >=
                pt_keepalive_due(ctx, &ctx->peers[i])) {
            pt_messaging_send_keepalive(ctx, &ctx->peers[i]);
        }

        /* TCP inactivity timeout */
        if (ctx->peers[i].state == PT_PEER_CONNECTED &&
            pt_link_dead(ctx, &ctx->peers[i])) {
            CLOG_WARN("TCP timeout for %s", pt_who(&ctx->peers[i]));
            pt_handle_peer_disconnect(ctx, &ctx->peers[i],
                                      PT_TIMEOUT);
        }
    }
}

/* 1 once the higher IP has waited long enough for the lower one's dial: it
   may be unable to reach us (our firewall), though we can reach it. */
static int pt_mesh_waited(PT_Context_Internal *ctx, PT_Peer_Internal *p)
{
    if (pt_ip_cmp(pt_local_ip_for(ctx, p->ip_addr), p->ip_addr) == 0) return 0;
    if (p->mesh_wait == 0) {
        p->mesh_wait = ctx->current_time ? ctx->current_time : 1;
    }
    return pt_age(&p->mesh_wait, ctx->current_time) >= PT_MESH_FALLBACK;
}

/* Nobody else sees the result of an automatic dial: report a failure. */
static void pt_mesh_dial(PT_Context_Internal *ctx, PT_Peer_Internal *p)
{
    PT_Status status;

    /* every link taken: nothing to report, the next sweep looks again */
    if (!pt_memory_lend(ctx, p) && !pt_memory_closing(ctx)) return;
    p->auto_dial = 1;
    status = pt_connect(ctx, p);
    if (status != PT_OK) pt_report_dial(ctx, p, status);
}

/* Auto-mesh dial sweep.  When enabled, keep a connection open to every
   discovered peer.  Gated on a retry timer so a peer whose dial fails
   instantly (connection refused) is not re-dialed every poll --
   PT_CONNECT_TIMEOUT / connect_start throttles an in-flight dial, and this
   timer throttles the retry after it clears.  The lower IP dials
   (PT_ShouldInitiate), so a pair does not race; the higher one dials only
   after PT_MESH_FALLBACK without a link. */
void pt_mesh_dial_sweep(PT_Context_Internal *ctx)
{
    int i;

    if (!pt_interval_due(&ctx->mesh_dial_timer, ctx->current_time,
                         PT_MESH_RETRY_INTERVAL)) return;

    for (i = 0; i < ctx->peer_top; i++) {
        PT_Peer_Internal *p = &ctx->peers[i];
        if (!p->in_use || p->held || !ctx->auto_mesh) continue;
        /* Only idle, dialable peers: a waiting dial is the app's and still
           to be made. */
        if (p->dial != PT_DIAL_IDLE ||
            (p->state != PT_PEER_DISCOVERED &&
             p->state != PT_PEER_DISCONNECTED)) {
            continue;
        }
        if (p->backoff &&
            pt_age(&p->silent_at, ctx->current_time) < p->backoff) continue;
        if (!PT_ShouldInitiate((const PT_Context *)ctx, (const PT_Peer *)p) &&
            !pt_mesh_waited(ctx, p)) continue;
        p->mesh_wait = 0;
        pt_mesh_dial(ctx, p);
    }
}

/* Make the dials PT_Connect held back, now their queues are free. */
static void pt_dial_held(PT_Context_Internal *ctx)
{
    int i;
    for (i = 0; i < ctx->peer_top; i++) {
        PT_Peer_Internal *p = &ctx->peers[i];
        if (!p->in_use || p->dial >= PT_DIAL_IDLE || p->txq_holder) continue;
        p->dial = PT_DIAL_IDLE;
        {
            PT_Status status = pt_connect(ctx, p);
            if (status != PT_OK) pt_fail_dial(ctx, p, status);
        }
    }
}

/* Push queued bytes, and report peers whose link could not keep them.
   Done here, not in PT_Send, so no callback runs inside a send. */
static void pt_flush_peers(PT_Context_Internal *ctx)
{
    int i;
    /* nothing left queued, and so no send failed: no peer to look at */
    if (!ctx->tx_dirty) return;
    ctx->tx_dirty = 0;                  /* pt_txq_flush sets it again */
    /* mull-ignore-next: cxx_lt_to_le, the slot past the last is free */
    for (i = 0; i < ctx->peer_top; i++) {
        PT_Peer_Internal *p = &ctx->peers[i];
        if (!p->in_use || p->state != PT_PEER_CONNECTED) continue;
        /* a send that fails now is acted on next poll, after UDP has been
           read: the peer may have said it was leaving */
        if (p->tx_failed) {
            pt_handle_peer_disconnect(ctx, p, PT_DISCONNECT_ERROR);
        } else if (p->txq_len > 0) {   /* mull-ignore: cxx_gt_to_ge, flushing nothing does nothing */
            pt_txq_flush(ctx, p);
        }
    }
}

void PT_Poll(PT_Context *pub_ctx)
{
    PT_Context_Internal *ctx = (PT_Context_Internal *)pub_ctx;

    if (!ctx) return;

    /* From inside a callback the events being handled would be handled
       again: messages repeat and others are lost. */
    if (ctx->api_depth > 0) {
        if (pt_warn_due(ctx, &ctx->nest_warned)) {
            CLOG_ERR("PT_Poll called from inside a callback: ignored");
        }
        return;
    }

    pt_api_enter(ctx);
    ctx->current_time = pt_platform_time();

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
        while (guard++ < PT_MAX_EVENTS_PER_POLL && !ctx->shutdown_pending &&
               ctx->platform_ops->next_event(ctx, &ev)) {
            pt_apply_platform_event(ctx, &ev);
        }
    }

    /* Timeout sweeps: discovery and per-peer connect/keepalive/inactivity,
       extracted so the core-logic unit tests can drive each directly with a
       hand-set ctx->current_time.  A partial message has no timeout of its
       own: it lives as long as the link does. */
    pt_flush_peers(ctx);
    /* A callback that called PT_Shutdown: what was queued has gone out,
       and nothing new is started. */
    if (ctx->shutdown_pending) {
        pt_api_leave(ctx);
        return;
    }
    /* Every timeout is in whole seconds, so nothing they would find changes
       within one: looking again costs a 68000 more than the rest of an
       idle poll. */
    if (ctx->current_time != ctx->swept) {
        ctx->swept = ctx->current_time;   /* mull-ignore: cxx_assign_const, looking again finds nothing */
        pt_discovery_check_timeouts(ctx);
        pt_check_peer_timeouts(ctx);
        if (ctx->listen_pending) pt_listen_again(ctx);
    }
    pt_dial_held(ctx);

    /* Maintain the full mesh (no-op unless PT_EnableAutoMesh).  Its timer
       is set to 0 for "now"; a call to find that it is not yet due costs a
       68000 5 % of an empty poll, hence this test.  Unsigned: true at or
       past the timer, and for one more than an interval ahead, armed before
       the clock wrapped. */
    /* mull-ignore-next: cxx_sub_to_add, the sweep asks again */
    if (ctx->mesh_dial_timer - ctx->current_time - 1 >=
        PT_MESH_RETRY_INTERVAL) pt_mesh_dial_sweep(ctx);

    pt_api_leave(ctx);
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

void (PT_OnMessage)(PT_Context *pub_ctx, unsigned char type,
                    PT_MessageCallback cb, void *user_data)
{
    PT_Context_Internal *ctx = (PT_Context_Internal *)pub_ctx;
    if (!ctx) return;
    if (type >= PT_MSG_TYPE_KEEPALIVE) {
        CLOG_WARN("Message type %d is reserved", (int)type);
        return;
    }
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

    for (i = 0; i < ctx->peer_top; i++) {
        if (ctx->peers[i].in_use) {
            if (count == index) {
                return (PT_Peer *)&ctx->peers[i];
            }
            count++;
        }
    }
    return NULL;
}

const char *PT_GetPeerName(const PT_Peer *pub_peer)
{
    const PT_Peer_Internal *peer = (const PT_Peer_Internal *)pub_peer;
    if (!peer) return "";
    return peer->name;
}

/* ip holds the four parts in the order they are written. */
unsigned long pt_ip_number(unsigned long ip)
{
    const unsigned char *b = (const unsigned char *)&ip;

    return ((unsigned long)b[0] << 24) | ((unsigned long)b[1] << 16) |
           ((unsigned long)b[2] << 8) | (unsigned long)b[3];
}

unsigned long PT_GetPeerIP(const PT_Peer *pub_peer)
{
    const PT_Peer_Internal *peer = (const PT_Peer_Internal *)pub_peer;
    return peer ? pt_ip_number(peer->ip_addr) : 0;
}

unsigned long PT_GetLocalIP(const PT_Context *pub_ctx, const PT_Peer *pub_peer)
{
    const PT_Context_Internal *ctx = (const PT_Context_Internal *)pub_ctx;
    const PT_Peer_Internal *peer = (const PT_Peer_Internal *)pub_peer;

    if (!ctx) return 0;
    return pt_ip_number(peer ? pt_local_ip_for(ctx, peer->ip_addr)
                             : pt_self_ip(ctx));
}

const char *PT_GetPeerAddress(const PT_Peer *pub_peer)
{
    const PT_Peer_Internal *peer = (const PT_Peer_Internal *)pub_peer;
    if (!peer) return "";
    return peer->addr_str;
}

void PT_SetPeerData(PT_Peer *pub_peer, void *data)
{
    PT_Peer_Internal *peer = (PT_Peer_Internal *)pub_peer;
    if (peer) peer->app_data = data;
}

void *PT_GetPeerData(const PT_Peer *pub_peer)
{
    const PT_Peer_Internal *peer = (const PT_Peer_Internal *)pub_peer;
    return peer ? peer->app_data : NULL;
}

const char *PT_GetLocalAddress(const PT_Context *pub_ctx)
{
    static char local_addr_str[16];
    const PT_Context_Internal *ctx = (const PT_Context_Internal *)pub_ctx;
    unsigned long ip = ctx ? pt_self_ip(ctx) : 0;

    if (ip == 0) return "";
    pt_format_ip(ip, local_addr_str);
    return local_addr_str;
}

PT_PeerState PT_GetPeerState(const PT_Peer *pub_peer)
{
    const PT_Peer_Internal *peer = (const PT_Peer_Internal *)pub_peer;
    if (!peer) return PT_PEER_DISCONNECTED;
    /* neither a failed dial nor a link not yet heard from is told of */
    if (!peer->linked) return PT_PEER_DISCOVERED;
    return peer->state;
}

PT_Status PT_SetName(PT_Context *pub_ctx, const char *name)
{
    PT_Context_Internal *ctx = (PT_Context_Internal *)pub_ctx;
    if (!ctx || !name || !copy_name(ctx->name, name)) {
        return PT_ERR_INVALID_ARG;
    }
    pt_discovery_build_packet(ctx);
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
    ctx->auto_mesh = enable;
    if (enable) {
        int i;
        for (i = 0; i < ctx->peer_top; i++) ctx->peers[i].held = 0;
    }
    /* Dial ASAP on the next poll rather than after a full retry interval. */
    ctx->mesh_dial_timer = 0;   /* mull-ignore: cxx_assign_const, as above */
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

    self_ip = pt_self_ip(ctx);

    if (peer) {
        if (!PT_LINK_UP(peer)) return -1;
        target_ip = peer->ip_addr;
    } else {
        target_ip = self_ip;
    }

    /* Count connected peers + self with IP below target */
    if (pt_ip_cmp(self_ip, target_ip) < 0) rank++;

    for (i = 0; i < ctx->peer_top; i++) {   /* mull-ignore: cxx_lt_to_le, a slot more is not in use */
        if (!ctx->peers[i].in_use) continue;
        if (!PT_LINK_UP(&ctx->peers[i])) continue;
        if (pt_ip_cmp(ctx->peers[i].ip_addr, target_ip) < 0) rank++;
    }

    return rank;
}

/* ------------------------------------------------------------------ */
/* Public API: Debug Broadcast                                         */
/* ------------------------------------------------------------------ */

/* Copy s to at, returning the end. */
static char *put_text(char *at, const char *s)
{
    while (*s) *at++ = *s++;
    return at;
}

/* "[name@address] " in out, which has room for the longest of both.
   Returns its length. */
static size_t debug_prefix(const PT_Context_Internal *ctx, char *out)
{
    char addr[16];
    char *at = out;

    pt_format_ip(ctx->local_ip, addr);
    *at++ = '[';
    at = put_text(at, ctx->name);
    *at++ = '@';
    at = put_text(at, addr);
    at = put_text(at, "] ");
    return (size_t)(at - out);
}

PT_Status PT_StartDebugBroadcast(PT_Context *pub_ctx, unsigned short port)
{
    PT_Context_Internal *ctx = (PT_Context_Internal *)pub_ctx;
    if (!ctx) return PT_ERR_INVALID_ARG;

    ctx->debug_port = port ? port : PT_DEBUG_PORT;

    CLOG_INFO("Debug broadcast enabled on port %u", ctx->debug_port);
    return PT_OK;
}

void PT_DebugSend(PT_Context *pub_ctx, const char *msg, size_t len)
{
    PT_Context_Internal *ctx = (PT_Context_Internal *)pub_ctx;
    static char debug_buf[256];
    size_t total;
    size_t avail;

    if (!ctx || !ctx->debug_port || !msg || len == 0) return;

    /* Build: prefix + message + newline */
    total = debug_prefix(ctx, debug_buf);
    avail = sizeof(debug_buf) - total - 2;      /* room for msg + newline */
    len = pt_at_most(len, avail);
    memcpy(debug_buf + total, msg, len);
    total += len;
    debug_buf[total++] = '\n';

    ctx->platform_ops->udp_broadcast(ctx, ctx->debug_port,
                                     debug_buf, total);
}

void PT_StopDebugBroadcast(PT_Context *pub_ctx)
{
    PT_Context_Internal *ctx = (PT_Context_Internal *)pub_ctx;
    if (!ctx) return;
    ctx->debug_port = 0;
}
