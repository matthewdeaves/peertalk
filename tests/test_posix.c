/*
 * test_posix.c -- the POSIX backend, one system call at a time.
 *
 * It includes pt_posix.c with the system calls renamed to stand-ins, which
 * record what was asked for and can be told to fail; unless told otherwise
 * they call the real thing.  So a test reaches what a running program
 * seldom shows: a failing socket, a full buffer, a signal, a strange
 * interface list.
 */

#define _DEFAULT_SOURCE 1
#define _GNU_SOURCE 1

#include "peertalk.h"
#include "../src/core/pt_internal.h"

#include <sys/types.h>
#include <sys/socket.h>
#include <sys/select.h>
#include <sys/time.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#include <net/if.h>
#include <ifaddrs.h>
#include <sys/utsname.h>
#include <time.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#ifdef __APPLE__
#include <mach/mach_time.h>
#endif

#include "check.h"

/* ------------------------------------------------------------------ */
/* Stand-ins                                                           */
/* ------------------------------------------------------------------ */

enum {
    S_SOCKET, S_BIND, S_LISTEN, S_CONNECT, S_ACCEPT, S_SEND, S_RECV,
    S_SENDTO, S_RECVFROM, S_SELECT, S_SHUTDOWN, S_FCNTL, S_SOCKNAME,
    S_SOCKERR, S_UNAME, S_CLOCK, S_NOSIGPIPE, S_COUNT
};

static struct {
    int calls[S_COUNT];
    int err[S_COUNT];           /* fail with this errno */
    int left[S_COUNT];          /* that many times; -1 = for good */
    unsigned short bind_fails;  /* only the bind to this port */
    int socket_returns;         /* an fd number to make up, 0 = none */
    int accept_returns;
    int accept_blind;           /* take the call, say nothing of who */
    long recv_returns;          /* >0: that many bytes, without a socket */
    long send_returns;          /* >=0: claim this much */
    int recvfrom_forever;
    int closed[64], closes;
    int frees, ifaces_freed;
    struct sockaddr_in to[16];  /* sendto's destinations */
    int to_fd[16], sends_to;
    int sendto_fails;           /* bit n: the nth call fails */
    int sendto_errno;           /* what with; 0: no way there */
    struct sockaddr_in dialled;
    int nfds;
    struct timeval wait;
    int fake_net;               /* interfaces and route below */
    size_t mask_len;            /* not 0: netmasks are cut to this, as BSD's */
    const char *route;
    int ifaces;
    struct { const char *ip; unsigned flags; } iface[10];
    time_t clock;
} t;

static void t_reset(void)
{
    memset(&t, 0, sizeof(t));
    t.send_returns = -1;
}

static void t_fail(int call, int err, int times)
{
    t.err[call] = err;
    t.left[call] = times;
}

static int failing(int call)
{
    t.calls[call]++;
    if (t.left[call] == 0) return 0;
    if (t.left[call] > 0) t.left[call]--;
    errno = t.err[call];
    return 1;
}

static int t_socket(int d, int type, int proto)
{
    if (failing(S_SOCKET)) return -1;
    if (t.socket_returns) return t.socket_returns;
    return socket(d, type, proto);
}

static int t_bind(int fd, const struct sockaddr *a, socklen_t len)
{
    struct sockaddr_in in;

    memcpy(&in, a, sizeof(in));
    if (t.bind_fails && ntohs(in.sin_port) == t.bind_fails) {
        errno = t.err[S_BIND];
        return -1;
    }
    return bind(fd, a, len);
}

static int t_listen(int fd, int backlog)
{
    return failing(S_LISTEN) ? -1 : listen(fd, backlog);
}

static int t_connect(int fd, const struct sockaddr *a, socklen_t len)
{
    memcpy(&t.dialled, a, sizeof(t.dialled));
    if (failing(S_CONNECT)) return -1;
    return t.fake_net ? 0 : connect(fd, a, len);
}

static int t_accept(int fd, struct sockaddr *a, socklen_t *len)
{
    if (failing(S_ACCEPT)) return -1;
    if (t.accept_returns) {
        /* with an address: a caller with none is hung up on anyway */
        struct sockaddr_in *in = (struct sockaddr_in *)a;

        memset(in, 0, sizeof(*in));
        in->sin_family = AF_INET;
        in->sin_addr.s_addr = inet_addr("10.0.0.9");
        return t.accept_returns;
    }
    if (t.accept_blind) {
        *len = 0;
        return accept(fd, NULL, NULL);
    }
    return accept(fd, a, len);
}

static ssize_t t_send(int fd, const void *p, size_t n, int flags)
{
    if (failing(S_SEND)) return -1;
    if (t.send_returns >= 0) return (ssize_t)t.send_returns;
    return send(fd, p, n, flags);
}

static ssize_t t_recv(int fd, void *p, size_t n, int flags)
{
    if (failing(S_RECV)) return -1;
    if (t.recv_returns > 0) return (ssize_t)t.recv_returns;
    return recv(fd, p, n, flags);
}

static ssize_t t_sendto(int fd, const void *p, size_t n, int flags,
                        const struct sockaddr *a, socklen_t len)
{
    int i = t.sends_to++;

    (void)p; (void)flags; (void)len;
    if (i < 16) {
        memcpy(&t.to[i], a, sizeof(t.to[i]));
        t.to_fd[i] = fd;
    }
    if (t.sendto_fails & (1 << i)) {
        errno = t.sendto_errno ? t.sendto_errno : ENETUNREACH;
        return -1;
    }
    return (ssize_t)n;
}

static ssize_t t_recvfrom(int fd, void *p, size_t n, int flags,
                          struct sockaddr *a, socklen_t *len)
{
    if (failing(S_RECVFROM)) return -1;
    if (t.recvfrom_forever) {
        struct sockaddr_in in;
        memset(&in, 0, sizeof(in));
        memcpy(a, &in, sizeof(in));
        return 0;
    }
    return recvfrom(fd, p, n, flags, a, len);
}

static int t_select(int n, fd_set *r, fd_set *w, fd_set *e,
                    struct timeval *tv)
{
    t.nfds = n;
    t.wait = *tv;
    if (failing(S_SELECT)) return t.err[S_SELECT] ? -1 : 0;
    return select(n, r, w, e, tv);
}

static int t_shutdown(int fd, int how)
{
    t.calls[S_SHUTDOWN]++;
    return shutdown(fd, how);
}

static int t_close(int fd)
{
    int rc;

    if (t.closes < 64) t.closed[t.closes] = fd;
    t.closes++;
    rc = close(fd);
    errno = EBADF;      /* as a careless caller would see it */
    return rc;
}

static int t_fcntl(int fd, int cmd, int arg)
{
    if (cmd == F_GETFL && failing(S_FCNTL)) return -1;
    return fcntl(fd, cmd, arg);
}

static int t_getsockname(int fd, struct sockaddr *a, socklen_t *len)
{
    struct sockaddr_in in;

    if (failing(S_SOCKNAME)) return -1;
    if (!t.fake_net) return getsockname(fd, a, len);
    memset(&in, 0, sizeof(in));
    in.sin_family = AF_INET;
    in.sin_addr.s_addr = inet_addr(t.route);
    memcpy(a, &in, sizeof(in));
    return 0;
}

static int t_getsockopt(int fd, int level, int name, void *v, socklen_t *len)
{
    if (name == SO_ERROR && failing(S_SOCKERR)) {
        memcpy(v, &t.err[S_SOCKERR], sizeof(int));
        return 0;
    }
    return getsockopt(fd, level, name, v, len);
}

/* so that a system without it runs the code of one with it */
#ifndef SO_NOSIGPIPE
#define SO_NOSIGPIPE 0x1022
#endif

static int t_setsockopt(int fd, int level, int name, const void *v,
                        socklen_t len)
{
    if (level != SOL_SOCKET || name != SO_NOSIGPIPE)
        return setsockopt(fd, level, name, v, len);
    if (failing(S_NOSIGPIPE)) return -1;
    if (*(const int *)v != 1) return -1;       /* asked for, not refused */
#ifdef __APPLE__
    return setsockopt(fd, level, name, v, len);
#else
    return 0;               /* the stand-in number below means nothing here */
#endif
}

static int t_getifaddrs(struct ifaddrs **list)
{
    static struct ifaddrs ifa[10];
    static struct sockaddr_in addr[10], mask;
    int i;

    if (!t.fake_net) return getifaddrs(list);
    mask.sin_family = AF_INET;
    mask.sin_addr.s_addr = inet_addr("255.255.255.0");
    for (i = 0; i < t.ifaces; i++) {
        memset(&ifa[i], 0, sizeof(ifa[i]));
        addr[i].sin_family = AF_INET;
        addr[i].sin_addr.s_addr = inet_addr(t.iface[i].ip);
        ifa[i].ifa_next = i + 1 < t.ifaces ? &ifa[i + 1] : NULL;
        ifa[i].ifa_flags = t.iface[i].flags;
        ifa[i].ifa_addr = (struct sockaddr *)&addr[i];
        ifa[i].ifa_netmask = (struct sockaddr *)&mask;
    }
    if (t.mask_len && t.ifaces) {
        /* BSD ends a netmask at its last byte that is set; ASan sees more
           being read */
        static void *cut;

        free(cut);
        cut = malloc(t.mask_len);
        memcpy(cut, &mask, t.mask_len);
        for (i = 0; i < t.ifaces; i++) ifa[i].ifa_netmask = cut;
    }
    *list = t.ifaces ? ifa : NULL;
    return 0;
}

static void t_freeifaddrs(struct ifaddrs *list)
{
    t.ifaces_freed++;
    if (!t.fake_net) freeifaddrs(list);
}

static int t_uname(struct utsname *u)
{
    if (failing(S_UNAME)) return -1;
    memset(u, 0, sizeof(*u));
    strcpy(u->sysname, "TestOS");
    return 0;
}

static void t_free(void *p)
{
    t.frees++;
    free(p);
}

#define setsockopt(f, lv, n, v, l) t_setsockopt(f, lv, n, v, l)
#define socket(d, ty, p)          t_socket(d, ty, p)
#define bind(f, a, l)             t_bind(f, a, l)
#define listen(f, b)              t_listen(f, b)
#define connect(f, a, l)          t_connect(f, a, l)
#define accept(f, a, l)           t_accept(f, a, l)
#define send(f, p, n, fl)         t_send(f, p, n, fl)
#define recv(f, p, n, fl)         t_recv(f, p, n, fl)
#define sendto(f, p, n, fl, a, l) t_sendto(f, p, n, fl, a, l)
#define recvfrom(f, p, n, fl, a, l) t_recvfrom(f, p, n, fl, a, l)
#define select(n, r, w, e, tv)    t_select(n, r, w, e, tv)
#define shutdown(f, h)            t_shutdown(f, h)
#define close(f)                  t_close(f)
#define fcntl(f, c, a)            t_fcntl(f, c, a)
#define getsockname(f, a, l)      t_getsockname(f, a, l)
#define getsockopt(f, lv, n, v, l) t_getsockopt(f, lv, n, v, l)
#define getifaddrs(l)             t_getifaddrs(l)
#define freeifaddrs(l)            t_freeifaddrs(l)
#define uname(u)                  t_uname(u)
#define free(p)                   t_free(p)
#ifdef __APPLE__
/* Mac OS X 10.4 has no clock_gettime: there the ticks are whole seconds. */
static uint64_t t_ticks(void)
{
    return t.clock ? (uint64_t)t.clock : mach_absolute_time();
}
static kern_return_t t_timebase(mach_timebase_info_data_t *tb)
{
    if (!t.clock) return mach_timebase_info(tb);
    tb->numer = 1000000000;
    tb->denom = 1;
    return KERN_SUCCESS;
}
#define mach_absolute_time()      t_ticks()
#define mach_timebase_info(tb)    t_timebase(tb)
#else
static int t_clock_gettime(clockid_t id, struct timespec *ts)
{
    if (failing(S_CLOCK)) return -1;
    if (!t.clock) return clock_gettime(id, ts);
    ts->tv_sec = t.clock;
    ts->tv_nsec = 0;
    return 0;
}
#define clock_gettime(i, ts)      t_clock_gettime(i, ts)
#endif

#define PT_SA_LEN(sa) (t.mask_len ? t.mask_len : sizeof(struct sockaddr_in))
#include "../src/platform/posix/pt_posix.c" /* NOLINT(bugprone-suspicious-include) */

#undef socket
#undef bind
#undef listen
#undef connect
#undef accept
#undef send
#undef recv
#undef sendto
#undef recvfrom
#undef select
#undef shutdown
#undef close
#undef fcntl
#undef getsockname
#undef getsockopt
#undef getifaddrs
#undef freeifaddrs
#undef uname
#undef free
#ifndef __APPLE__
#undef clock_gettime
#endif

/* ------------------------------------------------------------------ */
/* Helpers                                                             */
/* ------------------------------------------------------------------ */

static PT_Context_Internal *g_ctx;
static char g_log[4096];

static void keep_log(const char *msg, int len, void *ud)
{
    size_t used = strlen(g_log);

    (void)ud;
    if (used + (size_t)len + 2 < sizeof(g_log)) {
        memcpy(g_log + used, msg, (size_t)len);
        g_log[used + (size_t)len] = '\n';
        g_log[used + (size_t)len + 1] = '\0';
    }
}

static int logged(const char *text)
{
    return strstr(g_log, text) != NULL;
}

static unsigned long ip_of(const char *s)
{
    return (unsigned long)inet_addr(s);
}

static int is_open(int fd)
{
    return fcntl(fd, F_GETFD) != -1;
}

static int was_closed(int fd)
{
    int i;
    for (i = 0; i < t.closes && i < 64; i++) {
        if (t.closed[i] == fd) return 1;
    }
    return 0;
}

static int sock_flag(int fd, int level, int name)
{
    int v = 0;
    socklen_t len = sizeof(v);
    getsockopt(fd, level, name, &v, &len);
    return v != 0;
}

/* The test cannot be set up: say why (used-up ports do it) and stop. */
static void give_up(const char *what)
{
    perror(what);
    exit(2);
}

/* A connected pair of loopback TCP sockets, both non-blocking. */
static void tcp_pair(int sv[2])
{
    struct sockaddr_in a;
    socklen_t len = sizeof(a);
    int l = socket(AF_INET, SOCK_STREAM, 0);

    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(0x7F000001UL);
    if (bind(l, (struct sockaddr *)&a, sizeof(a)) != 0 || listen(l, 1) != 0 ||
        getsockname(l, (struct sockaddr *)&a, &len) != 0)
        give_up("tcp_pair listen");
    sv[0] = socket(AF_INET, SOCK_STREAM, 0);
    if (connect(sv[0], (struct sockaddr *)&a, sizeof(a)) != 0)
        give_up("tcp_pair connect");
    sv[1] = accept(l, NULL, NULL);
    close(l);
    fcntl(sv[0], F_SETFL, O_NONBLOCK);
    fcntl(sv[1], F_SETFL, O_NONBLOCK);
}

static int readable(int fd)
{
    fd_set r;
    struct timeval tv;
    FD_ZERO(&r);
    FD_SET(fd, &r);
    tv.tv_sec = 2;
    tv.tv_usec = 0;
    return select(fd + 1, &r, NULL, NULL, &tv) == 1;
}

static void start(void)
{
    t_reset();
    if (PT_Init((PT_Context **)&g_ctx, "posix") != PT_OK) {
        printf("PT_Init failed\n");
        exit(2);
    }
    t_reset();
}

static void stop(void)
{
    t_reset();
    PT_Shutdown((PT_Context *)g_ctx);
    g_ctx = NULL;
}

/* A known peer in slot i, holding fd. */
static PT_Peer_Internal *peer_in(int i, int fd, PT_PeerState state)
{
    PT_Peer_Internal *p = &g_ctx->peers[i];

    p->in_use = 1;
    if (i >= g_ctx->peer_top) g_ctx->peer_top = i + 1;
    p->state = state;
    p->ip_addr = ip_of("127.0.0.1");
    p->platform_peer.tcp_fd = fd;
    return p;
}

/* A peer as a dial made at that second left it; 0 for no dial. */
static void dial_at(PT_Peer_Internal *p, unsigned long stamp)
{
    p->connect_start = stamp;
    p->dial = stamp ? PT_DIAL_PENDING : PT_DIAL_IDLE;
}

static void peer_out(PT_Peer_Internal *p)
{
    p->in_use = 0;
    p->state = PT_PEER_DISCOVERED;
    p->platform_peer.tcp_fd = -1;
    dial_at(p, 0);
    p->tx_failed = 0;
    p->dial_why = 0;
}

/* ------------------------------------------------------------------ */
/* Starting and stopping                                               */
/* ------------------------------------------------------------------ */

/* A close under way, as posix_tcp_disconnect leaves one. */
static void closing_at_slot(int i, int fd, PT_Peer_Internal *peer)
{
    g_posix.closing[i].fd = fd;
    g_posix.closing[i].link.state = PT_LINK_PARTING;
    g_posix.closing[i].link.parting.peer = peer;
    g_posix.closing[i].link.parting.left = 0;
}

static int no_socket_left(void)
{
    int i;
    for (i = 0; i < PT_MAX_PEERS; i++) {
        if (g_posix.closing[i].link.state != PT_LINK_FREE) return 0;
    }
    return g_posix.discovery_fd == -1 && g_posix.tcp_listen_fd == -1 &&
           g_posix.udp_msg_fd == -1;
}

/* PT_Init with one port taken: it says which, and leaves nothing open. */
static void port_taken(int which, const char *text, int err)
{
    PT_Context *ctx = NULL;
    char want[64];

    t_reset();
    g_log[0] = '\0';
    t.bind_fails = seam_port[which];
    t.err[S_BIND] = err;
    CHECK(PT_Init(&ctx, "x") ==
              (err == EADDRINUSE ? PT_ERR_PORT_TAKEN : PT_ERR_INIT),
          "no start with a port taken, and it says which kind");
    sprintf(want, "Cannot open %s port %u: %s", text,
            (unsigned)seam_port[which], strerror(err));
    CHECK(logged(want), want);
    CHECK(logged("another PeerTalk") == (err == EADDRINUSE),
          "names another copy only when the port is in use");
    CHECK(t.closes >= which + 1, "closes what it opened");
    CHECK(no_socket_left(), "and forgets it");
}

static void test_ports_taken(void)
{
    port_taken(0, "UDP", EADDRINUSE);
    port_taken(1, "TCP", EACCES);
    port_taken(2, "UDP", EADDRINUSE);
}

/* One context a program: a second one would take the first one's sockets. */
static void test_second_init(void)
{
    PT_Context *ctx = NULL;

    start();
    g_log[0] = '\0';
    CHECK(PT_Init(&ctx, "x") == PT_ERR_ALREADY_RUNNING && !ctx,
          "no second one");
    CHECK(logged("already running"), "and the log says why");
    CHECK(t.closes == 0, "the first keeps its sockets");
    stop();
    start();            /* after PT_Shutdown it may be asked for again */
    stop();
}

static void test_fd_beyond_select(void)
{
    PT_Context *ctx = NULL;

    t_reset();
    g_log[0] = '\0';
    t.socket_returns = FD_SETSIZE;
    CHECK(PT_Init(&ctx, "x") == PT_ERR_INIT, "select cannot watch it");
    CHECK(was_closed(FD_SETSIZE), "so it is closed");
    CHECK(logged(strerror(EMFILE)), "and reported as too many files");
    t_reset();
    t_fail(S_SOCKET, EMFILE, -1);
    CHECK(PT_Init(&ctx, "x") == PT_ERR_INIT, "no sockets, no start");
    CHECK(t.closes == 0, "nothing to close");
    CHECK(fd_fits_select(FD_SETSIZE - 1) == 1, "the last number that fits");
}

/* The run number our announcements carry follows the clock and is never 0,
   which means "not heard". */
static void test_run_number(void)
{
    static const struct { time_t clock; unsigned char run; } at[] = {
        { 0x104, 5 }, { 0xFF, 1 }         /* the second reads 0x100 */
    };
    PT_Context *ctx;
    int i;

    for (i = 0; i < 2; i++) {
        t_reset();
        t.clock = at[i].clock;
        CHECK(PT_Init(&ctx, "x") == PT_OK, "start");
        if (!ctx) continue;     /* nothing to read */
        CHECK(((PT_Context_Internal *)ctx)->discovery_pkt[PT_DISCOVERY_RUN] ==
              at[i].run, "the run number");
        PT_Shutdown(ctx);
    }
    t_reset();
}

static void test_socket_setup(void)
{
    start();
    CHECK(sock_flag(g_posix.discovery_fd, SOL_SOCKET, SO_BROADCAST),
          "discovery may broadcast");
    CHECK(sock_flag(g_posix.udp_msg_fd, SOL_SOCKET, SO_BROADCAST),
          "so may messages");
    CHECK(sock_flag(g_posix.tcp_listen_fd, SOL_SOCKET, SO_REUSEADDR),
          "a restart may reuse the port");
    CHECK(fcntl(g_posix.discovery_fd, F_GETFL) & O_NONBLOCK, "never blocks");
    CHECK(fcntl(g_posix.tcp_listen_fd, F_GETFL) & O_NONBLOCK, "nor this");
    CHECK(!g_posix.listening, "not listening until asked");
    stop();
    CHECK(no_socket_left(), "shutdown leaves no socket");
}

/* A socket may be number 0, when the program has closed its input. */
static void test_descriptor_zero(void)
{
    int saved = dup(0);

    close(0);
    start();
    CHECK(g_posix.discovery_fd == 0, "discovery got number 0");
    g_ctx->discovery_listening = 1;
    FD_ZERO(&g_posix.ev_readfds);
    FD_ZERO(&g_posix.ev_writefds);
    watch_sockets(g_ctx, &g_posix.ev_readfds, &g_posix.ev_writefds);
    CHECK(FD_ISSET(0, &g_posix.ev_readfds), "and is watched");
    FD_ZERO(&g_posix.ev_readfds);
    FD_SET(0, &g_posix.ev_readfds);
    t_reset();
    drain_datagrams(g_ctx, 0, pt_discovery_receive);
    CHECK(t.calls[S_RECVFROM] == 1, "and read");
    stop();
    CHECK(was_closed(0), "and closed");
    dup2(saved, 0);
    close(saved);
}

static void test_shutdown_closes_all(void)
{
    int sv[2], sw[2], so[2], sc[2], fds[3];

    start();
    fds[0] = g_posix.discovery_fd;
    fds[1] = g_posix.tcp_listen_fd;
    fds[2] = g_posix.udp_msg_fd;
    tcp_pair(sv);
    tcp_pair(sw);
    tcp_pair(so);
    tcp_pair(sc);
    peer_in(0, so[0], PT_PEER_CONNECTED);   /* the first slots too */
    peer_in(1, sv[0], PT_PEER_CONNECTED);
    closing_at_slot(0, sc[0], &g_ctx->peers[2]);
    closing_at_slot(PT_MAX_PEERS - 1, sw[0], &g_ctx->peers[2]);
    t_reset();
    posix_shutdown(g_ctx);
    CHECK(!is_open(fds[0]) && !is_open(fds[1]) && !is_open(fds[2]),
          "the three sockets");
    CHECK(!is_open(sv[0]) && !is_open(sw[0]), "links, open or closing");
    CHECK(!is_open(so[0]) && !is_open(sc[0]), "in the first slot as well");
    CHECK(g_ctx->peers[1].platform_peer.tcp_fd == -1, "forgotten");
    CHECK(no_socket_left() && t.closes == 7, "each once");
    t_reset();
    posix_shutdown(g_ctx);
    CHECK(t.closes == 0, "a second time there is nothing left");
    peer_out(&g_ctx->peers[0]);
    peer_out(&g_ctx->peers[1]);
    close(sv[1]);
    close(sw[1]);
    close(so[1]);
    close(sc[1]);
    stop();
}

/* ------------------------------------------------------------------ */
/* Clock, log, memory                                                  */
/* ------------------------------------------------------------------ */

static void test_system(void)
{
    t_reset();
    g_log[0] = '\0';
    pt_platform_log_info();
    CHECK(logged("Platform: TestOS"), "names the system");
    g_log[0] = '\0';
    t_fail(S_UNAME, EFAULT, 1);
    pt_platform_log_info();
    CHECK(!logged("Platform:") && logged("Backend: POSIX"),
          "or says nothing of it");
    t_reset();
    pt_sys_free(pt_sys_alloc(8));
    CHECK(t.frees == 1, "memory goes back");
    t.clock = 100;
    CHECK(pt_platform_time() == 101, "seconds, never 0");
#ifndef __APPLE__
    t_fail(S_CLOCK, EINVAL, 1);
    CHECK(pt_platform_time() == 101, "a failing clock stands still");
#endif
}

/* ------------------------------------------------------------------ */
/* Interfaces                                                          */
/* ------------------------------------------------------------------ */

#define UP (IFF_UP | IFF_BROADCAST | IFF_RUNNING)

static void net(const char *route)
{
    t_reset();
    t.fake_net = 1;
    t.route = route;
    if (!route) t_fail(S_CONNECT, ENETUNREACH, -1);
}

static void add_if(const char *ip, unsigned flags)
{
    t.iface[t.ifaces].ip = ip;
    t.iface[t.ifaces].flags = flags;
    t.ifaces++;
}

static void test_route_address(void)
{
    start();
    net("10.0.0.5");
    CHECK(get_route_ip() == ip_of("10.0.0.5"), "the route's own address");
    CHECK(t.dialled.sin_family == AF_INET && ntohs(t.dialled.sin_port) == 80 &&
          t.dialled.sin_addr.s_addr == inet_addr("8.8.8.8"),
          "asked of an address outside");
    CHECK(t.closes == 1, "socket closed");
    net(NULL);
    CHECK(get_route_ip() == 0 && t.closes == 1, "no route");
    net("10.0.0.5");
    t_fail(S_SOCKNAME, ENOBUFS, 1);
    CHECK(get_route_ip() == 0 && t.closes == 1, "no address");
    net("10.0.0.5");
    t_fail(S_SOCKET, EMFILE, 1);
    CHECK(get_route_ip() == 0 && t.closes == 0, "no socket");
    stop();
}

static void test_interface_choice(void)
{
    start();
    net(NULL);
    add_if("10.0.0.1", IFF_BROADCAST | IFF_RUNNING);       /* down */
    add_if("127.0.0.1", UP | IFF_LOOPBACK);
    add_if("10.0.1.1", IFF_UP | IFF_BROADCAST);            /* no carrier */
    add_if("10.0.2.1", UP);
    add_if("10.0.2.2", UP);                                /* same subnet */
    add_if("10.0.3.1", IFF_UP | IFF_RUNNING);              /* no broadcast */
    scan_interfaces(g_ctx);
    CHECK(g_ctx->own_count == 4, "addresses of what is up");
    CHECK(g_ctx->own_mask[0] == ip_of("255.255.255.0"), "with their masks");
    CHECK(g_ctx->local_ip == ip_of("10.0.2.1"), "announced from a live one");
    CHECK(g_posix.bcast_count == 2, "one broadcast a subnet");
    CHECK(g_posix.bcast[0] == inet_addr("10.0.1.255"), "its address");
    CHECK(!g_posix.bcast_primary, "none is the default route's");
    CHECK(t.ifaces_freed == 1, "the list is freed");

    net("10.0.5.1");
    add_if("10.0.4.1", UP);
    add_if("10.0.5.1", UP);
    scan_interfaces(g_ctx);
    CHECK(g_posix.bcast[0] == inet_addr("10.0.5.255") && g_posix.bcast_primary,
          "the default route's first");

    /* /8 as BSD gives it: ended after the one byte that is set */
    net(NULL);
    t.mask_len = offsetof(struct sockaddr_in, sin_addr) + 3;
    add_if("10.0.6.1", UP);
    scan_interfaces(g_ctx);
    CHECK(g_ctx->own_mask[0] == ip_of("255.255.255.0"), "a netmask cut short");
    t.mask_len = 0;
    stop();
}

static void test_interface_bounds(void)
{
    static const char *ips[10] = {
        "10.1.0.1", "10.2.0.1", "10.3.0.1", "10.4.0.1", "10.5.0.1",
        "10.6.0.1", "10.7.0.1", "10.8.0.1", "10.9.0.1", "10.10.0.1"
    };
    int i;

    start();
    net(NULL);
    for (i = 0; i < 10; i++) add_if(ips[i], UP);
    g_ctx->own_ip[0] = 0;
    scan_interfaces(g_ctx);
    CHECK(g_ctx->own_count == PT_MAX_IFACES &&
          g_posix.bcast_count == PT_MAX_IFACES, "no more than there is room");

    net("10.9.9.9");                            /* a route that is a tunnel */
    add_if("10.3.0.1", IFF_UP);
    scan_interfaces(g_ctx);
    CHECK(g_ctx->local_ip == ip_of("10.9.9.9"), "the route's, for want of one");
    net(NULL);
    add_if("10.3.0.1", IFF_UP);
    scan_interfaces(g_ctx);
    CHECK(g_ctx->local_ip == ip_of("10.3.0.1"), "else any address");
    net(NULL);
    scan_interfaces(g_ctx);
    CHECK(g_ctx->local_ip == 0 && t.ifaces_freed == 0, "else none");
    net(NULL);
    add_if("10.3.0.1", UP);
    posix_udp_listen(g_ctx, 0);
    CHECK(g_ctx->local_ip == ip_of("10.3.0.1"), "listening looks again");
    stop();
}

/* ------------------------------------------------------------------ */
/* Datagrams                                                           */
/* ------------------------------------------------------------------ */

static int went(int i, const char *ip, unsigned short port, int fd)
{
    return t.to[i].sin_family == AF_INET &&
           t.to[i].sin_addr.s_addr == inet_addr(ip) &&
           ntohs(t.to[i].sin_port) == port && t.to_fd[i] == fd;
}

static PT_Status broadcast(unsigned short port, int primary, int fails)
{
    int why = t.sendto_errno;           /* net() starts afresh */

    net(primary ? "10.0.0.1" : NULL);
    add_if("10.0.0.1", UP);
    add_if("10.0.1.1", UP);
    t.sendto_fails = fails;
    t.sendto_errno = why;
    if (port != PT_DISCOVERY_PORT) scan_interfaces(g_ctx);
    return posix_udp_broadcast(g_ctx, port, "x", 1);
}

static void test_broadcast(void)
{
    start();
    CHECK(broadcast(PT_DISCOVERY_PORT, 0, 0) == PT_OK && t.sends_to == 3,
          "everywhere and to each subnet");
    CHECK(went(0, "255.255.255.255", PT_DISCOVERY_PORT, g_posix.discovery_fd)
          && went(2, "10.0.1.255", PT_DISCOVERY_PORT, g_posix.discovery_fd),
          "announcements from the discovery socket");
    CHECK(broadcast(9, 1, 0) == PT_OK && t.sends_to == 2,
          "the default subnet has had it");
    CHECK(went(1, "10.0.1.255", 9, g_posix.udp_msg_fd),
          "other ports from the message socket");
    CHECK(broadcast(9, 1, 1) == PT_OK && t.sends_to == 3,
          "unless that failed");
    CHECK(broadcast(9, 0, 3) == PT_OK, "one way out is enough");
    CHECK(broadcast(9, 0, 7) == PT_ERR_SEND_FAILED, "none is a failure");
    t.sendto_errno = EAGAIN;
    CHECK(broadcast(9, 0, 7) == PT_ERR_QUEUE_FULL, "no room is not a break");
    t.sendto_errno = ENOBUFS;
    CHECK(broadcast(9, 0, 7) == PT_ERR_QUEUE_FULL, "nor no buffers");
    t.sendto_errno = 0;
    stop();
}

static void test_udp_send(void)
{
    PT_Peer_Internal *p;

    start();
    p = peer_in(0, -1, PT_PEER_CONNECTED);
    CHECK(posix_udp_send(g_ctx, p, 9, "x", 1) == PT_OK &&
          went(0, "127.0.0.1", 9, g_posix.udp_msg_fd), "to the peer");
    t.sendto_fails = 2;
    CHECK(posix_udp_send(g_ctx, p, 9, "x", 1) == PT_ERR_SEND_FAILED,
          "or says it failed");
    t.sendto_errno = EWOULDBLOCK;
    t.sends_to = 0;
    t.sendto_fails = 1;
    CHECK(posix_udp_send(g_ctx, p, 9, "x", 1) == PT_ERR_QUEUE_FULL,
          "a full buffer: try later");
    peer_out(p);
    stop();
}

static int g_taken;

static void take(PT_Context_Internal *ctx, const void *data, size_t len,
                 unsigned long ip)
{
    (void)ctx; (void)data; (void)len; (void)ip;
    g_taken++;
}

static void test_drain(void)
{
    start();
    FD_ZERO(&g_posix.ev_readfds);
    drain_datagrams(g_ctx, g_posix.udp_msg_fd, take);
    CHECK(t.calls[S_RECVFROM] == 0, "not readable, not read");
    FD_SET(g_posix.udp_msg_fd, &g_posix.ev_readfds);
    t.recvfrom_forever = 1;
    g_taken = 0;
    drain_datagrams(g_ctx, g_posix.udp_msg_fd, take);
    CHECK(g_taken == UDP_DRAIN_MAX, "a flood does not hold the poll");
    t.recvfrom_forever = 0;
    g_taken = 0;
    drain_datagrams(g_ctx, g_posix.udp_msg_fd, take);
    CHECK(g_taken == 0 && t.calls[S_RECVFROM] == UDP_DRAIN_MAX + 1,
          "stops at an empty socket");
    stop();
}

/* ------------------------------------------------------------------ */
/* Listening, dialling, accepting                                      */
/* ------------------------------------------------------------------ */

static void test_listen(void)
{
    start();
    t_fail(S_LISTEN, EADDRINUSE, 1);
    g_log[0] = '\0';
    CHECK(posix_tcp_listen(g_ctx) == PT_ERR_PORT_TAKEN && !g_posix.listening,
          "a failure is one");
    CHECK(logged("Cannot open TCP port"), "and is said");
    CHECK(posix_tcp_listen(g_ctx) == PT_OK && g_posix.listening, "listening");
    CHECK(posix_tcp_listen(g_ctx) == PT_OK && t.calls[S_LISTEN] == 2,
          "once is enough");
    stop();
}

static void dial_fails(PT_Peer_Internal *p, int err, int why)
{
    t_reset();
    t_fail(S_CONNECT, err, 1);
    CHECK(posix_tcp_connect(g_ctx, p) == PT_ERR_DIAL_FAILED, "dial failed");
    CHECK(p->dial_why == why && t.closes == 1, "why, and closed");
    CHECK(p->platform_peer.tcp_fd == -1, "no socket kept");
}

static void dial_goes_on(PT_Peer_Internal *p, int err)
{
    int fd;

    t_reset();
    t_fail(S_CONNECT, err, 1);
    CHECK(posix_tcp_connect(g_ctx, p) == PT_OK, "under way");
    fd = p->platform_peer.tcp_fd;
    CHECK(fd >= 0 && t.closes == 0, "socket kept");
    CHECK(ntohs(t.dialled.sin_port) == PT_TCP_PORT &&
          t.dialled.sin_addr.s_addr == p->ip_addr, "to the peer's port");
    CHECK(fcntl(fd, F_GETFL) & O_NONBLOCK, "never blocks");
    CHECK(sock_flag(fd, IPPROTO_TCP, TCP_NODELAY), "small messages leave now");
    close(fd);
    p->platform_peer.tcp_fd = -1;
}

static void test_dial(void)
{
    PT_Peer_Internal *p;

    start();
    p = peer_in(0, -1, PT_PEER_DISCOVERED);
    dial_goes_on(p, EINPROGRESS);
    dial_goes_on(p, EINTR);
    dial_fails(p, ECONNREFUSED, PT_WHY_REFUSED);
    dial_fails(p, ETIMEDOUT, PT_WHY_TIMEOUT);
    dial_fails(p, EHOSTUNREACH, PT_WHY_UNREACHABLE);
    dial_fails(p, EHOSTDOWN, PT_WHY_UNREACHABLE);
    dial_fails(p, ENETUNREACH, PT_WHY_UNREACHABLE);
    dial_fails(p, ENETDOWN, PT_WHY_UNREACHABLE);
    dial_fails(p, EPERM, PT_WHY_UNKNOWN);
    t_reset();
    t_fail(S_SOCKET, EMFILE, 1);
    CHECK(posix_tcp_connect(g_ctx, p) == PT_ERR_DIAL_FAILED, "no socket");
    t_reset();
    t.socket_returns = FD_SETSIZE;
    CHECK(posix_tcp_connect(g_ctx, p) == PT_ERR_DIAL_FAILED &&
          was_closed(FD_SETSIZE) && t.calls[S_CONNECT] == 0,
          "nor one select cannot watch");
    peer_out(p);
    stop();
}

/* A caller, as accept_inbound finds it. */
static int call_in(void)
{
    struct sockaddr_in a;
    int fd = socket(AF_INET, SOCK_STREAM, 0);

    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_port = htons(PT_TCP_PORT);
    a.sin_addr.s_addr = htonl(0x7F000001UL);
    if (connect(fd, (struct sockaddr *)&a, sizeof(a)) != 0) give_up("call_in");
    CHECK(readable(g_posix.tcp_listen_fd), "a caller waits");
    FD_ZERO(&g_posix.ev_readfds);
    FD_SET(g_posix.tcp_listen_fd, &g_posix.ev_readfds);
    return fd;
}

static void test_accept_guards(void)
{
    start();
    FD_ZERO(&g_posix.ev_readfds);
    FD_SET(g_posix.tcp_listen_fd, &g_posix.ev_readfds);
    accept_inbound(g_ctx);
    CHECK(t.calls[S_ACCEPT] == 0, "not before listening");
    posix_tcp_listen(g_ctx);
    g_ctx->discovery_listening = 1;     /* core would take a caller */
    FD_ZERO(&g_posix.ev_readfds);
    accept_inbound(g_ctx);
    CHECK(t.calls[S_ACCEPT] == 0, "not unless someone calls");
    FD_SET(g_posix.tcp_listen_fd, &g_posix.ev_readfds);
    t_fail(S_ACCEPT, ECONNABORTED, 1);
    accept_inbound(g_ctx);
    CHECK(t.closes == 0 && g_ctx->peer_count == 0, "a caller that left");
    t_reset();
    t.accept_returns = FD_SETSIZE;
    accept_inbound(g_ctx);
    CHECK(was_closed(FD_SETSIZE) && g_ctx->peer_count == 0,
          "one select cannot watch");
    stop();
}

static void test_accept(void)
{
    PT_Peer_Internal *p;
    int a, b, fd;

    start();
    posix_tcp_listen(g_ctx);
    g_ctx->discovery_listening = 1;
    g_ctx->loopback_peers = 1;
    a = call_in();
    accept_inbound(g_ctx);
    p = &g_ctx->peers[0];
    fd = p->platform_peer.tcp_fd;
    CHECK(p->state == PT_PEER_CONNECTED && fd >= 0 && is_open(fd), "taken in");
    CHECK(fcntl(fd, F_GETFL) & O_NONBLOCK, "never blocks");
    CHECK(sock_flag(fd, IPPROTO_TCP, TCP_NODELAY), "small messages leave now");
    CHECK(t.closes == 0, "and kept");

    g_ctx->discovery_listening = 0;     /* core turns callers away now */
    t_reset();
    b = call_in();
    accept_inbound(g_ctx);
    CHECK(t.closes == 1, "a refused caller is hung up on, once");
    close(a);
    close(b);
    stop();
}

/* A link we could not make safe to write on, or from nobody, is not one. */
static void test_accept_unusable(void)
{
    int a;

    start();
    posix_tcp_listen(g_ctx);
    g_ctx->discovery_listening = 1;
    g_ctx->loopback_peers = 1;

    a = call_in();
    t_reset();
    t_fail(S_NOSIGPIPE, EINVAL, 1);     /* reset before we took it */
    accept_inbound(g_ctx);
    CHECK(t.closes == 1 && g_ctx->peer_count == 0,
          "one that cannot be kept from SIGPIPE");
    close(a);

    a = call_in();
    t_reset();
    t.accept_blind = 1;
    accept_inbound(g_ctx);
    CHECK(t.closes == 1 && g_ctx->peer_count == 0, "one with no address");
    close(a);
    stop();
}

/* Nor is a dial on a socket we could not make safe. */
static void test_dial_unusable(void)
{
    PT_Peer_Internal *p;

    start();
    p = peer_in(0, -1, PT_PEER_DISCOVERED);
    t_reset();
    t_fail(S_NOSIGPIPE, EINVAL, 1);
    CHECK(posix_tcp_connect(g_ctx, p) == PT_ERR_DIAL_FAILED, "not dialled");
    CHECK(t.closes == 1 && t.calls[S_CONNECT] == 0 &&
          p->platform_peer.tcp_fd < 0, "and closed");
    stop();
}

/* The way in for a program with several contexts on one port: it accepts
   and finds the context itself. */
static void test_hand_over(void)
{
    int a, b, fd, refused;

    start();
    posix_tcp_listen(g_ctx);
    g_ctx->discovery_listening = 1;
    g_ctx->loopback_peers = 1;

    a = call_in();
    fd = accept(g_posix.tcp_listen_fd, NULL, NULL);
    adopt_inbound(g_ctx, fd, ip_of("127.0.0.1"));
    CHECK(g_ctx->peers[0].state == PT_PEER_CONNECTED &&
          g_ctx->peers[0].platform_peer.tcp_fd == fd && is_open(fd),
          "the context given has the caller");
    CHECK(fcntl(fd, F_GETFL) & O_NONBLOCK, "ready for polling");

    b = call_in();
    refused = accept(g_posix.tcp_listen_fd, NULL, NULL);
    t_reset();
    adopt_inbound(NULL, refused, ip_of("127.0.0.1"));
    CHECK(t.closes == 1 && was_closed(refused),
          "a caller no context has is hung up on");
    close(a);
    close(b);
    stop();
}

static void test_fd_held(void)
{
    start();
    CHECK(!fd_held_by_peer(g_ctx, 77), "nobody's");
    closing_at_slot(PT_MAX_PEERS - 1, 77, &g_ctx->peers[2]);
    CHECK(fd_held_by_peer(g_ctx, 77), "the background close's");
    g_posix.closing[PT_MAX_PEERS - 1].link.state = PT_LINK_FREE;
    peer_in(g_ctx->max_peers - 1, 77, PT_PEER_CONNECTED);
    CHECK(fd_held_by_peer(g_ctx, 77), "the last peer's");
    CHECK(!fd_held_by_peer(g_ctx, 78), "not another number");
    g_ctx->peers[g_ctx->max_peers - 1].in_use = 0;
    CHECK(!fd_held_by_peer(g_ctx, 77), "not a free slot's");
    peer_out(&g_ctx->peers[g_ctx->max_peers - 1]);
    peer_in(0, 77, PT_PEER_CONNECTED);
    CHECK(fd_held_by_peer(g_ctx, 77), "the first peer's");
    peer_out(&g_ctx->peers[0]);
    stop();
}

/* ------------------------------------------------------------------ */
/* Sending and reading                                                 */
/* ------------------------------------------------------------------ */

/* How long PT_Wait slept, in milliseconds, asked to sleep for ms. */
static long slept(int input, int ms, int *can_read)
{
    struct timeval a, b;

    gettimeofday(&a, NULL);
    *can_read = PT_Wait((PT_Context *)g_ctx, input, ms);
    gettimeofday(&b, NULL);
    return (long)(b.tv_sec - a.tv_sec) * 1000 +
           (long)(b.tv_usec - a.tv_usec) / 1000;
}

/* A link with bytes queued ends a wait only once there is room.  A local
   pair: full, it stays so, while TCP may take more long after send()
   refused (up to 0.3 s on Mac OS X 10.4). */
static void wait_full_link(PT_Peer_Internal *p)
{
    int un[2];
    int can;
    static char full[4096];

    if (socketpair(AF_UNIX, SOCK_STREAM, 0, un) != 0) give_up("socketpair");
    p->platform_peer.tcp_fd = un[0];
    CHECK(slept(-1, 1000, &can) < 500, "room on the local pair too");
    fcntl(un[0], F_SETFL, O_NONBLOCK);
    while (send(un[0], full, sizeof(full), 0) > 0) {}
    CHECK(slept(-1, 50, &can) >= 45, "a full link does not");
    if (close(un[0]) != 0 || close(un[1]) != 0) give_up("close");
}

/* A wait ends for the keyboard, for the network, and for room to send. */
static void test_wait(void)
{
    PT_Peer_Internal *p;
    int keys[2], sv[2];
    int can;
    static char full[4096];

    start();
    if (pipe(keys) != 0) give_up("pipe");
    t_reset();
    CHECK(slept(keys[0], 50, &can) >= 45 && !can, "nothing: the time passes");
    t_fail(S_SELECT, 0, 1);
    CHECK(PT_Wait((PT_Context *)g_ctx, -1, 60000) == 0 &&
          t.wait.tv_sec == 1 && t.wait.tv_usec == 0, "never more than 1 s");
    t_fail(S_SELECT, 0, 1);
    CHECK(PT_Wait((PT_Context *)g_ctx, -1, -5) == 0 &&
          t.wait.tv_sec == 0 && t.wait.tv_usec == 0, "nor less than none");
    t_fail(S_SELECT, EINTR, 1);
    CHECK(PT_Wait((PT_Context *)g_ctx, keys[0], 50) == 0, "a signal ends it");
    CHECK(PT_Wait(NULL, keys[0], 50) == 0, "no context, no wait");
    CHECK(slept(FD_SETSIZE, 30, &can) >= 25 && !can, "a number too high");

    if (write(keys[1], "k", 1) != 1) give_up("write to the pipe");
    CHECK(slept(keys[0], 1000, &can) < 500 && can, "a key ends the wait");

    tcp_pair(sv);
    p = peer_in(0, sv[0], PT_PEER_CONNECTED);
    CHECK(slept(-1, 50, &can) >= 45, "a quiet link does not");
    if (send(sv[1], "x", 1, 0) != 1) give_up("send on a link");
    CHECK(slept(-1, 1000, &can) < 500 && !can, "bytes on a link do");
    if (recv(sv[0], full, 1, 0) != 1) give_up("recv on a link");

    p->txq_len = 1;
    CHECK(slept(-1, 1000, &can) < 500, "room for what is queued does");
    wait_full_link(p);
    p->txq_len = 0;

    peer_out(p);
    stop();
}

/* A wait ends too for what a link that is closing waits for. */
static void test_wait_closing(void)
{
    PT_Peer_Internal *p;
    int keys[2];
    int can;
    static char full[4096];

    start();
    p = &g_ctx->peers[0];
    tcp_pair(keys);
    closing_at_slot(1, keys[0], p);
    CHECK(slept(-1, 50, &can) >= 45, "a close with all sent waits");
    if (send(keys[1], "x", 1, 0) != 1) give_up("send to a closing link");
    CHECK(slept(-1, 1000, &can) < 500, "until the far end says something");
    if (recv(keys[0], full, 1, 0) != 1) give_up("recv on a closing link");
    g_posix.closing[1].link.parting.left = 1;
    CHECK(slept(-1, 1000, &can) < 500, "or there is room for the rest");
    g_posix.closing[1].link.state = PT_LINK_FREE;
    stop();
}

static long send_with(PT_Peer_Internal *p, int err, int times, long took)
{
    t_reset();
    t_fail(S_SEND, err, times);
    t.send_returns = took;
    return posix_tcp_send(g_ctx, p, "abc", 3);
}

static void test_send(void)
{
    PT_Peer_Internal *p;

    start();
    p = peer_in(0, -1, PT_PEER_CONNECTED);
    CHECK(send_with(p, 0, 0, 3) == -1 && t.calls[S_SEND] == 0, "no link");
    p->platform_peer.tcp_fd = 0;
    CHECK(send_with(p, 0, 0, 3) == 3, "what the socket took");
    CHECK(send_with(p, 0, 0, 0) == 0, "which may be nothing");
    CHECK(send_with(p, EINTR, 2, 2) == 2 && t.calls[S_SEND] == 3,
          "after a signal, again");
    CHECK(send_with(p, EAGAIN, 1, 3) == 0, "full");
    CHECK(send_with(p, ENOBUFS, 1, 3) == 0, "out of buffers");
    CHECK(send_with(p, EPIPE, 1, 3) == -1, "broken");
    peer_out(p);
    stop();
}

static long read_with(PT_Peer_Internal *p, int err, long got)
{
    t_reset();
    if (err) t_fail(S_RECV, err, 1);
    t.recv_returns = got;
    return posix_tcp_read(g_ctx, p);
}

static void test_read(void)
{
    PT_Peer_Internal *p;
    int sv[2];

    start();
    tcp_pair(sv);
    p = peer_in(0, -1, PT_PEER_CONNECTED);
    p->tcp_recv_len = 0;
    CHECK(read_with(p, 0, 5) == 0 && t.calls[S_RECV] == 0, "no link");
    p->platform_peer.tcp_fd = sv[0];
    CHECK(write(sv[1], "hello", 5) == 5 && readable(sv[0]), "sent");
    p->tcp_recv_len = 2;
    CHECK(read_with(p, 0, 0) == 5 && p->tcp_recv_len == 7 &&
          memcmp(p->tcp_recv_buf + 2, "hello", 5) == 0, "added at the end");
    p->tcp_recv_len = p->tcp_recv_size;
    CHECK(read_with(p, 0, 5) == 0 && t.calls[S_RECV] == 0, "no room");
    p->tcp_recv_len = 0;
    CHECK(read_with(p, EAGAIN, 0) == 0, "nothing yet");
    CHECK(read_with(p, EINTR, 0) == 0, "a signal");
    CHECK(read_with(p, ECONNRESET, 0) == -1, "reset");
    close(sv[1]);
    CHECK(readable(sv[0]) && read_with(p, 0, 0) == -1, "the end");
    close(sv[0]);
    peer_out(p);
    stop();
}

/* ------------------------------------------------------------------ */
/* Closing                                                             */
/* ------------------------------------------------------------------ */

static void test_disconnect(void)
{
    PT_Peer_Internal *p;
    int sv[2], sw[2], dead[2];

    start();
    tcp_pair(sv);
    tcp_pair(sw);
    tcp_pair(dead);
    p = peer_in(3, -1, PT_PEER_CONNECTED);
    posix_tcp_disconnect(g_ctx, p);
    CHECK(t.closes == 0, "nothing to close");

    p->platform_peer.tcp_fd = dead[0];
    p->tx_failed = 1;
    posix_tcp_disconnect(g_ctx, p);
    CHECK(!is_open(dead[0]) && g_posix.closing[0].link.state == PT_LINK_FREE,
          "a broken link is dropped");

    p->tx_failed = 0;
    p->platform_peer.tcp_fd = sv[0];
    FD_SET(sv[0], &g_posix.ev_readfds);
    FD_SET(sv[0], &g_posix.ev_writefds);
    posix_tcp_disconnect(g_ctx, p);
    CHECK(g_posix.closing[0].fd == sv[0] && g_posix.closing[0].shut == 1 &&
          is_open(sv[0]) && p->platform_peer.tcp_fd == -1,
          "a good one closes in the background");
    CHECK(!FD_ISSET(sv[0], &g_posix.ev_readfds) &&
          !FD_ISSET(sv[0], &g_posix.ev_writefds),
          "what was seen of it is forgotten");

    p->platform_peer.tcp_fd = sw[0];
    posix_tcp_disconnect(g_ctx, p);
    CHECK(!is_open(sv[0]) && g_posix.closing[0].link.state == PT_LINK_FREE &&
          g_posix.closing[1].fd == sw[0], "one close a peer: the older ends");
    closing_abort(1);
    CHECK(!is_open(sw[0]) && g_posix.closing[1].fd == -1 &&
          p->txq_holder == NULL, "abort closes and lets the queue go");
    close(sv[1]);
    close(sw[1]);
    close(dead[1]);
    peer_out(p);
    stop();
}

/* A background close with n bytes still to send on fd. */
static PosixClosing *closing_of(int fd, size_t n)
{
    PT_Peer_Internal *p = peer_in(0, -1, PT_PEER_CONNECTED);
    PosixClosing *c = &g_posix.closing[0];

    p->txq_head = 0;
    p->txq_len = n;
    memset(p->txq, 'q', n);
    c->fd = fd;
    c->shut = 0;
    pt_parting_begin(&c->link.parting, p);
    c->link.state = PT_LINK_PARTING;
    p->txq_len = 0;
    g_ctx->current_time = c->link.parting.since;
    return c;
}

static void send_leaves_it(PosixClosing *c, int err, int want)
{
    t_reset();
    t_fail(S_SEND, err, 1);
    CHECK(closing_send(c) == want, "a passing fault is not a broken link");
    CHECK(c->link.parting.left == 4 && !c->shut, "nothing gone, not shut");
}

static void test_closing_send(void)
{
    PosixClosing *c;
    int sv[2];
    char buf[8];

    start();
    tcp_pair(sv);
    c = closing_of(sv[0], 4);
    send_leaves_it(c, EAGAIN, 1);
    send_leaves_it(c, ENOBUFS, 1);
    send_leaves_it(c, EINTR, 1);
    send_leaves_it(c, EPIPE, 0);
    t_reset();
    t.send_returns = 0;         /* nothing taken: later, not for ever */
    alarm(5);
    CHECK(closing_send(c) == 1 && c->link.parting.left == 4, "took nothing: later");
    alarm(0);
    t_reset();
    CHECK(closing_send(c) == 1 && c->link.parting.left == 0, "all taken");
    CHECK(c->shut == 1 && t.calls[S_SHUTDOWN] == 1, "then our end");
    CHECK(c->link.parting.peer->txq_holder == NULL, "the queue is free");
    CHECK(readable(sv[1]) && read(sv[1], buf, 8) == 4, "bytes arrive");
    CHECK(closing_send(c) == 1 && t.calls[S_SHUTDOWN] == 1, "shut once");
    peer_out(&g_ctx->peers[0]);
    stop();
    close(sv[1]);
}

static int read_closing(PosixClosing *c, int shut, int err, long got)
{
    t_reset();
    c->shut = shut;
    if (err) t_fail(S_RECV, err, 1);
    t.recv_returns = got;
    return closing_read(c);
}

static void test_closing_read(void)
{
    PosixClosing c;
    int sv[2];

    start();
    tcp_pair(sv);
    c.fd = sv[0];
    CHECK(read_closing(&c, 0, 0, 100) == 1 &&
          t.calls[S_RECV] == CLOSING_READS, "a talker does not hold the poll");
    CHECK(read_closing(&c, 1, 0, 0) == 1, "nothing yet");
    CHECK(read_closing(&c, 1, EAGAIN, 0) == 1, "full");
    CHECK(read_closing(&c, 1, EINTR, 0) == 1, "a signal");
    CHECK(read_closing(&c, 1, ECONNRESET, 0) == 0, "reset: over");
    close(sv[1]);
    CHECK(readable(sv[0]), "the far end has finished");
    CHECK(read_closing(&c, 0, 0, 0) == 1, "we have not: go on");
    CHECK(read_closing(&c, 1, 0, 0) == 0, "both have: over");
    close(sv[0]);
    stop();
}

static void test_service_closing(void)
{
    PosixClosing *c;
    int sv[2];

    start();
    tcp_pair(sv);
    c = closing_of(sv[0], 4);
    t_fail(S_SEND, EAGAIN, -1);
    service_closing(g_ctx);
    CHECK(c->fd == sv[0], "waits");
    t_reset();
    t_fail(S_SEND, EPIPE, -1);
    service_closing(g_ctx);
    CHECK(c->fd == -1 && !is_open(sv[0]), "broken: dropped");
    close(sv[1]);

    tcp_pair(sv);
    c = closing_of(sv[0], 4);
    t_reset();
    t_fail(S_RECV, ECONNRESET, -1);
    service_closing(g_ctx);
    CHECK(c->fd == -1, "reset: dropped");
    close(sv[1]);

    tcp_pair(sv);
    c = closing_of(sv[0], 4);
    g_ctx->current_time += PT_TCP_TIMEOUT;
    service_closing(g_ctx);
    CHECK(c->fd == -1, "too long: dropped");
    close(sv[1]);
    peer_out(&g_ctx->peers[0]);
    stop();
}

/* ------------------------------------------------------------------ */
/* One poll round                                                      */
/* ------------------------------------------------------------------ */

static void test_watch(void)
{
    PT_Peer_Internal *a, *b, *c;
    int high;

    start();
    g_posix.listening = 0;
    a = peer_in(0, 500, PT_PEER_CONNECTED);
    b = peer_in(1, 400, PT_PEER_DISCOVERED);
    dial_at(b, 1);
    c = peer_in(g_ctx->max_peers - 1, 450, PT_PEER_DISCOVERED);
    FD_ZERO(&g_posix.ev_readfds);
    FD_ZERO(&g_posix.ev_writefds);
    high = watch_sockets(g_ctx, &g_posix.ev_readfds, &g_posix.ev_writefds);
    CHECK(high == 500, "the highest number");
    CHECK(FD_ISSET(500, &g_posix.ev_readfds), "a link, for input");
    CHECK(FD_ISSET(400, &g_posix.ev_writefds) &&
          !FD_ISSET(400, &g_posix.ev_readfds), "a dial, for its end");
    CHECK(!FD_ISSET(450, &g_posix.ev_writefds) &&
          !FD_ISSET(450, &g_posix.ev_readfds), "not a peer doing neither");
    CHECK(!FD_ISSET(g_posix.discovery_fd, &g_posix.ev_readfds) &&
          !FD_ISSET(g_posix.tcp_listen_fd, &g_posix.ev_readfds),
          "not what nobody listens on");
    a->in_use = 0;
    FD_ZERO(&g_posix.ev_readfds);
    CHECK(watch_sockets(g_ctx, &g_posix.ev_readfds, &g_posix.ev_writefds) == 400 && !FD_ISSET(500, &g_posix.ev_readfds),
          "not a free slot");
    peer_out(a);
    peer_out(b);
    peer_out(c);
    stop();
}

static void test_select_round(void)
{
    int top;

    start();
    top = g_posix.udp_msg_fd;
    g_posix.ev_cursor = 3;
    t_fail(S_SELECT, 0, 1);             /* nothing ready */
    t.recvfrom_forever = 1;
    posix_select_round(g_ctx);
    CHECK(t.nfds == top + 1, "up to the highest");
    CHECK(t.wait.tv_sec == 0 && t.wait.tv_usec == 0, "without waiting");
    CHECK(g_posix.ev_cursor == 0, "from the first peer");
    CHECK(t.calls[S_RECVFROM] == 0 &&
          !FD_ISSET(top, &g_posix.ev_readfds), "nothing is read");
    t_reset();
    t_fail(S_SELECT, EINTR, 1);
    t.recvfrom_forever = 1;
    posix_select_round(g_ctx);
    CHECK(t.calls[S_RECVFROM] == 0 &&
          !FD_ISSET(top, &g_posix.ev_readfds), "nor after a signal");
    close(g_posix.udp_msg_fd);
    g_posix.udp_msg_fd = -1;
    t_reset();
    posix_select_round(g_ctx);
    CHECK(t.calls[S_SELECT] == 0, "nothing to watch, no select");
    stop();
}

/* An announcement from 127.0.0.1 and a call from there wait together. */
static int meet(const unsigned char *pkt, size_t len)
{
    struct sockaddr_in a;
    int u = socket(AF_INET, SOCK_DGRAM, 0);
    int c = socket(AF_INET, SOCK_STREAM, 0);

    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(0x7F000001UL);
    a.sin_port = htons(PT_DISCOVERY_PORT);
    if (sendto(u, pkt, len, 0, (struct sockaddr *)&a, sizeof(a)) < 0)
        give_up("meet announce");
    a.sin_port = htons(PT_TCP_PORT);
    if (connect(c, (struct sockaddr *)&a, sizeof(a)) != 0) give_up("meet call");
    CHECK(readable(g_posix.discovery_fd) && readable(g_posix.tcp_listen_fd),
          "both wait");
    close(u);
    posix_select_round(g_ctx);
    return c;
}

/* One poll reads what is announced before it takes a call. */
static char g_caller[PT_NAME_MAX + 1];

static void on_caller(PT_Peer *peer, void *ud)
{
    (void)ud;
    strcpy(g_caller, PT_GetPeerName(peer));
}

static void test_announcement_first(void)
{
    static const unsigned char own[] = {'P','T','L','K',3,0,1,'b','o','b',0};
    static const unsigned char other[] = {'P','T','L','K',3,0,1,
                                          0,'z',0,'b','o','b',0};
    int c;

    start();
    posix_tcp_listen(g_ctx);
    g_ctx->discovery_listening = 1;
    g_ctx->loopback_peers = 1;
    PT_OnConnected((PT_Context *)g_ctx, on_caller, NULL);
    g_caller[0] = '\0';
    c = meet(own, sizeof(own));
    CHECK(strcmp(g_caller, "bob") == 0, "connected, and known by name");
    close(c);
    stop();

    start();
    posix_tcp_listen(g_ctx);
    g_ctx->discovery_listening = 1;
    g_ctx->loopback_peers = 1;
    g_log[0] = '\0';
    c = meet(other, sizeof(other));
    CHECK(!logged("Incoming TCP connection"),
          "another program's call is never taken");
    close(c);
    stop();
}

static int event(PT_Event *e)
{
    return posix_next_event(g_ctx, e);
}

/* The address is known from PT_Init, before anything is sent. */
static void test_init_address(void)
{
    t_reset();
    net(NULL);
    add_if("10.0.2.1", UP);
    if (PT_Init((PT_Context **)&g_ctx, "posix") != PT_OK) {
        printf("PT_Init failed\n");
        exit(2);
    }
    CHECK(strcmp(PT_GetLocalAddress((PT_Context *)g_ctx), "10.0.2.1") == 0,
          "the address after PT_Init");
    stop();
}

/* A socket nothing can be written to yet, as a dial still on its way is. */
/* The sets say only what the last select() saw. */
static void test_select_sets(void)
{
    PT_Peer_Internal *p;
    int l = socket(AF_INET, SOCK_STREAM, 0);
    int sv[2];

    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0) give_up("socketpair");
    start();
    p = peer_in(0, l, PT_PEER_DISCOVERED);
    dial_at(p, 1);                      /* so it is watched for writing */
    t_fail(S_SELECT, EINTR, 1);         /* which leaves the sets as given */
    posix_select_round(g_ctx);
    CHECK(!FD_ISSET(l, &g_posix.ev_writefds),
          "a failed select is no news of a dial");

    p->platform_peer.tcp_fd = sv[0];    /* writable: this select succeeds */
    FD_SET(FD_SETSIZE - 1, &g_posix.ev_readfds);
    FD_SET(FD_SETSIZE - 1, &g_posix.ev_writefds);
    posix_select_round(g_ctx);
    CHECK(!FD_ISSET(FD_SETSIZE - 1, &g_posix.ev_readfds) &&
          !FD_ISSET(FD_SETSIZE - 1, &g_posix.ev_writefds),
          "a round starts from nothing");
    CHECK(FD_ISSET(sv[0], &g_posix.ev_writefds), "and says what it saw");
    peer_out(p);
    stop();
    close(l);
    close(sv[0]);
    close(sv[1]);
}

static void test_dial_pending(void)
{
    PT_Peer_Internal *p;
    PT_Event e;
    int l = socket(AF_INET, SOCK_STREAM, 0);

    start();
    if (listen(l, 1) != 0) give_up("listen");
    p = peer_in(0, l, PT_PEER_DISCOVERED);
    dial_at(p, 1);
    CHECK(event(&e) == 0 && e.type == PT_EVT_NONE,
          "a dial still on its way is not reported");
    peer_out(p);
    stop();
    close(l);
}

/* Rule: once his "I am full" has been read, in the same round as the dial's
   end, it stays the reason, however the dial ends.  Fixed seed. */
static void test_full_stays(void)
{
    static const int end[] = {0, ECONNRESET, ECONNREFUSED, ETIMEDOUT,
                              EHOSTUNREACH, EPIPE};
    unsigned long r = 1;
    int i, bad = 0;

    start();
    for (i = 0; i < 60 && !bad; i++) {
        PT_Peer_Internal *p;
        PT_Event e;
        int sv[2], err;

        r = r * 1103515245UL + 12345UL;
        err = end[(r >> 16) % (sizeof(end) / sizeof(end[0]))];
        tcp_pair(sv);
        p = peer_in(0, sv[0], PT_PEER_DISCOVERED);
        dial_at(p, 1);
        p->dial_why = PT_WHY_FULL;
        posix_select_round(g_ctx);
        if (err) t_fail(S_SOCKERR, err, 1);
        bad = event(&e) != 1 || p->dial_why != PT_WHY_FULL;
        if (bad) printf("  seed 1, step %d: errno %d\n", i, err);
        t_reset();
        peer_out(p);
        close(sv[0]);
        close(sv[1]);
    }
    CHECK(!bad, "full stays the reason");
    stop();
}

static void test_dial_events(void)
{
    PT_Peer_Internal *p;
    PT_Event e;
    int sv[2], sw[2];

    start();
    tcp_pair(sv);
    tcp_pair(sw);
    p = peer_in(g_ctx->max_peers - 1, sv[0], PT_PEER_DISCOVERED);
    dial_at(p, 1);
    CHECK(event(&e) == 1 && e.type == PT_EVT_CONNECTED && e.peer == p && e.ok,
          "the dial got through");
    CHECK(event(&e) == 0 && e.type == PT_EVT_NONE && !e.peer, "that is all");
    p->platform_peer.tcp_fd = sw[0];
    t_fail(S_SOCKERR, ECONNREFUSED, 1);
    CHECK(event(&e) == 1 && !e.ok && p->dial_why == PT_WHY_REFUSED,
          "or was refused");
    event(&e);
    peer_out(p);

    tcp_pair(sv);                       /* two get through at once */
    tcp_pair(sw);
    dial_at(peer_in(0, sv[0], PT_PEER_DISCOVERED), 1);
    dial_at(peer_in(1, sw[0], PT_PEER_DISCOVERED), 1);
    CHECK(event(&e) == 1 && e.peer == &g_ctx->peers[0], "one");
    CHECK(event(&e) == 1 && e.peer == &g_ctx->peers[1],
          "and the other in the same round");
    event(&e);
    close(sv[0]);
    close(sw[0]);
    peer_out(&g_ctx->peers[0]);
    peer_out(&g_ctx->peers[1]);
    stop();
    close(sv[1]);
    close(sw[1]);
}

static void test_data_events(void)
{
    PT_Peer_Internal *a, *b;
    PT_Event e;
    int sv[2], sw[2];

    start();
    tcp_pair(sv);
    tcp_pair(sw);
    a = peer_in(0, sv[0], PT_PEER_CONNECTED);
    b = peer_in(1, sw[0], PT_PEER_CONNECTED);
    a->tcp_recv_len = b->tcp_recv_len = 0;
    CHECK(event(&e) == 0, "quiet links");
    CHECK(write(sv[1], "x", 1) == 1 && readable(sv[0]), "one speaks");
    close(sw[1]);
    CHECK(readable(sw[0]), "one leaves");
    CHECK(event(&e) == 1 && e.type == PT_EVT_DATA && e.peer == a, "data");
    CHECK(event(&e) == 1 && e.type == PT_EVT_CLOSED && e.peer == b, "the end");
    CHECK(event(&e) == 0, "the round is over");
    a->in_use = 0;
    CHECK(write(sv[1], "y", 1) == 1 && readable(sv[0]), "a freed slot");
    CHECK(event(&e) == 1 && e.peer == b, "is passed over");
    event(&e);
    close(sv[0]);
    close(sw[0]);
    close(sv[1]);
    peer_out(a);
    peer_out(b);
    stop();
}

int main(void)
{
    clog_init("posix test", CLOG_LVL_DBG);
    clog_set_network_sink(keep_log, NULL);
    free_ports();

    test_ports_taken();
    test_second_init();
    test_fd_beyond_select();
    test_run_number();
    test_socket_setup();
    test_descriptor_zero();
    test_shutdown_closes_all();
    test_system();
    test_route_address();
    test_interface_choice();
    test_interface_bounds();
    test_broadcast();
    test_udp_send();
    test_drain();
    test_listen();
    test_dial();
    test_accept_guards();
    test_accept();
    test_accept_unusable();
    test_dial_unusable();
    test_hand_over();
    test_fd_held();
    test_send();
    test_wait();
    test_wait_closing();
    test_read();
    test_disconnect();
    test_closing_send();
    test_closing_read();
    test_service_closing();
    test_watch();
    test_select_round();
    test_select_sets();
    test_announcement_first();
    test_init_address();
    test_dial_pending();
    test_dial_events();
    test_full_stays();
    test_data_events();

    printf("%d checks, %d failures\n", g_checks, g_failures);
    return g_failures ? 1 : 0;
}
