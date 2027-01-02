/*
 * pt_posix.c -- POSIX platform backend (BSD sockets + select)
 */

/* IFF_* in <net/if.h> are not POSIX: ask glibc for them.  (Darwin shows
   them unless a feature macro hides them.) */
#ifdef __linux__
#define _DEFAULT_SOURCE 1 /* NOLINT(bugprone-reserved-identifier,cert-dcl37-c,cert-dcl51-cpp) */
#endif

#include "pt_internal.h"  /* IWYU pragma: keep: used under the #ifdef */
#include "peertalk_server.h"

#ifdef PT_PLATFORM_POSIX

#include <sys/types.h>    /* the 10.3.9 SDK wants it before sys/socket.h */
#include <sys/socket.h>
#include <sys/select.h>
#include <sys/time.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#include <net/if.h>
#include <ifaddrs.h>
#include <sys/utsname.h>  /* uname() */
#ifdef __APPLE__
#include <mach/mach_time.h> /* clock_gettime() only exists from 10.12 */
#else
#include <time.h>         /* clock_gettime() */
#endif
#include <stdlib.h>       /* malloc, free */
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <string.h>

/* Suppress SIGPIPE on send() to a dead peer. Linux exposes the per-call
   MSG_NOSIGNAL flag; Darwin/BSD lack it but offer the per-socket
   SO_NOSIGPIPE option instead. Fall back to 0 so send() compiles
   everywhere, and set SO_NOSIGPIPE on each TCP socket where available
   (see set_nosigpipe). No global SIGPIPE handler -- the SDK never
   touches process-wide signal disposition. */
#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

/* ------------------------------------------------------------------ */
/* Platform state                                                      */
/* ------------------------------------------------------------------ */

/* A connection being closed in the background: what was queued, goodbye
   last, then our end of stream, then whatever the far end still sends until
   its own end.  Closing with unread input would reset the link and lose the
   goodbye. */
typedef struct {
    PT_Link link;       /* PT_LINK_PARTING while it holds a socket */
    int     fd;         /* -1 = none */
    int     shut;       /* all sent, our side shut */
} PosixClosing;

#ifndef CLOSING_MAX     /* pt_server.c has more: its contexts share them */
#define CLOSING_MAX PT_MAX_PEERS
#endif

#define CLOSING_READS 8 /* per connection per poll */

typedef struct {
    int discovery_fd;   /* UDP socket, port 7353 */
    int tcp_listen_fd;  /* TCP listener, port 7354 */
    int udp_msg_fd;     /* UDP socket, port 7355 */
    int listening;       /* tcp_listen called? */

    /* Directed broadcast address of each attached subnet (network order) */
    in_addr_t bcast[PT_MAX_IFACES];
    int       bcast_count;
    int       bcast_primary; /* bcast[0] is the default route's subnet */

    /* next_event() iterator state (one select() per poll round, then
       one lifecycle event handed back per call). */
    fd_set ev_readfds;
    fd_set ev_writefds;
    const PT_Context_Internal *ev_round; /* whose select() the sets hold */
    int    ev_cursor;       /* next peer index to examine */

    PosixClosing closing[CLOSING_MAX];
    int             open;       /* between PT_Init and PT_Shutdown */
} PosixState;

#define UDP_DRAIN_MAX 32 /* datagrams per socket per poll */

static PosixState g_posix;

/* ------------------------------------------------------------------ */
/* Platform layer: heap, sizing, clock                                 */
/* ------------------------------------------------------------------ */

void pt_platform_prepare(void)
{
}

void pt_platform_sizes(PT_Sizes *s)
{
    (void)s; /* memory is plentiful: core's defaults stand */
}

void *pt_sys_alloc(size_t n)
{
    void *p = malloc(n);
    if (p) memset(p, 0, n);
    return p;
}

void pt_sys_free(void *p)
{
    free(p);
}

/* From a clock nobody can set. */
unsigned long pt_platform_time(void)
{
#ifdef __APPLE__
    mach_timebase_info_data_t tb;
    mach_timebase_info(&tb);
    /* in double: ticks * numer overflows 64 bits within minutes on PPC */
    return (unsigned long)((double)mach_absolute_time() * tb.numer /
                           tb.denom / 1e9) + 1;
#else
    /* On failure keep the last reading: timers stand still, so nothing
       times out on a clock that cannot be read. */
    static time_t last;
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) == 0) last = ts.tv_sec;
    return (unsigned long)last + 1;
#endif
}

void pt_platform_log_info(void)
{
    struct utsname u;
    if (uname(&u) == 0) {
        CLOG_INFO("Platform: %s %s %s", u.sysname, u.release, u.machine);
    }
    CLOG_INFO("Backend: POSIX");
}

void pt_platform_peer_clear(PT_PlatformPeer *p)
{
    p->tcp_fd = -1;
}

/* ------------------------------------------------------------------ */
/* Helpers                                                             */
/* ------------------------------------------------------------------ */

static int make_nonblocking(int fd)
{
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0) return -1;
    return fcntl(fd, F_SETFL, flags | O_NONBLOCK);
}

/* On Darwin/BSD there is no MSG_NOSIGNAL send flag; suppress SIGPIPE on
   a dead-peer write via the SO_NOSIGPIPE socket option instead. Compiled
   out on Linux, which lacks SO_NOSIGPIPE and uses MSG_NOSIGNAL.  0: refused, as Darwin does for a
   link reset before we took it; such a socket is not to be written on. */
static int set_nosigpipe(int fd)
{
#ifdef SO_NOSIGPIPE
    int opt = 1;
    return setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &opt, sizeof(opt)) == 0;
#else
    (void)fd;
    return 1;
#endif
}

static void close_fd(int *fd)
{
    if (*fd >= 0) close(*fd);
    *fd = -1;
}

/* select() cannot watch fd >= FD_SETSIZE (FD_SET would overflow the set).
   Close such an fd and report failure so it is never handed to the loop. */
static int fd_fits_select(int fd)
{
    if (fd < FD_SETSIZE) return 1;
    close(fd);
    errno = EMFILE;
    return 0;
}

/* Say which port could not be opened and why.  Call straight after the
   failure, while errno still tells. */
static PT_Status port_failure(const char *kind, unsigned short port)
{
    int err = errno;

    CLOG_ERR("Cannot open %s port %u: %s%s", kind, (unsigned)port,
             strerror(err), err == EADDRINUSE ?
             " (is another PeerTalk program running?)" : "");
    return err == EADDRINUSE ? PT_ERR_PORT_TAKEN : PT_ERR_INIT;
}

/* Bind a new socket to port on every address and make it non-blocking.
   Returns fd, or -1 with it closed and errno saying why. */
static int bind_socket(int fd, unsigned short port)
{
    int opt = 1;
    struct sockaddr_in addr;

    if (fd < 0) return -1;
    if (!fd_fits_select(fd)) return -1;

    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    addr.sin_addr.s_addr = htonl(INADDR_ANY);

    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        int err = errno;
        close(fd);
        errno = err;
        return -1;
    }

    make_nonblocking(fd);
    return fd;
}

static int create_udp_socket(unsigned short port, int broadcast)
{
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    int opt = 1;

    if (fd >= 0 && broadcast) {
        setsockopt(fd, SOL_SOCKET, SO_BROADCAST, &opt, sizeof(opt));
    }
    return bind_socket(fd, port);
}

static int create_tcp_listener(unsigned short port)
{
    return bind_socket(socket(AF_INET, SOCK_STREAM, 0), port);
}

/* Source address of the default route, or 0 if there is none.  Connecting
   a UDP socket sends nothing. */
static unsigned long get_route_ip(void)
{
    int fd;
    struct sockaddr_in addr;
    socklen_t len = sizeof(addr);

    /* Connect a UDP socket to a public IP to determine local IP */
    fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) return 0;

    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(80);
    addr.sin_addr.s_addr = htonl(0x08080808); /* 8.8.8.8 */

    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        close(fd);
        return 0;
    }

    if (getsockname(fd, (struct sockaddr *)&addr, &len) < 0) {
        close(fd);
        return 0;
    }

    close(fd);
    return addr.sin_addr.s_addr;
}

/* The bytes of an address that are there: BSD ends a netmask at its last
   byte that is set. */
#ifndef PT_SA_LEN
#if defined(__APPLE__) || defined(__FreeBSD__) || defined(__OpenBSD__) || \
    defined(__NetBSD__)
#define PT_SA_LEN(sa) ((size_t)(sa)->sa_len)
#else
#define PT_SA_LEN(sa) sizeof(struct sockaddr_in)
#endif
#endif

/* An interface that is up, IPv4 and not the loopback. */
static int usable_iface(const struct ifaddrs *ifa)
{
    return ifa->ifa_addr && ifa->ifa_netmask &&
           ifa->ifa_addr->sa_family == AF_INET &&
           (ifa->ifa_flags & IFF_UP) && !(ifa->ifa_flags & IFF_LOOPBACK);
}

/* Record an interface's address, and its broadcast address unless one on
   the same subnet is listed already (net[] holds those subnets, the first
   bcast_count of it: gcc -fanalyzer's "uninitialized" is a false alarm,
   both start at nothing in scan_interfaces). */
static void add_iface(PT_Context_Internal *ctx, const struct ifaddrs *ifa,
                      in_addr_t ip, in_addr_t *net, int primary)
{
    struct sockaddr_in sin;
    in_addr_t mask;
    size_t n;
    int i;

    if (ctx->own_count >= PT_MAX_IFACES) return;
    n = PT_SA_LEN(ifa->ifa_netmask);
    memset(&sin, 0, sizeof(sin));
    memcpy(&sin, ifa->ifa_netmask, n < sizeof(sin) ? n : sizeof(sin));
    mask = sin.sin_addr.s_addr;

    ctx->own_ip[ctx->own_count] = (unsigned long)ip;
    ctx->own_mask[ctx->own_count] = (unsigned long)mask;
    ctx->own_count++;

    if (!(ifa->ifa_flags & IFF_BROADCAST)) return;
    /* announcements leave from the first of these that is connected */
    if (ctx->local_ip == 0 && (ifa->ifa_flags & IFF_RUNNING)) {
        ctx->local_ip = (unsigned long)ip;
    }
    /* only what was written: see above about gcc -fanalyzer */
    for (i = 0; i < g_posix.bcast_count; i++) {
        if (net[i] == (ip & mask)) return;
    }
    net[g_posix.bcast_count] = ip & mask;
    if (primary) g_posix.bcast_primary = 1;
    g_posix.bcast[g_posix.bcast_count++] = ip | ~mask;
}

/* Record every address this host has and one broadcast address per subnet,
   the default route's first.  local_ip is the address peers can see: the
   default route's only if it broadcasts (a VPN's does not), and 0, never
   loopback, with no network. */
static void scan_interfaces(PT_Context_Internal *ctx)
{
    struct ifaddrs *list = NULL;
    struct ifaddrs *ifa;
    unsigned long primary = get_route_ip();
    in_addr_t net[PT_MAX_IFACES];
    int pass;

    ctx->own_count = 0;
    ctx->local_ip = 0;
    g_posix.bcast_count = 0;
    g_posix.bcast_primary = 0;

    if (getifaddrs(&list) != 0) list = NULL;

    /* pass 0: the default route's interface; pass 1: the others.  Two
       interfaces on one subnet get one broadcast, so that a host wired and
       wireless to the same LAN is not discovered twice. */
    for (pass = 0; pass < 2; pass++) {
        for (ifa = list; ifa; ifa = ifa->ifa_next) {
            struct sockaddr_in sin;
            in_addr_t ip;

            if (!usable_iface(ifa)) continue;
            memcpy(&sin, ifa->ifa_addr, sizeof(sin));
            ip = sin.sin_addr.s_addr;
            if ((pass == 0) != ((unsigned long)ip == primary)) continue;
            add_iface(ctx, ifa, ip, net, pass == 0);
        }
    }
    if (list) freeifaddrs(list);

    if (ctx->local_ip == 0) {
        ctx->local_ip = primary != 0 || ctx->own_count == 0 ?
                        primary : ctx->own_ip[0];
    }
}

/* ------------------------------------------------------------------ */
/* PT_PlatformOps implementation                                       */
/* ------------------------------------------------------------------ */

static PT_Status posix_init(PT_Context_Internal *ctx)
{
    if (g_posix.open) {
        CLOG_ERR("%s", PT_RUNNING_TEXT);
        return PT_ERR_ALREADY_RUNNING;
    }
    memset(&g_posix, 0, sizeof(g_posix));
    g_posix.discovery_fd = -1;
    g_posix.tcp_listen_fd = -1;
    g_posix.udp_msg_fd = -1;
    g_posix.listening = 0;

    /* Discovery UDP socket (port 7353) */
    g_posix.discovery_fd = create_udp_socket(PT_DISCOVERY_PORT, 1);
    if (g_posix.discovery_fd < 0) {
        return port_failure("UDP", PT_DISCOVERY_PORT);
    }

    /* TCP listener socket (port 7354) */
    g_posix.tcp_listen_fd = create_tcp_listener(PT_TCP_PORT);
    if (g_posix.tcp_listen_fd < 0) {
        PT_Status status = port_failure("TCP", PT_TCP_PORT);

        close_fd(&g_posix.discovery_fd);
        return status;
    }

    /* UDP message socket (port 7355).
     * Needs SO_BROADCAST because posix_udp_broadcast may send through
     * this socket for non-discovery ports (e.g. clog on port 7356). */
    g_posix.udp_msg_fd = create_udp_socket(PT_UDP_MSG_PORT, 1);
    if (g_posix.udp_msg_fd < 0) {
        PT_Status status = port_failure("UDP", PT_UDP_MSG_PORT);

        close_fd(&g_posix.discovery_fd);
        close_fd(&g_posix.tcp_listen_fd);
        return status;
    }

    scan_interfaces(ctx);

    {
        /* Assign s_addr rather than type-punning unsigned long* -> in_addr*
           (breaks strict aliasing, and on a 64-bit big-endian host the first
           4 bytes are the wrong half). local_ip is already network byte order
           in the low 32 bits. */
        struct in_addr addr;
        addr.s_addr = (in_addr_t)ctx->local_ip;
        CLOG_INFO("Initialized (IP: %s)", inet_ntoa(addr));
        (void)addr;     /* unused when CLOG_MIN_LEVEL strips the line */
    }

    g_posix.open = 1;

    return PT_OK;
}

static PT_Link *closing_at(int i)
{
    return &g_posix.closing[i].link;
}

static void closing_abort(int i)
{
    PosixClosing *c = &g_posix.closing[i];

    if (c->link.state == PT_LINK_FREE) return;
    pt_link_to(&c->link, PT_LINK_FREE);     /* lets the queue go */
    close_fd(&c->fd);
}

/* Send what the socket takes.  0 if the link is broken. */
static int closing_send(PosixClosing *c)
{
    const unsigned char *buf;
    size_t n;

    while ((n = pt_parting_next(&c->link.parting, &buf)) > 0) {
        ssize_t sent = send(c->fd, buf, n, MSG_NOSIGNAL);
        if (sent < 0) {
            return errno == EAGAIN || errno == EWOULDBLOCK ||
                   errno == ENOBUFS || errno == EINTR;
        }
        if (sent == 0) return 1;    /* nothing taken: the next poll */
        pt_parting_took(&c->link.parting, (size_t)sent);
    }
    if (!c->shut) {
        pt_parting_release(&c->link.parting);  /* all of it is in the kernel */
        shutdown(c->fd, SHUT_WR);
        c->shut = 1;
    }
    return 1;
}

/* Discard input.  0 once there is nothing more to wait for: the far end has
   finished (and so have we), or the link is broken. */
static int closing_read(PosixClosing *c)
{
    unsigned char sink[512];
    int i;

    for (i = 0; i < CLOSING_READS; i++) {
        ssize_t n = recv(c->fd, sink, sizeof(sink), 0);
        if (n == 0) return !c->shut;
        if (n < 0) {
            return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR;
        }
    }
    return 1;
}

static void closing_step(int i)
{
    PosixClosing *c = &g_posix.closing[i];

    if (!closing_send(c) || !closing_read(c)) closing_abort(i);
}

static const PT_LinkPool g_closing = {
    CLOSING_MAX, closing_at, closing_abort, closing_step
};

static void service_closing(const PT_Context_Internal *ctx)
{
    int i;

    for (i = 0; i < CLOSING_MAX; i++) {
        if (g_posix.closing[i].link.state == PT_LINK_PARTING) {
            pt_link_service(&g_closing, i, ctx);
        }
    }
}

/* This context is going, and with it the memory its closes send from. */
static void drop_closing(const PT_Context_Internal *ctx)
{
    int i;

    for (i = 0; i < CLOSING_MAX; i++) {
        const PT_Link *link = &g_posix.closing[i].link;

        if (link->state == PT_LINK_PARTING &&
            link->parting.peer >= ctx->peers &&
            link->parting.peer < ctx->peers + ctx->max_peers) {
            closing_abort(i);
        }
    }
}

static void posix_shutdown(PT_Context_Internal *ctx)
{
    int i;

    drop_closing(ctx);

    /* Close per-peer TCP connections */
    for (i = 0; i < ctx->max_peers; i++) {
        if (ctx->peers[i].in_use) {
            close_fd(&ctx->peers[i].platform_peer.tcp_fd);
        }
    }

    close_fd(&g_posix.discovery_fd);
    close_fd(&g_posix.tcp_listen_fd);
    close_fd(&g_posix.udp_msg_fd);
    g_posix.open = 0;
}

static int send_datagram(int fd, in_addr_t ip, unsigned short port,
                         const void *data, size_t len)
{
    struct sockaddr_in addr;

    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    addr.sin_addr.s_addr = ip;
    return sendto(fd, data, len, 0,
                  (struct sockaddr *)&addr, sizeof(addr)) >= 0;
}

/* What a refused datagram was: no room for it now, or no way out. */
static PT_Status refused(void)
{
    return (errno == EAGAIN || errno == EWOULDBLOCK || errno == ENOBUFS) ?
        PT_ERR_QUEUE_FULL : PT_ERR_SEND_FAILED;
}

/* 255.255.255.255 leaves by one interface (the default route's) and is
   accepted whatever mask the receiver has; every other subnet gets its own
   broadcast address.  Without a default route they all do. */
static PT_Status posix_udp_broadcast(PT_Context_Internal *ctx,
                                     unsigned short port,
                                     const void *data, size_t len)
{
    int fd, i;
    int sent;
    int first;

    if (port == PT_DISCOVERY_PORT) {
        scan_interfaces(ctx);
        if (ctx->local_ip == 0) return PT_ERR_SEND_FAILED;
    }

    fd = (port == PT_DISCOVERY_PORT) ? g_posix.discovery_fd
                                     : g_posix.udp_msg_fd;

    sent = send_datagram(fd, htonl(INADDR_BROADCAST), port, data, len);
    first = (sent && g_posix.bcast_primary) ? 1 : 0;
    for (i = first; i < g_posix.bcast_count; i++) {
        sent |= send_datagram(fd, g_posix.bcast[i], port, data, len);
    }
    return sent ? PT_OK : refused();
}

static PT_Status posix_udp_send(PT_Context_Internal *ctx,
                                const PT_Peer_Internal *peer,
                                unsigned short port,
                                const void *data, size_t len)
{
    (void)ctx;

    return send_datagram(g_posix.udp_msg_fd, peer->ip_addr, port, data, len) ?
        PT_OK : refused();
}

static PT_Status posix_udp_listen(PT_Context_Internal *ctx,
                                  unsigned short port)
{
    /* Already bound in init.  Interfaces may have changed since then. */
    (void)port;
    scan_interfaces(ctx);
    return PT_OK;
}

static PT_Status posix_tcp_listen(PT_Context_Internal *ctx)
{
    (void)ctx;

    if (g_posix.listening) return PT_OK;

    /* kept until posix_shutdown closes it (no leak, as -fanalyzer has it) */
    if (listen(g_posix.tcp_listen_fd, 8) < 0) {
        return port_failure("TCP", PT_TCP_PORT);
    }

    g_posix.listening = 1;
    CLOG_INFO("Listening on TCP port %d", PT_TCP_PORT);
    return PT_OK;
}

static int dial_why(int err)
{
    switch (err) {
    case ECONNREFUSED: return PT_WHY_REFUSED;
    case ETIMEDOUT:    return PT_WHY_TIMEOUT;
    case EHOSTUNREACH:
    case EHOSTDOWN:
    case ENETUNREACH:
    case ENETDOWN:     return PT_WHY_UNREACHABLE;
    default:           return PT_WHY_UNKNOWN;
    }
}

static PT_Status posix_tcp_connect(PT_Context_Internal *ctx,
                                   PT_Peer_Internal *peer)
{
    int fd;
    struct sockaddr_in addr;
    int opt = 1;

    (void)ctx;

    fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return PT_ERR_DIAL_FAILED;
    if (!fd_fits_select(fd)) return PT_ERR_DIAL_FAILED;

    /* cppcheck-suppress knownConditionTrueFalse ; true where send() can ask
       for no signal */
    if (!set_nosigpipe(fd)) {
        close(fd);
        return PT_ERR_DIAL_FAILED;
    }
    make_nonblocking(fd);
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &opt, sizeof(opt));

    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(PT_TCP_PORT);
    addr.sin_addr.s_addr = peer->ip_addr;

    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        /* interrupted, a non-blocking connect carries on by itself */
        if (errno != EINPROGRESS && errno != EINTR) {
            peer->dial_why = dial_why(errno);
            close(fd);
            return PT_ERR_DIAL_FAILED;
        }
    }

    peer->platform_peer.tcp_fd = fd;
    return PT_OK;
}

static long posix_tcp_send(PT_Context_Internal *ctx,
                           PT_Peer_Internal *peer,
                           const void *data, size_t len)
{
    ssize_t sent;

    (void)ctx;

    if (peer->platform_peer.tcp_fd < 0) return -1;

    do {
        sent = send(peer->platform_peer.tcp_fd, data, len, MSG_NOSIGNAL);
    } while (sent < 0 && errno == EINTR);

    if (sent >= 0) return (long)sent;
    if (errno == EAGAIN || errno == EWOULDBLOCK || errno == ENOBUFS) return 0;
    return -1;
}

static void posix_tcp_disconnect(PT_Context_Internal *ctx,
                                 PT_Peer_Internal *peer)
{
    int fd = peer->platform_peer.tcp_fd;
    int i = -1;

    (void)ctx;
    if (fd < 0) return;
    /* what select() saw for this number is not true of its next user */
    FD_CLR(fd, &g_posix.ev_readfds);
    FD_CLR(fd, &g_posix.ev_writefds);
    peer->platform_peer.tcp_fd = -1;
    /* A healthy link is closed in the background; a dial or a broken link
       is dropped. */
    if (pt_close_parts(peer, peer->state == PT_PEER_CONNECTED)) {
        i = pt_link_take(&g_closing);
    }
    if (i < 0) {
        close(fd);
        return;
    }
    g_posix.closing[i].fd = fd;
    g_posix.closing[i].shut = 0;
    pt_link_to(&g_posix.closing[i].link, PT_LINK_OPEN);
    pt_link_close(&g_closing, i, peer, 1);
}

/* True if any peer slot holds fd.  A re-entrant on_connected can release the
   accepted fd and dial another peer that reuses the number; closing it then
   would kill that live socket. */
static int fd_held_by_peer(const PT_Context_Internal *ctx, int fd)
{
    int i;
    /* or by the background close, if on_connected already disconnected */
    for (i = 0; i < CLOSING_MAX; i++) {
        if (g_posix.closing[i].link.state != PT_LINK_FREE &&
            g_posix.closing[i].fd == fd) return 1;
    }
    for (i = 0; i < ctx->max_peers; i++) {
        if (ctx->peers[i].in_use && ctx->peers[i].platform_peer.tcp_fd == fd)
            return 1;
    }
    return 0;
}

static void watch_fd(int fd, fd_set *set, int *maxfd)
{
    FD_SET(fd, set);
    if (fd > *maxfd) *maxfd = fd;
}

/* Fill the fd sets for this round; returns the highest fd, or -1. */
static int watch_sockets(const PT_Context_Internal *ctx, fd_set *rd,
                         fd_set *wr)
{
    int maxfd = -1;
    int i;

    if (ctx->discovery_listening && g_posix.discovery_fd >= 0) {
        watch_fd(g_posix.discovery_fd, rd, &maxfd);
    }
    if (g_posix.listening && g_posix.tcp_listen_fd >= 0) {
        watch_fd(g_posix.tcp_listen_fd, rd, &maxfd);
    }
    if (g_posix.udp_msg_fd >= 0) {
        watch_fd(g_posix.udp_msg_fd, rd, &maxfd);
    }
    for (i = 0; i < ctx->max_peers; i++) {
        int fd = ctx->peers[i].platform_peer.tcp_fd;
        if (!ctx->peers[i].in_use || fd < 0) continue;
        if (ctx->peers[i].state == PT_PEER_CONNECTED) {
            watch_fd(fd, rd, &maxfd);
        } else if (ctx->peers[i].dial > PT_DIAL_IDLE) {
            watch_fd(fd, wr, &maxfd);
        }
    }
    return maxfd;
}

/* The datagrams waiting on one socket, a bounded number per poll. */
static void drain_datagrams(PT_Context_Internal *ctx, int fd,
                            void (*take)(PT_Context_Internal *, const void *,
                                         size_t, unsigned long))
{
    int i;

    if (fd < 0 || !FD_ISSET(fd, &g_posix.ev_readfds)) return;

    for (i = 0; i < UDP_DRAIN_MAX; i++) {
        unsigned char buf[2048];
        struct sockaddr_in from;
        socklen_t fromlen = sizeof(from);
        ssize_t n;

        n = recvfrom(fd, buf, sizeof(buf), 0,
                     (struct sockaddr *)&from, &fromlen);
        if (n < 0) break;       /* 0 is an empty datagram */
        take(ctx, buf, (size_t)n, from.sin_addr.s_addr);
    }
}

/* For programs that hold several contexts on one port (pt_server.c, which
   includes this file): accept the connection yourself, find the context that
   has its caller, and give it here.  ctx is NULL if none has.  A connection
   that no peer takes is closed; do not use newfd after the call. */
static void adopt_inbound(PT_Context_Internal *ctx, int newfd, in_addr_t ip)
{
    PT_PlatformPeer ppeer;
    int opt = 1;

    if (!fd_fits_select(newfd)) return;     /* it closed it */
    /* no address: accept() had none to give */
    /* cppcheck-suppress knownConditionTrueFalse ; as in connect */
    if (!ip || !set_nosigpipe(newfd)) {
        close(newfd);
        return;
    }
    make_nonblocking(newfd);
    setsockopt(newfd, IPPROTO_TCP, TCP_NODELAY, &opt, sizeof(opt));

    memset(&ppeer, 0, sizeof(ppeer));
    ppeer.tcp_fd = newfd;
    if (ctx) pt_handle_incoming_connection(ctx, ip, &ppeer);

    /* A caller no peer took is hung up on, or its fd would leak. */
    if (!ctx || !fd_held_by_peer(ctx, newfd)) close(newfd);
}

/* One inbound TCP connection. */
static void accept_inbound(PT_Context_Internal *ctx)
{
    struct sockaddr_in from;
    socklen_t fromlen = sizeof(from);
    int newfd;

    if (!g_posix.listening || g_posix.tcp_listen_fd < 0 ||
        !FD_ISSET(g_posix.tcp_listen_fd, &g_posix.ev_readfds)) return;

    memset(&from, 0, sizeof(from));
    newfd = accept(g_posix.tcp_listen_fd,
                   (struct sockaddr *)&from, &fromlen);
    if (newfd >= 0) adopt_inbound(ctx, newfd, from.sin_addr.s_addr);
}

/* Build fd sets, run one non-blocking select(), and handle everything
   that is NOT a per-peer lifecycle transition inline: discovery and UDP
   datagrams (handed straight to core helpers, no duplicated state) and
   inbound accepts (core's pt_handle_incoming_connection owns that). The
   per-peer connect/data/close transitions are left for the iterator. */
static void posix_select_round(PT_Context_Internal *ctx)
{
    int maxfd, ret;
    struct timeval tv;

    FD_ZERO(&g_posix.ev_readfds);
    FD_ZERO(&g_posix.ev_writefds);
    g_posix.ev_cursor = 0;

    maxfd = watch_sockets(ctx, &g_posix.ev_readfds, &g_posix.ev_writefds);
    if (maxfd < 0) return;

    tv.tv_sec = 0;
    tv.tv_usec = 0;
    ret = select(maxfd + 1, &g_posix.ev_readfds, &g_posix.ev_writefds,
                 NULL, &tv);
    if (ret <= 0) {
        FD_ZERO(&g_posix.ev_readfds);
        FD_ZERO(&g_posix.ev_writefds);
        return;
    }

    drain_datagrams(ctx, g_posix.discovery_fd, pt_discovery_receive);
    accept_inbound(ctx);
    drain_datagrams(ctx, g_posix.udp_msg_fd, pt_messaging_process_udp_data);
}

/* The longest PT_Wait sleeps: PT_Poll has timers of its own. */
#define WAIT_MAX_MS 1000

/* What a wait watches besides: room for the bytes still queued, and the
   links that are being closed in the background.  Returns the highest fd. */
static int watch_unsent(const PT_Context_Internal *ctx, fd_set *rd,
                        fd_set *wr, int maxfd)
{
    int i;

    for (i = 0; i < ctx->max_peers; i++) {
        int fd = ctx->peers[i].platform_peer.tcp_fd;
        if (ctx->peers[i].in_use && fd >= 0 && ctx->peers[i].txq_len > 0) {
            watch_fd(fd, wr, &maxfd);
        }
    }
    for (i = 0; i < CLOSING_MAX; i++) {
        const PosixClosing *c = &g_posix.closing[i];
        if (c->link.state == PT_LINK_FREE) continue;
        watch_fd(c->fd, rd, &maxfd);
        if (c->link.parting.left > 0) watch_fd(c->fd, wr, &maxfd);
    }
    return maxfd;
}

int PT_Wait(const PT_Context *context, int input, int ms)
{
    const PT_Context_Internal *ctx = (const PT_Context_Internal *)context;
    fd_set rd, wr;
    struct timeval tv;
    int maxfd;

    if (!ctx) return 0;
    if (ms < 0) ms = 0;
    if (ms > WAIT_MAX_MS) ms = WAIT_MAX_MS;
    if (input >= FD_SETSIZE) input = -1;

    FD_ZERO(&rd);
    FD_ZERO(&wr);
    maxfd = watch_unsent(ctx, &rd, &wr, watch_sockets(ctx, &rd, &wr));
    if (input >= 0) watch_fd(input, &rd, &maxfd);

    tv.tv_sec = ms / 1000;
    tv.tv_usec = (ms % 1000) * 1000L;
    if (select(maxfd + 1, &rd, &wr, NULL, &tv) <= 0) return 0;
    return input >= 0 && FD_ISSET(input, &rd) ? 1 : 0;
}

static long posix_tcp_read(PT_Context_Internal *ctx, PT_Peer_Internal *peer)
{
    int fd = peer->platform_peer.tcp_fd;
    size_t space = peer->tcp_recv_size - peer->tcp_recv_len;
    ssize_t n;

    (void)ctx;
    if (fd < 0 || space == 0) return 0;
    n = recv(fd, (char *)peer->tcp_recv_buf + peer->tcp_recv_len, space, 0);
    if (n > 0) {
        peer->tcp_recv_len += (size_t)n;
        return (long)n;
    }
    /* nothing yet, a spurious readiness or a signal: try again later */
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) {
        return 0;
    }
    return -1;
}

/* Event iterator: on the first call of a round, run the select() and
   handle non-lifecycle I/O; then return one per-peer lifecycle event
   per call (CONNECTED / DATA / CLOSED).  The recv() that fills the
   peer buffer stays here (it is irreducibly platform); the resulting
   state transition is core's job via pt_apply_platform_event(). */
static int posix_next_event(PT_Context_Internal *ctx, PT_Event *out)
{
    int i;

    if (g_posix.ev_round != ctx) {
        service_closing(ctx);
        posix_select_round(ctx);
        g_posix.ev_round = ctx;
    }

    for (i = g_posix.ev_cursor; i < ctx->max_peers; i++) {
        int fd = ctx->peers[i].platform_peer.tcp_fd;
        if (!ctx->peers[i].in_use || fd < 0) continue;

        /* Outgoing connect completed (writable)? */
        if (ctx->peers[i].dial > PT_DIAL_IDLE &&
            FD_ISSET(fd, &g_posix.ev_writefds)) {
            int err = 0;
            socklen_t errlen = sizeof(err);
            getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &errlen);
            if (err != 0) PT_DIAL_FAILED(&ctx->peers[i], dial_why(err));

            g_posix.ev_cursor = i + 1;
            out->type = PT_EVT_CONNECTED;
            out->peer = &ctx->peers[i];
            out->ok = (err == 0);
            return 1;
        }

        /* Readable data, or the end of the link, on a connected peer? */
        if (ctx->peers[i].state == PT_PEER_CONNECTED &&
            FD_ISSET(fd, &g_posix.ev_readfds)) {
            long n = posix_tcp_read(ctx, &ctx->peers[i]);
            if (n != 0) {
                g_posix.ev_cursor = i + 1;
                out->type = n > 0 ? PT_EVT_DATA : PT_EVT_CLOSED;
                out->peer = &ctx->peers[i];
                return 1;
            }
        }
    }

    /* Round drained */
    g_posix.ev_round = NULL;
    out->type = PT_EVT_NONE;
    out->peer = NULL;
    return 0;
}

/* ------------------------------------------------------------------ */
/* Ops table                                                           */
/* ------------------------------------------------------------------ */

static PT_PlatformOps posix_ops = {
    posix_init,
    posix_shutdown,
    posix_udp_broadcast,
    posix_udp_send,
    posix_udp_listen,
    posix_tcp_listen,
    posix_tcp_connect,
    posix_tcp_send,
    posix_tcp_disconnect,
    posix_tcp_read,
    NULL,   /* cleanup_streams: POSIX sockets don't need explicit cleanup */
    posix_next_event,
    &g_closing
};

PT_PlatformOps *posix_get_ops(void)
{
    return &posix_ops;
}

#endif /* PT_PLATFORM_POSIX */

/* ---- for a server (peertalk_server.h) ---- */

void PT_OnOtherApp(PT_Context *ctx, PT_OtherAppCallback cb, void *user_data)
{
    PT_Context_Internal *in = (PT_Context_Internal *)ctx;
    if (!in) return;
    in->callbacks.on_other_app = cb;
    in->callbacks.on_other_app_data = user_data;
}
