/*
 * pt_server.c -- peertalk_server.h: one set of sockets on one interface,
 * shared by several contexts (Linux).
 *
 *  - An announcement goes to every context: the one whose app identity it
 *    carries learns the machine, the others learn to leave it alone.
 *  - A context "broadcasts" by sending to each machine it knows.  A broadcast
 *    with a second app identity would make every Mac drop the first one.
 *  - A connection or fast message goes to the context that knows its source.
 *
 * It takes the place of pt_posix.c in a build: all that is the same for one
 * context and for several (dialling, sending, reading and the events of each
 * peer) is that file's, included here.
 */
#define _DEFAULT_SOURCE 1 /* NOLINT(bugprone-reserved-identifier,cert-dcl37-c,cert-dcl51-cpp) */

#include <net/if.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdio.h>
#include <sys/ioctl.h>
#include <sys/socket.h>     /* socket() declared before it is renamed */

#include "peertalk_server.h"

/* The backend's table of operations is not used: this file has its own.  Its
   sockets are kept to the server's interface by the socket() below. */
// cppcheck-suppress unusedFunction ; PeerTalk calls it, as socket()
static int server_socket(int domain, int type, int protocol);
#define posix_get_ops stock_get_ops
#define socket        server_socket
#define CLOSING_MAX   (PT_MAX_PEERS * PT_SERVER_CONTEXTS)
// NOLINTNEXTLINE(bugprone-suspicious-include): the backend's own functions
#include "pt_posix.c"
#undef socket
#undef posix_get_ops

#define DRAIN_MAX 64    /* datagrams or connections per socket per round */
#define CALLERS   32    /* addresses whose calls are counted */

typedef struct {
    PT_Context_Internal *ctx;   /* NULL = free */
    int paused;                 /* none of its peers is read */
    unsigned char muted[PT_MAX_PEERS];  /* and these, by slot */
} Served;

static struct {
    char ifname[IF_NAMESIZE];               /* "" = not open */
    int  discovery, listener, messages;     /* -1 = closed */
    unsigned ifindex;                       /* of the interface bound to */
    unsigned long checked;
    Served served[PT_SERVER_CONTEXTS];
    char said[200];             /* the last port failure logged */
} g = { "", -1, -1, -1, 0, 0, { { NULL, 0, { 0 } } }, "" };

/* ---- sockets ---- */

/* Every socket here and in the backend: closed on exec, and for this
   interface only. */
// cppcheck-suppress unusedFunction ; PeerTalk calls it, as socket()
static int server_socket(int domain, int type, int protocol)
{
    int fd = socket(domain, type | SOCK_CLOEXEC, protocol);

    if (fd < 0) return -1;
    if (setsockopt(fd, SOL_SOCKET, SO_BINDTODEVICE, g.ifname,
                   (socklen_t)strlen(g.ifname)) < 0) {
        int err = errno;
        close(fd);
        errno = err;
        return -1;
    }
    return fd;
}

/* Why a port would not open, and what to do; once, not at every retry. */
static void port_failed(const char *kind, unsigned short port, int err)
{
    char text[sizeof(g.said)];

    (void)snprintf(text, sizeof(text), "Cannot open %s port %u on %s: %s; %s",
             kind, (unsigned)port, g.ifname, strerror(err),
             err == EADDRINUSE ? "another PeerTalk program (a game, or a "
             "second server) has it: stop that one"
             : "check the interface name");
    if (strcmp(text, g.said) == 0) return;
    (void)snprintf(g.said, sizeof(g.said), "%s", text);
    CLOG_ERR("%s", text);
}

/* The socket, or -1 with errno saying why. */
static int open_port(int kind, unsigned short port)
{
    int fd = kind == SOCK_STREAM ? create_tcp_listener(port)
                                 : create_udp_socket(port, 0);
    int err;

    if (fd >= 0 && (kind != SOCK_STREAM || listen(fd, 32) == 0)) return fd;
    err = errno;
    port_failed(kind == SOCK_STREAM ? "TCP" : "UDP", port, err);
    if (fd >= 0) close(fd);
    errno = err;
    return -1;
}

/* The interface's IPv4 address and mask.  0 if it has none. */
static int iface_address(unsigned long *ip, unsigned long *mask)
{
    struct ifaddrs *list;
    const struct ifaddrs *a;
    int found = 0;

    if (getifaddrs(&list) != 0) return 0;
    for (a = list; a && !found; a = a->ifa_next) {
        struct sockaddr_in sin;

        if (!a->ifa_addr || !a->ifa_netmask ||
            a->ifa_addr->sa_family != AF_INET ||
            strcmp(a->ifa_name, g.ifname) != 0) continue;
        memcpy(&sin, a->ifa_addr, sizeof(sin));
        *ip = sin.sin_addr.s_addr;
        memcpy(&sin, a->ifa_netmask, sizeof(sin));
        *mask = sin.sin_addr.s_addr;
        found = 1;
    }
    freeifaddrs(list);
    return found;
}

/* The interfaces that could be named: " eth0 br0", or " none". */
static const char *with_address(void)
{
    static char names[160];
    struct ifaddrs *list;
    const struct ifaddrs *a;
    size_t at = 0;

    strcpy(names, " none");
    if (getifaddrs(&list) != 0) return names;
    for (a = list; a; a = a->ifa_next) {
        if (!a->ifa_addr || a->ifa_addr->sa_family != AF_INET ||
            (a->ifa_flags & IFF_LOOPBACK) || at >= sizeof(names)) continue;
        at += (size_t)snprintf(names + at, sizeof(names) - at, " %s",
                               a->ifa_name);
    }
    freeifaddrs(list);
    return names;
}

static void close_ports(void)
{
    close_fd(&g.discovery);
    close_fd(&g.listener);
    close_fd(&g.messages);
}

/* The three ports on the interface as it is now. */
static PT_Status open_ports(void)
{
    int err;

    g.ifindex = if_nametoindex(g.ifname);
    g.discovery = open_port(SOCK_DGRAM, PT_DISCOVERY_PORT);
    if (g.discovery >= 0) {
        g.listener = open_port(SOCK_STREAM, PT_TCP_PORT);
    }
    if (g.listener >= 0) {
        g.messages = open_port(SOCK_DGRAM, PT_UDP_MSG_PORT);
    }
    if (g.messages >= 0) {
        g.said[0] = '\0';
        return PT_OK;
    }
    err = errno;
    close_ports();
    return err == EADDRINUSE ? PT_ERR_PORT_TAKEN : PT_ERR_INIT;
}

/* A socket is bound to the interface it was opened on, not to its name: one
   that was removed and made again (a USB adapter, a bridge, a driver) would
   leave the server deaf for ever. */
static void check_interface(void)
{
    unsigned long now = pt_platform_time();
    unsigned index;

    if (!g.ifname[0] || now == g.checked) return;
    g.checked = now;
    index = if_nametoindex(g.ifname);
    if (index == g.ifindex && (index == 0 || g.messages >= 0)) return;
    close_ports();
    if (index == 0) {
        (void)snprintf(g.said, sizeof(g.said), "the interface %s is gone; "
                       "waiting for it to come back", g.ifname);
        CLOG_WARN("Interface %s is gone: waiting for it", g.ifname);
        g.ifindex = 0;
        return;
    }
    if (open_ports() == PT_OK) {
        CLOG_INFO("Interface %s is back: listening on it again", g.ifname);
    }
}

const char *PT_ServerClosed(void)
{
    if (g.messages >= 0) return NULL;
    return g.said[0] ? g.said : "the ports are not open; the log says why";
}

PT_Status PT_ServerOpen(const char *interface_name)
{
    unsigned long ip, mask;
    char text[16];
    PT_Status status;

    if (g.ifname[0]) return PT_ERR_ALREADY_RUNNING;
    if (!interface_name || strlen(interface_name) >= sizeof(g.ifname) ||
        if_nametoindex(interface_name) == 0) {
        CLOG_ERR("No such interface: %s; those with an address:%s",
                 interface_name ? interface_name : "(none)", with_address());
        return PT_ERR_INVALID_ARG;
    }
    memcpy(g.ifname, interface_name, strlen(interface_name) + 1);
    /* the backend has no socket of its own to watch: its events are used for
       the peers and the closes only */
    g_posix.discovery_fd = g_posix.tcp_listen_fd = g_posix.udp_msg_fd = -1;
    if (!iface_address(&ip, &mask)) {
        CLOG_ERR("Interface %s has no IPv4 address; give it one, or name one "
                 "of those with an address:%s", g.ifname, with_address());
        g.ifname[0] = '\0';
        return PT_ERR_NO_NETWORK;
    }
    status = open_ports();
    if (status != PT_OK) {
        g.ifname[0] = '\0';
        return status;
    }
    pt_format_ip(ip, text);
    CLOG_INFO("Listening on %s (%s): UDP %d and %d, TCP %d", g.ifname, text,
              PT_DISCOVERY_PORT, PT_UDP_MSG_PORT, PT_TCP_PORT);
    return PT_OK;
}

void PT_ServerClose(void)
{
    close_ports();
    g.ifname[0] = '\0';
    g.said[0] = '\0';
}

/* ---- PT_PlatformOps ---- */

static Served *served_of(const PT_Context_Internal *ctx)
{
    int i;

    for (i = 0; i < PT_SERVER_CONTEXTS; i++) {
        if (g.served[i].ctx == ctx) return &g.served[i];
    }
    return NULL;
}

/* This host, as PeerTalk sees it: the one interface. */
static void set_addresses(PT_Context_Internal *ctx)
{
    unsigned long ip, mask;

    if (!iface_address(&ip, &mask)) return;     /* keep the last known */
    ctx->local_ip = ip;
    ctx->own_ip[0] = ip;
    ctx->own_mask[0] = mask;
    ctx->own_count = 1;
}

static PT_Status server_init(PT_Context_Internal *ctx)
{
    Served *served = served_of(NULL);

    if (!served) return PT_ERR_NO_ROOM;
    served->ctx = ctx;
    served->paused = 0;
    memset(served->muted, 0, sizeof(served->muted));
    set_addresses(ctx);
    return PT_OK;
}

static void server_shutdown(PT_Context_Internal *ctx)
{
    Served *served = served_of(ctx);
    int i;

    drop_closing(ctx);
    for (i = 0; i < ctx->max_peers; i++) {
        if (ctx->peers[i].in_use) {
            close_fd(&ctx->peers[i].platform_peer.tcp_fd);
        }
    }
    if (served) served->ctx = NULL;
    /* the next context may be given this one's memory */
    if (g_posix.ev_round == ctx) g_posix.ev_round = NULL;
}

/* Announcements and leaving: to each machine that runs this program. */
static PT_Status server_udp_broadcast(PT_Context_Internal *ctx,
                                      unsigned short port,
                                      const void *data, size_t len)
{
    int i;
    int failed = 0;

    set_addresses(ctx);
    for (i = 0; i < ctx->max_peers; i++) {
        if (!ctx->peers[i].in_use) continue;
        failed |= !send_datagram(g.discovery, ctx->peers[i].ip_addr, port,
                                 data, len);
    }
    return failed ? PT_ERR_SEND_FAILED : PT_OK;
}

static PT_Status server_udp_send(PT_Context_Internal *ctx,
                                 const PT_Peer_Internal *peer,
                                 unsigned short port,
                                 const void *data, size_t len)
{
    (void)ctx;
    return send_datagram(g.messages, peer->ip_addr, port, data, len) ?
        PT_OK : PT_ERR_SEND_FAILED;
}

/* The sockets are open already. */
static PT_Status server_udp_listen(PT_Context_Internal *ctx,
                                   unsigned short port)
{
    (void)ctx;
    (void)port;
    return PT_OK;
}

static PT_Status server_tcp_listen(PT_Context_Internal *ctx)
{
    (void)ctx;
    return PT_OK;
}

static void server_tcp_disconnect(PT_Context_Internal *ctx,
                                  PT_Peer_Internal *peer)
{
    Served *served = served_of(ctx);

    if (served) served->muted[peer - ctx->peers] = 0;  /* a mute ends here */
    posix_tcp_disconnect(ctx, peer);
}

/* The backend's next_event, with the links that are not to be read taken out
   of the round it has just looked at. */
static int server_next_event(PT_Context_Internal *ctx, PT_Event *out)
{
    const Served *served = served_of(ctx);

    if (g_posix.ev_round != ctx) {
        int i;

        service_closing(ctx);
        posix_select_round(ctx);
        g_posix.ev_round = ctx;
        for (i = 0; served && i < ctx->max_peers; i++) {
            int fd = ctx->peers[i].platform_peer.tcp_fd;

            if (served->muted[i] && ctx->peers[i].in_use && fd >= 0) {
                FD_CLR(fd, &g_posix.ev_readfds);
            }
        }
    }
    return posix_next_event(ctx, out);
}

static PT_PlatformOps server_ops = {
    server_init, server_shutdown, server_udp_broadcast, server_udp_send,
    server_udp_listen, server_tcp_listen, posix_tcp_connect, posix_tcp_send,
    server_tcp_disconnect, posix_tcp_read, NULL, server_next_event,
    &g_closing
};

/* The core is built as for POSIX and asks for its backend by this name. */
// cppcheck-suppress unusedFunction ; PeerTalk's core calls it
PT_PlatformOps *posix_get_ops(void)
{
    return &server_ops;
}

/* ---- the shared sockets ---- */

// cppcheck-suppress constParameterPointer ; as the header declares it
void PT_ServerMute(PT_Context *ctx, const PT_Peer *peer, int muted)
{
    const PT_Context_Internal *in = (const PT_Context_Internal *)ctx;
    Served *served = served_of(in);

    if (!served || !in) return;
    if (!peer) {
        served->paused = muted != 0;
    } else {
        const PT_Peer_Internal *p = (const PT_Peer_Internal *)peer;

        /* only a link is muted: nothing then stays with an empty slot */
        served->muted[p - in->peers] = muted != 0 && p->platform_peer.tcp_fd >= 0;
    }
}

/* No later than ms from now; a negative timeout is for ever. */
static void wake_within(int *timeout_ms, int ms)
{
    if (*timeout_ms < 0 || *timeout_ms > ms) *timeout_ms = ms;
}

/* The connections still closing: the bytes still queued go out there. */
static int watch_closing(struct pollfd *out, int max, int *timeout_ms)
{
    int n = 0;
    int i;

    for (i = 0; i < CLOSING_MAX; i++) {
        const PosixClosing *c = &g_posix.closing[i];

        if (c->link.state != PT_LINK_PARTING) continue;
        /* its end, or its time limit, is found by PT_Poll */
        wake_within(timeout_ms, c->shut ? 100 : 5);
        if (n >= max) continue;
        out[n].fd = c->fd;
        out[n].events = POLLIN;
        n++;
    }
    return n;
}

/* One of a context's links, if it should wake the loop. */
static int watch_peer(const Served *served, int slot, struct pollfd *out,
                      int *timeout_ms)
{
    const PT_Peer_Internal *p = &served->ctx->peers[slot];

    if (!p->in_use || p->platform_peer.tcp_fd < 0) return 0;
    if (p->txq_len > 0) wake_within(timeout_ms, 5);
    if (served->muted[slot] && p->dial <= PT_DIAL_IDLE) return 0;
    out->fd = p->platform_peer.tcp_fd;
    out->events = p->dial > PT_DIAL_IDLE ? POLLOUT : POLLIN;
    return 1;
}

int PT_ServerWatch(struct pollfd *out, int max, int *timeout_ms)
{
    const int ports[3] = { g.discovery, g.listener, g.messages };
    int n;
    int i, j;

    for (n = 0; n < 3; n++) {
        out[n].fd = ports[n];
        out[n].events = POLLIN;
    }
    for (i = 0; i < PT_SERVER_CONTEXTS; i++) {
        const Served *served = &g.served[i];

        if (!served->ctx || served->paused) continue;
        for (j = 0; j < served->ctx->max_peers && n < max; j++) {
            n += watch_peer(served, j, &out[n], timeout_ms);
        }
    }
    return n + watch_closing(&out[n], max - n, timeout_ms);
}

/* The context that has a machine at this address, or NULL. */
static PT_Context_Internal *context_for(unsigned long ip)
{
    int i;

    for (i = 0; i < PT_SERVER_CONTEXTS; i++) {
        if (g.served[i].ctx && pt_find_peer_by_ip(g.served[i].ctx, ip)) {
            return g.served[i].ctx;
        }
    }
    return NULL;
}

/* One datagram and where it came from; -1 if there is none. */
static long read_datagram(int fd, unsigned char *buf, size_t size,
                          unsigned long *ip)
{
    struct sockaddr_in from;
    socklen_t fromlen = sizeof(from);
    ssize_t n;

    if (fd < 0) return -1;          /* the server has closed */
    n = recvfrom(fd, buf, size, 0, (struct sockaddr *)&from, &fromlen);
    if (n >= 0) *ip = from.sin_addr.s_addr;
    return (long)n;
}

/* What is read here reaches the app outside PT_Poll, and a callback may call
   PT_Shutdown: the context must last until the read is handled.  The core
   does the same for its own calls. */
static void hold(PT_Context_Internal *ctx)
{
    ctx->api_depth++;
}

static void release(PT_Context_Internal *ctx)
{
    if (--ctx->api_depth == 0 && ctx->shutdown_pending) {
        PT_Shutdown((PT_Context *)ctx);
    }
}

static void receive_discovery(void)
{
    unsigned char buf[PT_DISCOVERY_MAX + 16];
    unsigned long ip;
    int i, k;

    for (k = 0; k < DRAIN_MAX; k++) {
        long n = read_datagram(g.discovery, buf, sizeof(buf), &ip);
        if (n < 0) return;
        for (i = 0; i < PT_SERVER_CONTEXTS; i++) {
            PT_Context_Internal *ctx = g.served[i].ctx;

            if (!ctx) continue;
            hold(ctx);
            pt_discovery_receive(ctx, buf, (size_t)n, ip);
            release(ctx);
        }
    }
}

static void receive_messages(void)
{
    unsigned char buf[2048];
    unsigned long ip;
    int k;

    for (k = 0; k < DRAIN_MAX; k++) {
        long n = read_datagram(g.messages, buf, sizeof(buf), &ip);
        PT_Context_Internal *ctx;

        if (n < 0) return;
        ctx = context_for(ip);
        if (!ctx) continue;
        hold(ctx);
        pt_messaging_process_udp_data(ctx, buf, (size_t)n, ip);
        release(ctx);
    }
}

/* A machine has a program or two to join, not dozens. */
static int called_too_often(unsigned long ip)
{
    static struct { unsigned long ip, second; int count; } seen[CALLERS];
    unsigned long now = pt_platform_time();
    int i, at = 0;

    for (i = 0; i < CALLERS && seen[i].ip != ip; i++) {
        if (seen[i].second < seen[at].second) at = i;
    }
    if (i < CALLERS) at = i;
    if (seen[at].ip != ip || seen[at].second != now) {
        seen[at].ip = ip;
        seen[at].second = now;
        seen[at].count = 0;
    }
    return ++seen[at].count > PT_SERVER_CALLS;
}

/* PeerTalk reads all that is left on a machine's old link before it takes a
   new one, whatever the program leaves unread.  While there is more on it than
   one read takes, the new one can call again. */
static int old_link_first(PT_Context_Internal *ctx, unsigned long ip)
{
    const PT_Peer_Internal *p = pt_find_peer_by_ip(ctx, ip);
    int waiting = 0;

    /* with no socket, nothing is muted and ioctl() fails: 0 below */
    if (!p || p->state != PT_PEER_CONNECTED) return 0;
    return served_of(ctx)->muted[p - ctx->peers] ||
           (ioctl(p->platform_peer.tcp_fd, FIONREAD, &waiting) == 0 &&
            waiting > PT_DEFAULT_TCP_RECV);
}

/* The backend's accept_inbound(), but the context is known only once the
   caller's address is. */
static void receive_connections(void)
{
    int k;

    if (g.listener < 0) return;     /* the server has closed */
    for (k = 0; k < DRAIN_MAX; k++) {
        struct sockaddr_in from;
        PT_Context_Internal *ctx;
        socklen_t fromlen = sizeof(from);
        int fd;

        memset(&from, 0, sizeof(from));
        fd = accept(g.listener, (struct sockaddr *)&from, &fromlen);

        if (fd < 0) return;
        fcntl(fd, F_SETFD, FD_CLOEXEC);
        ctx = context_for(from.sin_addr.s_addr);
        if (called_too_often(from.sin_addr.s_addr) ||
            (ctx && (served_of(ctx)->paused ||
                     old_link_first(ctx, from.sin_addr.s_addr)))) {
            close(fd);                  /* it will call again */
            continue;
        }
        if (ctx) hold(ctx);
        adopt_inbound(ctx, fd, from.sin_addr.s_addr);
        if (ctx) release(ctx);
    }
}

/* What is received outside PT_Poll is stamped with the context's time, which
   before its first poll is 0: a machine heard then was never forgotten. */
static void stamp_time(void)
{
    int i;

    for (i = 0; i < PT_SERVER_CONTEXTS; i++) {
        if (g.served[i].ctx) g.served[i].ctx->current_time = pt_platform_time();
    }
}

void PT_ServerReceive(void)
{
    check_interface();
    stamp_time();
    /* In the order of the backend.  Links are read after this, in PT_Poll, so
       a machine that says it is leaving has "quit", not "broke". */
    receive_discovery();
    receive_connections();
    receive_messages();
}
