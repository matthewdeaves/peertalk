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
 * Call after ctx->name changes (PT_Init, PT_SetName).
 */
void pt_discovery_build_packet(PT_Context_Internal *ctx)
{
    size_t namelen;

    ctx->discovery_pkt[0] = PT_MAGIC_0;
    ctx->discovery_pkt[1] = PT_MAGIC_1;
    ctx->discovery_pkt[2] = PT_MAGIC_2;
    ctx->discovery_pkt[3] = PT_MAGIC_3;
    ctx->discovery_pkt[4] = PT_WIRE_VERSION;
    ctx->discovery_pkt[5] = PT_DISCOVERY_FLAG_ANNOUNCE;

    namelen = strlen(ctx->name);
    if (namelen > PT_NAME_MAX) namelen = PT_NAME_MAX;
    memcpy(ctx->discovery_pkt + PT_DISCOVERY_HEADER, ctx->name, namelen);
    ctx->discovery_pkt[PT_DISCOVERY_HEADER + namelen] = '\0';
    ctx->discovery_pkt_len = PT_DISCOVERY_HEADER + namelen + 1;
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

/* The backend refreshes this host's addresses as it broadcasts (the network
   may have come up, or changed, since PT_Init). */
void pt_discovery_broadcast(PT_Context_Internal *ctx)
{
    unsigned long before = ctx->local_ip;
    int i;

    /* offline is not fatal: the next one is sent as usual */
    if (ctx->platform_ops->udp_broadcast(ctx, PT_DISCOVERY_PORT,
                                         ctx->discovery_pkt,
                                         ctx->discovery_pkt_len) != PT_OK &&
        pt_warn_due(ctx, &ctx->announce_warned)) {
        CLOG_WARN("Could not announce: no network yet?");
    }

    if (ctx->local_ip != before && ctx->debug_port != 0) {
        PT_EnableDebugBroadcast((PT_Context *)ctx, ctx->debug_port);
    }

    /* A slot created before we knew an address was ours is ourselves. */
    for (i = 0; i < ctx->max_peers; i++) {
        if (ctx->peers[i].in_use &&
            pt_is_own_ip(ctx, ctx->peers[i].ip_addr)) {
            pt_remove_peer(ctx, &ctx->peers[i]);
        }
    }
}

void pt_discovery_broadcast_leave(PT_Context_Internal *ctx)
{
    /* Send one leave packet — same as announce but with leave flag.
     * Mutate the cached packet briefly; restore after send. */
    ctx->discovery_pkt[5] = PT_DISCOVERY_FLAG_LEAVE;
    ctx->platform_ops->udp_broadcast(ctx, PT_DISCOVERY_PORT,
                                     ctx->discovery_pkt,
                                     ctx->discovery_pkt_len);
    ctx->discovery_pkt[5] = PT_DISCOVERY_FLAG_ANNOUNCE;
}

/* ------------------------------------------------------------------ */
/* Discovery receive                                                   */
/* ------------------------------------------------------------------ */

/* Is this a discovery packet we understand?  1: yes, and the sender's name
   is set; 0: no; -1: PeerTalk, but another wire version. */
static int parse_discovery(const unsigned char *pkt, size_t len,
                           const char **name, size_t *namelen)
{
    const char *nul;

    /* Validate minimum size: header + at least 1 byte name + null */
    if (len < PT_DISCOVERY_HEADER + 2) return 0;

    /* Validate magic */
    if (pkt[0] != PT_MAGIC_0 || pkt[1] != PT_MAGIC_1 ||
        pkt[2] != PT_MAGIC_2 || pkt[3] != PT_MAGIC_3) return 0;

    /* Validate version */
    if (pkt[4] != PT_WIRE_VERSION) return -1;

    /* Extract name — must find null terminator within received bytes */
    *name = (const char *)(pkt + PT_DISCOVERY_HEADER);
    nul = (const char *)memchr(*name, '\0', len - PT_DISCOVERY_HEADER);
    if (!nul) return 0; /* no null terminator — discard */
    *namelen = (size_t)(nul - *name);
    return *namelen != 0 && *namelen <= PT_NAME_MAX;
}

/* Say why a peer is invisible, but not for each of its announcements. */
static void warn_wire_version(PT_Context_Internal *ctx, unsigned char version,
                              unsigned long source_ip)
{
    char addr[16];

    if (!pt_warn_due(ctx, &ctx->version_warned)) return;
    pt_format_ip(source_ip, addr);
    CLOG_WARN("Ignoring %s: its wire version is %d, ours is %d; "
              "build every peer with the same PeerTalk release",
              addr, (int)version, PT_WIRE_VERSION);
}

static void notify_discovered(PT_Context_Internal *ctx,
                              PT_Peer_Internal *peer)
{
    if (ctx->callbacks.on_peer_discovered) {
        ctx->callbacks.on_peer_discovered(
            (PT_Peer *)peer,
            ctx->callbacks.on_peer_discovered_data);
    }
}

/* Another announcement from a peer we already have. */
static void refresh_peer(PT_Context_Internal *ctx, PT_Peer_Internal *peer,
                         const char *name, size_t namelen)
{
    /* Update last_seen */
    peer->last_seen = ctx->current_time;
    /* Update name if it changed (rare) */
    if (strcmp(peer->name, name) != 0) {
        memcpy(peer->name, name, namelen + 1);
    }
    /* Re-fire on_discovered for disconnected peers (R43) */
    if (peer->state == PT_PEER_DISCONNECTED) {
        peer->state = PT_PEER_DISCOVERED;
        CLOG_INFO("Re-discovered disconnected peer: %s", peer->name);
        notify_discovered(ctx, peer);
    }
}

static void add_peer(PT_Context_Internal *ctx, unsigned long source_ip,
                     const char *name, size_t namelen)
{
    PT_Peer_Internal *peer = pt_alloc_peer(ctx);
    if (!peer) {
        if (pt_warn_due(ctx, &ctx->slots_warned)) {
            pt_fire_error(ctx, NULL, PT_ERR_NO_ROOM,
                          "No peer slots for discovered peer");
        }
        return;
    }

    peer->ip_addr = source_ip;
    pt_format_ip(source_ip, peer->addr_str);
    memcpy(peer->name, name, namelen + 1);
    peer->last_seen = ctx->current_time;
    peer->state = PT_PEER_DISCOVERED;
    ctx->peer_count++;

    CLOG_INFO("Discovered peer: %s", peer->name);
    notify_discovered(ctx, peer);
}

/* ------------------------------------------------------------------ */

void pt_discovery_receive(PT_Context_Internal *ctx,
                          const void *data, size_t len,
                          unsigned long source_ip)
{
    const unsigned char *pkt = (const unsigned char *)data;
    const char *name;
    size_t namelen;
    int parsed;
    PT_Peer_Internal *peer;

    /* Nobody is reported before PT_StartDiscovery.  Open Transport has its
       endpoints bound from PT_Init, so packets do arrive by then. */
    if (!ctx->discovery_listening) return;

    parsed = parse_discovery(pkt, len, &name, &namelen);
    if (!parsed) return;

    /* Filter own IP */
    if (pt_is_own_ip(ctx, source_ip)) return;

    if (parsed < 0) {
        warn_wire_version(ctx, pkt[4], source_ip);
        return;
    }

    /* Handle leave packet — immediately remove peer */
    if (pkt[5] == PT_DISCOVERY_FLAG_LEAVE) {
        peer = pt_find_peer_by_ip(ctx, source_ip);
        if (peer) {
            CLOG_INFO("Peer leaving: %s", peer->name);
            /* It quit, however its link ends: backends read UDP before the
               connections, so this is heard first.  Removing the peer then
               releases any transport it still has.  Attribution is by
               source IP, as for every UDP packet (ARCHITECTURE.md, trust
               boundary). */
            pt_handle_peer_disconnect(ctx, peer, PT_QUIT);
            pt_remove_peer(ctx, peer);
        }
        return;
    }

    /* Find existing peer or create new one */
    peer = pt_find_peer_by_ip(ctx, source_ip);
    if (peer) {
        refresh_peer(ctx, peer, name, namelen);
    } else {
        add_peer(ctx, source_ip, name, namelen);
    }
}

/* ------------------------------------------------------------------ */
/* Discovery timeout check                                             */
/* ------------------------------------------------------------------ */

void pt_discovery_check_timeouts(PT_Context_Internal *ctx)
{
    int i;

    if (!ctx->discovery_listening) return;

    for (i = 0; i < ctx->max_peers; i++) {
        if (!ctx->peers[i].in_use) continue;
        if (ctx->peers[i].state == PT_PEER_CONNECTED) continue;

        ctx->peers[i].last_seen =
            pt_clamp_stamp(ctx->peers[i].last_seen, ctx->current_time);

        /* Check if peer has timed out (no discovery for 15s) */
        if (ctx->peers[i].last_seen > 0 &&
            PT_ELAPSED(ctx->current_time, ctx->peers[i].last_seen) >=
                PT_DISCOVERY_TIMEOUT) {

            CLOG_INFO("Peer lost (timeout): %s", ctx->peers[i].name);
            pt_remove_peer(ctx, &ctx->peers[i]);
        }
    }
}
