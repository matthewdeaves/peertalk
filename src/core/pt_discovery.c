/*
 * pt_discovery.c -- PeerTalk peer discovery
 *
 * UDP broadcast-based LAN discovery. Peers announce themselves
 * every 2 seconds. Peers not seen for 15 seconds are removed.
 */

#include "pt_internal.h"

/* ------------------------------------------------------------------ */
/* Discovery broadcast                                                 */
/* ------------------------------------------------------------------ */

/*
 * pt_discovery_build_packet -- Pre-build the cached discovery packet.
 * Call after ctx->name or ctx->app_id changes.
 *
 * With an app identity an empty string goes where the name was, then the
 * identity, then the name.  Releases before PT_SetAppID take an empty name
 * for a bad packet and drop it, so they never see such a program.
 */
void pt_discovery_build_packet(PT_Context_Internal *ctx)
{
    size_t namelen, applen;
    size_t at = PT_DISCOVERY_HEADER;

    ctx->discovery_pkt[0] = PT_MAGIC_0;
    ctx->discovery_pkt[1] = PT_MAGIC_1;
    ctx->discovery_pkt[2] = PT_MAGIC_2;
    ctx->discovery_pkt[3] = PT_MAGIC_3;
    ctx->discovery_pkt[4] = PT_WIRE_VERSION;
    ctx->discovery_pkt[5] = PT_DISCOVERY_FLAG_ANNOUNCE;

    applen = strlen(ctx->app_id);
    if (applen > 0) {
        ctx->discovery_pkt[at++] = '\0';
        memcpy(ctx->discovery_pkt + at, ctx->app_id, applen + 1);
        at += applen + 1;
    }

    namelen = strlen(ctx->name);
    memcpy(ctx->discovery_pkt + at, ctx->name, namelen + 1);
    ctx->discovery_pkt_len = at + namelen + 1;
}

static int pt_is_own_ip(const PT_Context_Internal *ctx, unsigned long ip)
{
    int i;
    if (ip == ctx->local_ip) return 1;
    for (i = 0; i < ctx->own_count; i++) {
        if (ip == ctx->own_ip[i]) return 1;
    }
    return 0;
}

/* The broadcast address of one of our subnets?  A /31 and a /32 have none. */
static int pt_is_subnet_broadcast(const PT_Context_Internal *ctx,
                                  unsigned long ip)
{
    int i;
    for (i = 0; i < ctx->own_count; i++) {
        unsigned long host = ~ctx->own_mask[i] & 0xFFFFFFFFUL;

        if (pt_ip_number(host) > 1 && ip == (ctx->own_ip[i] | host)) return 1;
    }
    return 0;
}

/* No network but loopback, and an address of our own there: what a program
   is given that stands in for a network, to run several on one machine.
   (A real loopback interface is not counted among our addresses.) */
static int pt_on_loopback(const PT_Context_Internal *ctx)
{
    int i;
    for (i = 0; i < ctx->own_count; i++) {
        if (*(const unsigned char *)&ctx->own_ip[i] == 127) return 1;
    }
    return 0;
}

int pt_ip_may_be_peer(const PT_Context_Internal *ctx, unsigned long ip)
{
    /* first byte: 0 is no address, 127 loopback, from 224 multicast and
       255.255.255.255 */
    unsigned char first = *(const unsigned char *)&ip;

    if (first == 127 && !ctx->loopback_peers && !pt_on_loopback(ctx)) return 0;
    return first != 0 && first < 224 && !pt_is_own_ip(ctx, ip) &&
           !pt_is_subnet_broadcast(ctx, ip);
}

/* POSIX and Open Transport look this host's addresses up again as they
   broadcast (the network may have come up, or changed, since PT_Init) and
   send nothing while there is none: that would come back from 0.0.0.0, not
   known as ours.  MacTCP has its address from PT_Init, which fails without
   one. */
void pt_discovery_broadcast(PT_Context_Internal *ctx)
{
    int i;

    /* offline is not fatal: the next one is sent as usual */
    if (ctx->platform_ops->udp_broadcast(ctx, PT_DISCOVERY_PORT,
                                         ctx->discovery_pkt,
                                         ctx->discovery_pkt_len) != PT_OK &&
        pt_warn_due(ctx, &ctx->announce_warned)) {
        CLOG_WARN("Could not announce: no network yet?");
    }

    /* A slot created before we knew an address was ours is ourselves. */
    for (i = 0; i < ctx->peer_top; i++) {
        if (ctx->peers[i].in_use &&
            pt_is_own_ip(ctx, ctx->peers[i].ip_addr)) {
            pt_remove_peer(ctx, &ctx->peers[i]);
        }
    }
}

/* One announcement with a flag other than the usual: we leave, or we have no
   link free.  A leave also goes
   straight to each connected machine: a broadcast can arrive after the
   link's reset, which alone reads as a broken link. */
void pt_discovery_broadcast_flag(PT_Context_Internal *ctx, int flag)
{
    PT_Peer_Internal *p;
    int n;

    /* Mutate the cached packet briefly; restore after send. */
    ctx->discovery_pkt[5] = (unsigned char)flag;
    ctx->platform_ops->udp_broadcast(ctx, PT_DISCOVERY_PORT,
                                     ctx->discovery_pkt,
                                     ctx->discovery_pkt_len);
    n = flag == PT_DISCOVERY_FLAG_LEAVE ? ctx->peer_top : 0;
    for (p = ctx->peers; n > 0; p++, n--) {
        if (p->state == PT_PEER_CONNECTED) {
            ctx->platform_ops->udp_send(ctx, p, PT_DISCOVERY_PORT,
                                        ctx->discovery_pkt,
                                        ctx->discovery_pkt_len);
        }
    }
    ctx->discovery_pkt[5] = PT_DISCOVERY_FLAG_ANNOUNCE;
}

/* ------------------------------------------------------------------ */
/* Discovery receive                                                   */
/* ------------------------------------------------------------------ */

/* The string at *at, which must end inside the packet and be 1 to max
   bytes.  NULL if not; else *at is moved past it. */
static const char *take_string(const unsigned char *pkt, size_t len,
                               size_t *at, size_t max)
{
    const char *s = (const char *)(pkt + *at);
    const char *nul;

    nul = (const char *)memchr(s, '\0', len - *at);
    if (!nul || nul == s || (size_t)(nul - s) > max) return NULL;
    *at += (size_t)(nul - s) + 1;
    return s;
}

/* Is this a discovery packet we understand?  1: yes, and the sender's name
   and app identity ("" none) are set; 0: no; -1: PeerTalk, but another wire
   version. */
static int parse_discovery(const unsigned char *pkt, size_t len,
                           const char **app, const char **name)
{
    size_t at = PT_DISCOVERY_HEADER;

    /* a packet that is refused leaves nothing behind to be read */
    *app = NULL;
    *name = NULL;

    /* Validate minimum size: header + at least 1 byte name + null */
    if (len < PT_DISCOVERY_HEADER + 2) return 0;

    /* Validate magic */
    if (pkt[0] != PT_MAGIC_0 || pkt[1] != PT_MAGIC_1 ||
        pkt[2] != PT_MAGIC_2 || pkt[3] != PT_MAGIC_3) return 0;

    /* Validate version */
    if (pkt[4] != PT_WIRE_VERSION) return -1;

    *app = "";
    if (pkt[at] == '\0') {   /* see pt_discovery_build_packet */
        at++;
        *app = take_string(pkt, len, &at, PT_APP_ID_MAX);
        if (!*app) return 0;
    }
    *name = take_string(pkt, len, &at, PT_NAME_MAX);
    return *name != NULL;
}

/* Where ip is on the list of other programs, which holds each once; -1 if
   it is not there. */
static int other_app_at(const PT_Context_Internal *ctx, unsigned long ip)
{
    int i;
    for (i = 0; i < PT_OTHER_APPS; i++) {
        if (ctx->other_app[i] == ip) return i;
    }
    return -1;
}

int pt_discovery_is_other_app(const PT_Context_Internal *ctx, unsigned long ip)
{
    return other_app_at(ctx, ip) >= 0;
}

static void forget_other_app(PT_Context_Internal *ctx, unsigned long ip)
{
    int i = other_app_at(ctx, ip);
    if (i >= 0) ctx->other_app[i] = 0;   /* mull-ignore: cxx_assign_const, 1 is no address either */
}

/* Say why a peer is invisible, but not for each of its announcements. */
static void warn_wire_version(PT_Context_Internal *ctx, unsigned char version,
                              unsigned long source_ip)
{
    char addr[16];

    if (!pt_warn_due(ctx, &ctx->version_warned)) return;
    pt_format_ip(source_ip, addr);   /* mull-ignore: cxx_remove_void_call, for the log */
    CLOG_WARN("Ignoring %s: its wire version is %d, ours is %d; "
              "build every peer with the same PeerTalk release",
              addr, (int)version, PT_WIRE_VERSION);
}

PT_NOINLINE void pt_report_found(PT_Context_Internal *ctx,
                                 PT_Peer_Internal *peer)
{
    peer->reported = 1;
    if (ctx->callbacks.on_peer_discovered) {
        ctx->callbacks.on_peer_discovered(
            (PT_Peer *)peer,
            ctx->callbacks.on_peer_discovered_data);
    }
}

/* Another announcement from a peer we already have. */
static void refresh_peer(const PT_Context_Internal *ctx, PT_Peer_Internal *peer,
                         const char *name)
{
    /* Update last_seen */
    peer->last_seen = ctx->current_time;
    memcpy(peer->name, name, strlen(name) + 1);     /* it may have changed */
    /* Still there after its link went.  Not "found" again: that is said once,
       until the peer is lost. */
    if (peer->state == PT_PEER_DISCONNECTED) {
        peer->state = PT_PEER_DISCOVERED;
        peer->linked = 0;   /* a redial that fails leaves it so */
        CLOG_INFO("Heard again after its link went: %s", pt_who(peer));
    }
}

/* The program we knew at this address is gone. */
static void drop_departed(PT_Context_Internal *ctx, unsigned long source_ip)
{
    PT_Peer_Internal *peer = pt_find_peer_by_ip(ctx, source_ip);

    if (!peer) return;
    CLOG_INFO("Peer leaving: %s", pt_who(peer));
    /* It quit, however its link ends: backends read UDP before the
       connections, so this is heard first.  Removing the peer then
       releases any transport it still has.  Attribution is by
       source IP, as for every UDP packet (ARCHITECTURE.md, trust
       boundary).

       It reads nothing more: abort, so that no close of it is left reading
       the queue of whoever takes its slot. */
    if (peer->state == PT_PEER_CONNECTED) peer->tx_failed = 1;
    pt_handle_peer_disconnect(ctx, peer, PT_QUIT);
    pt_remove_peer(ctx, peer);
}

/* Say why a machine is not seen, once for each.  When more of them than the
   list holds push each other out, once a minute. */
static void log_other_app(PT_Context_Internal *ctx, const char *app,
                          unsigned long source_ip)
{
    char addr[16];

    if (ctx->callbacks.on_other_app &&
        ctx->callbacks.on_other_app(app, ctx->callbacks.on_other_app_data)) {
        return;
    }
    if (ctx->other_app[ctx->other_next] != 0 &&
        /* how often a line is logged, nothing else */
        !pt_warn_due(ctx, &ctx->app_warned)) return;   /* mull-ignore: cxx_replace_scalar_call */
    pt_format_ip(source_ip, addr);   /* mull-ignore: cxx_remove_void_call, for the log */
    CLOG_INFO("Ignoring %s: it runs another program (its identity is \"%s\", "
              "ours is \"%s\"; see PT_SetAppID)", addr, app, ctx->app_id);
}

/* Its program is not ours: whoever we had there has left, and it is not to
   be let in. */
static void note_other_app(PT_Context_Internal *ctx, const char *app,
                           unsigned long source_ip)
{
    if (!pt_discovery_is_other_app(ctx, source_ip)) {
        log_other_app(ctx, app, source_ip);
        ctx->other_app[ctx->other_next] = source_ip;
        ctx->other_next = (ctx->other_next + 1) % PT_OTHER_APPS;
    }
    drop_departed(ctx, source_ip);
}

static void add_peer(PT_Context_Internal *ctx, unsigned long source_ip,
                     const char *name, unsigned char run)
{
    PT_Peer_Internal *peer = pt_alloc_peer(ctx);
    if (!peer) {
        pt_no_room(ctx);
        return;
    }

    peer->ip_addr = source_ip;
    pt_format_ip(source_ip, peer->addr_str);
    memcpy(peer->name, name, strlen(name) + 1);
    peer->last_seen = ctx->current_time;
    peer->run = run;
    ctx->peer_count++;

    CLOG_INFO("Discovered peer: %s", pt_who(peer));
    pt_report_found(ctx, peer);
}

/* ------------------------------------------------------------------ */

void pt_discovery_receive(PT_Context_Internal *ctx,
                          const void *data, size_t len,
                          unsigned long source_ip)
{
    const unsigned char *pkt = (const unsigned char *)data;
    const char *app;
    const char *name;
    int parsed;
    PT_Peer_Internal *peer;

    /* Nobody is reported before PT_StartDiscovery.  Open Transport has its
       endpoints bound from PT_Init, so packets do arrive by then. */
    if (!ctx->discovery_listening) return;

    parsed = parse_discovery(pkt, len, &app, &name);
    if (!parsed) return;

    /* ourselves, or nobody's address */
    if (!pt_ip_may_be_peer(ctx, source_ip)) return;

    if (parsed != 1) {
        warn_wire_version(ctx, pkt[4], source_ip);
        return;
    }

    if (strcmp(app, ctx->app_id) != 0) {
        if (pkt[5] == PT_DISCOVERY_FLAG_LEAVE) {
            forget_other_app(ctx, source_ip);   /* its address is free again */
        } else {
            note_other_app(ctx, app, source_ip);
        }
        return;
    }
    forget_other_app(ctx, source_ip);

    peer = pt_find_peer_by_ip(ctx, source_ip);
    if (pkt[5] == PT_DISCOVERY_FLAG_LEAVE) {
        /* a leave that was held up ends nothing of a later run */
        if (!peer || peer->run == 0 || peer->run == pkt[PT_DISCOVERY_RUN]) {
            drop_departed(ctx, source_ip);
        }
        return;
    }

    /* Find existing peer or create new one */
    if (peer) {
        if (pkt[5] == PT_DISCOVERY_FLAG_FULL) peer->dial_why = PT_WHY_FULL;
        peer->run = pkt[PT_DISCOVERY_RUN];
        refresh_peer(ctx, peer, name);
    } else {
        add_peer(ctx, source_ip, name, pkt[PT_DISCOVERY_RUN]);
    }
}

/* ------------------------------------------------------------------ */
/* Discovery timeout check                                             */
/* ------------------------------------------------------------------ */

void pt_discovery_check_timeouts(PT_Context_Internal *ctx)
{
    int i;
    PT_Peer_Internal *p = ctx->peers;   /* walked: a slot's index costs a
                                           multiplication on a 68000 */

    if (!ctx->discovery_listening) return;

    for (i = 0; i < ctx->peer_top; i++, p++) {
        if (!p->in_use) continue;
        /* a connection not heard from is no link: it does not hold him */
        if (PT_LINK_UP(p)) continue;

        p->last_seen = pt_clamp_stamp(p->last_seen, ctx->current_time);

        /* Check if peer has timed out (no discovery for 15s) */
        if (p->last_seen > 0 &&
            PT_ELAPSED(ctx->current_time, p->last_seen) >=
                PT_DISCOVERY_TIMEOUT) {

            CLOG_INFO("Peer lost (timeout): %s", pt_who(p));
            pt_remove_peer(ctx, p);
        }
    }
}
