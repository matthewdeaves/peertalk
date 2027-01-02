/*
 * test_server.c -- peertalk_server.h over real sockets on the loopback
 * interface.  The machines it serves are raw sockets at 127.0.0.2 and on.
 *
 * It includes pt_server.c with a few system calls renamed, so that the
 * interface can be taken away, another invented, and a call made to fail.
 * The clock stands still until a test moves it, so no test waits for a second
 * to pass (the mutation run cuts off a slow program).
 */

#define _DEFAULT_SOURCE 1
#define _GNU_SOURCE 1

#include <ifaddrs.h>
#include <net/if.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>

static int t_clock_gettime(clockid_t clock, struct timespec *ts);
static unsigned t_if_nametoindex(const char *name);
static int t_setsockopt(int fd, int level, int name, const void *value,
                        socklen_t len);
static int t_listen(int fd, int backlog);
static ssize_t t_sendto(int fd, const void *data, size_t len, int flags,
                        const struct sockaddr *to, socklen_t tolen);
static int t_getifaddrs(struct ifaddrs **list);
static void t_freeifaddrs(struct ifaddrs *list);
#define if_nametoindex t_if_nametoindex
#define setsockopt     t_setsockopt
#define listen         t_listen
#define sendto         t_sendto
#define getifaddrs     t_getifaddrs
#define freeifaddrs    t_freeifaddrs
#define clock_gettime  t_clock_gettime
#include "../src/platform/posix/pt_server.c"
#undef if_nametoindex
#undef setsockopt
#undef listen
#undef sendto
#undef getifaddrs
#undef freeifaddrs
#undef clock_gettime

#include <dirent.h>

#include "check.h"


#define RELIABLE_T 5
#define FAST_T     6

static int g_interface_gone;

/* The server's clock, in seconds. */
static time_t g_now = 1000;

static int t_clock_gettime(clockid_t clock, struct timespec *ts)
{
    (void)clock;
    ts->tv_sec = g_now;
    ts->tv_nsec = 0;
    return 0;
}

/* The calls that can be made to fail. */
static int g_refuse_interface;      /* SO_BINDTODEVICE */
static int g_refuse_listen;
static unsigned long g_unreachable; /* sendto() to this address fails */

/* A list of interfaces instead of the machine's own, and how many of the
   lists handed out have not been given back. */
static struct ifaddrs *g_list;
static int g_no_list, g_lists_held;

/* "bare0" is there with no address; so is any name beginning "sixteen", which
   is too long to be one. */
static unsigned t_if_nametoindex(const char *name)
{
    if (strcmp(name, "bare0") == 0) return 99;
    if (strncmp(name, "sixteen", 7) == 0) return 99;
    return g_interface_gone ? 0 : if_nametoindex(name);
}

static int t_setsockopt(int fd, int level, int name, const void *value,
                        socklen_t len)
{
    if (g_refuse_interface && name == SO_BINDTODEVICE) {
        errno = EPERM;
        return -1;
    }
    return setsockopt(fd, level, name, value, len);
}

static int t_listen(int fd, int backlog)
{
    if (g_refuse_listen) {
        errno = EADDRINUSE;
        return -1;
    }
    return listen(fd, backlog);
}

static ssize_t t_sendto(int fd, const void *data, size_t len, int flags,
                        const struct sockaddr *to, socklen_t tolen)
{
    const struct sockaddr_in *in = (const struct sockaddr_in *)to;

    if (g_unreachable && in->sin_addr.s_addr == g_unreachable) {
        errno = ENETUNREACH;
        return -1;
    }
    return sendto(fd, data, len, flags, to, tolen);
}

static int t_getifaddrs(struct ifaddrs **list)
{
    if (g_no_list) return -1;
    g_lists_held++;
    if (!g_list) return getifaddrs(list);
    *list = g_list;
    return 0;
}

static void t_freeifaddrs(struct ifaddrs *list)
{
    g_lists_held--;
    if (list != g_list) freeifaddrs(list);
}

/* ---- what is logged ---- */

static char g_log[4096];

static void keep_log(const char *msg, int len, void *user)
{
    size_t at = strlen(g_log);

    (void)user;
    (void)snprintf(g_log + at, sizeof(g_log) - at, "%.*s\n", len, msg);
}

static int logged(const char *what)
{
    const char *p = g_log;
    int n = 0;

    while ((p = strstr(p, what)) != NULL) {
        n++;
        p++;
    }
    return n;
}

static int open_files(void)
{
    DIR *d = opendir("/proc/self/fd");
    int n = 0;

    while (readdir(d) != NULL) n++;
    closedir(d);
    return n;
}

/* ---- what the contexts hear ---- */

typedef struct {
    PT_Context *pt;
    int messages;
    char last[64];
    char other[PT_APP_ID_MAX + 1];
    int connected;
} Program;

static Program g_alpha, g_beta;

static void on_message(PT_Peer *peer, unsigned char type, const void *data,
                       size_t len, void *user)
{
    Program *p = (Program *)user;

    (void)peer;
    (void)type;
    p->messages++;
    if (len < sizeof(p->last)) {
        memcpy(p->last, data, len);
        p->last[len] = '\0';
    }
}

static int on_other(const char *app_id, void *user)
{
    strcpy(((Program *)user)->other, app_id);
    return 1;
}

static void on_connected(PT_Peer *peer, void *user)
{
    (void)peer;
    ((Program *)user)->connected++;
}

static void serve(Program *p, const char *app)
{
    memset(p, 0, sizeof(*p));
    CHECK(PT_Init(&p->pt, "server") == PT_OK, "a context");
    TAKEN(PT_SetAppID(p->pt, app));
    PT_OnOtherApp(p->pt, on_other, p);
    PT_OnConnected(p->pt, on_connected, p);
    CHECK(PT_StartDiscovery(p->pt) == PT_OK, "looking");
    PT_RegisterMessage(p->pt, RELIABLE_T, PT_RELIABLE);
    PT_RegisterMessage(p->pt, FAST_T, PT_FAST);
    PT_OnMessage(p->pt, RELIABLE_T, on_message, p);
    PT_OnMessage(p->pt, FAST_T, on_message, p);
}

static void pause_ms(long ms)
{
    struct timespec t;

    t.tv_sec = ms / 1000;
    t.tv_nsec = (ms % 1000) * 1000000L;
    nanosleep(&t, NULL);
}

static void pump(void)
{
    int i;

    for (i = 0; i < 10; i++) {
        PT_ServerReceive();
        if (g_alpha.pt) PT_Poll(g_alpha.pt);
        if (g_beta.pt) PT_Poll(g_beta.pt);
        pause_ms(1);
    }
}

/* ---- a machine ---- */

static struct sockaddr_in address(const char *ip, unsigned short port)
{
    struct sockaddr_in a;

    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_port = htons(port);
    a.sin_addr.s_addr = inet_addr(ip);
    return a;
}

static int machine_socket(const char *ip, int kind, unsigned short port)
{
    struct sockaddr_in a = address(ip, port);
    int fd = socket(AF_INET, kind, 0);
    int one = 1;

    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    if (bind(fd, (struct sockaddr *)&a, sizeof(a)) != 0) exit(2);
    return fd;
}

static void send_to(int fd, unsigned short port, const void *data, size_t len)
{
    struct sockaddr_in a = address("127.0.0.1", port);

    CHECK(sendto(fd, data, len, 0, (struct sockaddr *)&a, sizeof(a)) ==
          (ssize_t)len, "sent");
}

static void announce(const char *ip, const char *app)
{
    static PT_Context_Internal said;
    int fd = machine_socket(ip, SOCK_DGRAM, 0);

    memset(&said, 0, sizeof(said));
    strcpy(said.name, "mac");
    strcpy(said.app_id, app);
    pt_discovery_build_packet(&said);
    send_to(fd, PT_DISCOVERY_PORT, said.discovery_pkt,
            said.discovery_pkt_len);
    close(fd);
    pump();
}

static int dial(const char *ip)
{
    struct sockaddr_in a = address("127.0.0.1", PT_TCP_PORT);
    int fd = machine_socket(ip, SOCK_STREAM, 0);

    CHECK(connect(fd, (struct sockaddr *)&a, sizeof(a)) == 0, "dialled");
    return fd;
}

static void say(int fd, const char *text)
{
    unsigned char f[64] = {0, 0, RELIABLE_T, 0};
    size_t len = strlen(text);

    f[1] = (unsigned char)len;
    memcpy(f + PT_TCP_HEADER_SIZE, text, len);
    CHECK(send(fd, f, PT_TCP_HEADER_SIZE + len, MSG_NOSIGNAL) ==
          (ssize_t)(PT_TCP_HEADER_SIZE + len), "said");
    pump();
}

/* The server has closed this link (what it sent first is read past). */
static int closed(int fd)
{
    char buf[256];
    ssize_t n;

    do {
        n = recv(fd, buf, sizeof(buf), MSG_DONTWAIT);
    } while (n > 0);
    return n == 0 || (errno != EAGAIN && errno != EWOULDBLOCK);
}

static int watched(void)
{
    struct pollfd fds[32];
    int timeout = 100;

    return PT_ServerWatch(fds, 32, &timeout);
}

static void start(void)
{
    free_ports();
    CHECK(PT_ServerOpen("lo") == PT_OK, "open");
    serve(&g_alpha, "alpha");
    serve(&g_beta, "beta");
}

static void stop(void)
{
    PT_Shutdown(g_alpha.pt);
    PT_Shutdown(g_beta.pt);
    g_alpha.pt = g_beta.pt = NULL;
    PT_ServerClose();
}

/* ---- the tests ---- */

/* qemu-user, which runs the PowerPC build, sets SO_BINDTODEVICE but answers
   "invalid argument" when asked for it. */
static int can_ask_interface(void)
{
    char name[IF_NAMESIZE] = "";
    socklen_t len = sizeof(name);
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    int can = setsockopt(fd, SOL_SOCKET, SO_BINDTODEVICE, "lo", 2) == 0 &&
              getsockopt(fd, SOL_SOCKET, SO_BINDTODEVICE, name, &len) == 0;

    if (!can) printf("  cannot ask a socket its interface: %s\n",
                     strerror(errno));
    close(fd);
    return can;
}

static int kept_to_lo(int fd)
{
    char name[IF_NAMESIZE] = "";
    socklen_t len = sizeof(name);

    return getsockopt(fd, SOL_SOCKET, SO_BINDTODEVICE, name, &len) == 0 &&
           strcmp(name, "lo") == 0;
}

static void test_open(void)
{
    struct sockaddr_in a = address("0.0.0.0", 0);
    int taken;

    free_ports();
    CHECK(PT_ServerClosed() != NULL, "closed before it is opened");
    CHECK(PT_ServerOpen(NULL) == PT_ERR_INVALID_ARG, "no name");
    CHECK(PT_ServerOpen("nosuch0") == PT_ERR_INVALID_ARG, "no such one");
    CHECK(PT_ServerOpen("sixteen-bytes-xy") == PT_ERR_INVALID_ARG, "too long");
    CHECK(PT_ServerOpen("sixteen-byte-xy") == PT_ERR_NO_NETWORK,
          "the longest there can be");
    CHECK(PT_ServerOpen("bare0") == PT_ERR_NO_NETWORK, "no address");

    a.sin_port = htons(PT_TCP_PORT);
    taken = socket(AF_INET, SOCK_STREAM, 0);
    CHECK(bind(taken, (struct sockaddr *)&a, sizeof(a)) == 0 &&
          listen(taken, 1) == 0, "another has the TCP port");
    CHECK(PT_ServerOpen("lo") == PT_ERR_PORT_TAKEN, "and it says so");
    CHECK(g.discovery == -1 && g.listener == -1 && g.messages == -1,
          "leaving nothing open");
    CHECK(PT_ServerClosed() && strstr(PT_ServerClosed(), "another PeerTalk"),
          "in words for a person");
    close(taken);

    CHECK(PT_ServerOpen("lo") == PT_OK, "the port is free again");
    if (can_ask_interface()) {
        CHECK(kept_to_lo(g.discovery) && kept_to_lo(g.listener) &&
              kept_to_lo(g.messages), "on this interface only");
    }
    CHECK(PT_ServerOpen("lo") == PT_ERR_ALREADY_RUNNING, "once is enough");
    CHECK(PT_ServerClosed() == NULL, "open");
    PT_ServerClose();
    CHECK(PT_ServerClosed() != NULL, "closed again");
}

static void test_eight_contexts(void)
{
    PT_Context *pt[PT_SERVER_CONTEXTS + 1];
    int i;

    free_ports();
    CHECK(PT_ServerOpen("lo") == PT_OK, "open");
    for (i = 0; i < PT_SERVER_CONTEXTS; i++) {
        CHECK(PT_Init(&pt[i], "server") == PT_OK, "one of eight");
    }
    CHECK(PT_Init(&pt[i], "server") == PT_ERR_NO_ROOM, "not a ninth");
    CHECK(!PT_IsClosing(pt[0]), "nothing is on its way out");
    PT_Shutdown(pt[3]);
    CHECK(PT_Init(&pt[3], "server") == PT_OK, "a place given up is had");
    for (i = 0; i < PT_SERVER_CONTEXTS; i++) PT_Shutdown(pt[i]);
    PT_ServerClose();
}

static void test_each_its_own(void)
{
    static const unsigned char fast[] = {0, 2, FAST_T, 'f', '!'};
    int link, udp;

    start();
    announce("127.0.0.2", "alpha");
    CHECK(PT_GetPeerCount(g_alpha.pt) == 1, "its program knows it");
    CHECK(PT_GetPeerCount(g_beta.pt) == 0, "the other does not");
    CHECK(strcmp(g_beta.other, "alpha") == 0, "and is told what it runs");
    CHECK(strcmp(PT_GetLocalAddress(g_alpha.pt), "127.0.0.1") == 0,
          "we are the interface's address");

    link = dial("127.0.0.2");
    say(link, "hello");
    CHECK(g_alpha.messages == 1 && !strcmp(g_alpha.last, "hello"), "a link");
    udp = machine_socket("127.0.0.2", SOCK_DGRAM, 0);
    send_to(udp, PT_UDP_MSG_PORT, fast, sizeof(fast));
    pump();
    CHECK(g_alpha.messages == 2 && !strcmp(g_alpha.last, "f!"), "a datagram");
    CHECK(g_beta.messages == 0, "nothing for the other program");

    PT_Shutdown(g_alpha.pt);
    g_alpha.pt = NULL;
    CHECK(closed(link), "its links go with it");
    close(link);
    close(udp);
    stop();
}

static void test_strangers(void)
{
    static const unsigned char fast[] = {0, 2, FAST_T, 'f', '!'};
    int link, udp;

    start();
    link = dial("127.0.0.3");               /* nobody's */
    udp = machine_socket("127.0.0.3", SOCK_DGRAM, 0);
    send_to(udp, PT_UDP_MSG_PORT, fast, sizeof(fast));
    pump();
    CHECK(closed(link), "a caller nobody knows is closed");
    CHECK(g_alpha.messages == 0 && g_beta.messages == 0, "and not heard");
    close(link);
    close(udp);
    stop();
}

static void test_announces_to_each(void)
{
    unsigned char got[PT_DISCOVERY_MAX];
    ssize_t n;
    int mac;

    start();
    mac = machine_socket("127.0.0.2", SOCK_DGRAM, PT_DISCOVERY_PORT);
    announce("127.0.0.2", "alpha");
    CHECK(PT_StartDiscovery(g_alpha.pt) == PT_OK, "announce now");
    pump();
    n = recv(mac, got, sizeof(got), MSG_DONTWAIT);
    CHECK(n > PT_DISCOVERY_HEADER &&
          memmem(got, (size_t)n, "alpha", 5) != NULL,
          "to the machine itself, under the program's name");
    close(mac);
    stop();
}

static void test_mute(void)
{
    int link, with_link;

    start();
    announce("127.0.0.2", "alpha");
    link = dial("127.0.0.2");
    say(link, "one");
    with_link = watched();
    CHECK(with_link == 4, "three ports and a link");

    PT_ServerMute(g_alpha.pt, PT_GetPeer(g_alpha.pt, 0), 1);
    say(link, "two");
    CHECK(g_alpha.messages == 1, "a muted machine is not read");
    CHECK(watched() == 3, "nor watched");
    PT_ServerMute(g_alpha.pt, NULL, 1);
    PT_ServerMute(g_alpha.pt, NULL, 0);
    pump();
    CHECK(g_alpha.messages == 1, "unmuting the context leaves it muted");
    PT_ServerMute(g_alpha.pt, PT_GetPeer(g_alpha.pt, 0), 0);
    pump();
    CHECK(g_alpha.messages == 2 && !strcmp(g_alpha.last, "two"),
          "nothing was lost");

    PT_ServerMute(g_alpha.pt, NULL, 1);
    CHECK(watched() == 3, "a muted context does not wake the loop");
    PT_ServerMute(g_alpha.pt, NULL, 0);
    PT_ServerMute(NULL, NULL, 1);
    CHECK(watched() == 4, "NULL is no context");
    close(link);
    stop();
}

/* A mute ends with the link it was for: the next link, and the next machine
   in the slot, are heard.  A machine muted on its own is silent to us, and
   dropped as any silent one. */
static void test_mute_ends(void)
{
    int link;

    start();
    announce("127.0.0.2", "alpha");
    PT_ServerMute(g_alpha.pt, PT_GetPeer(g_alpha.pt, 0), 1);   /* no link */
    link = dial("127.0.0.2");
    say(link, "one");
    CHECK(g_alpha.messages == 1, "no link to mute yet: nothing is muted");

    PT_ServerMute(g_alpha.pt, PT_GetPeer(g_alpha.pt, 0), 1);
    g_now += PT_TCP_TIMEOUT + 1;
    pump();
    CHECK(PT_GetPeerState(PT_GetPeer(g_alpha.pt, 0)) != PT_PEER_CONNECTED,
          "muted on its own, it is dropped");
    close(link);
    link = dial("127.0.0.2");
    say(link, "two");
    CHECK(g_alpha.messages == 2, "the mute ended with the link");

    PT_ServerMute(g_alpha.pt, PT_GetPeer(g_alpha.pt, 0), 1);
    g_now += PT_TCP_TIMEOUT + 1;
    pump();
    g_now += PT_DISCOVERY_TIMEOUT + 1;
    pump();
    CHECK(PT_GetPeerCount(g_alpha.pt) == 0, "and the machine is lost");
    close(link);
    announce("127.0.0.3", "alpha");
    link = dial("127.0.0.3");
    say(link, "three");
    CHECK(g_alpha.messages == 3, "another in its slot is heard");

    PT_ServerMute(g_alpha.pt, PT_GetPeer(g_alpha.pt, 0), 1);
    close(link);
    PT_Shutdown(g_alpha.pt);
    serve(&g_alpha, "alpha");           /* a new context in the old place */
    g_now++;
    announce("127.0.0.2", "alpha");
    link = dial("127.0.0.2");
    say(link, "four");
    CHECK(g_alpha.messages == 1, "nor does a new context inherit it");
    close(link);
    stop();
}

static void test_watch(void)
{
    struct pollfd fds[8];
    int link, timeout = 100;
    PT_Context_Internal *in;

    start();
    announce("127.0.0.2", "alpha");
    link = dial("127.0.0.2");
    say(link, "x");
    CHECK(PT_ServerWatch(fds, 3, &timeout) == 3, "no more than it may");
    CHECK(PT_ServerWatch(fds, 8, &timeout) == 4 && timeout == 100 &&
          fds[3].events == POLLIN, "read what comes");
    in = (PT_Context_Internal *)g_alpha.pt;
    CHECK(fds[0].fd == g.discovery && fds[1].fd == g.listener &&
          fds[2].fd == g.messages && fds[3].fd ==
          in->peers[0].platform_peer.tcp_fd, "the sockets themselves");
    CHECK(fds[0].events == POLLIN && fds[1].events == POLLIN &&
          fds[2].events == POLLIN, "for reading");
    in->peers[0].txq_len = 1;
    (void)PT_ServerWatch(fds, 8, &timeout);
    CHECK(timeout == 5, "something waits to be written");
    timeout = 2;
    (void)PT_ServerWatch(fds, 8, &timeout);
    CHECK(timeout == 2, "never longer than asked");
    in->peers[0].txq_len = 0;
    close(link);
    stop();
}

/* Make alpha's link quiet for long enough that a new one replaces it. */
static void long_quiet(void)
{
    PT_Context_Internal *in = (PT_Context_Internal *)g_alpha.pt;

    in->peers[0].last_tcp_activity = in->current_time - 100;
}

/* The machine dials again while its old link is quiet: is the call taken? */
static int replaces(int *old)
{
    int again;
    int yes;

    long_quiet();
    again = dial("127.0.0.2");
    PT_ServerReceive();
    yes = !closed(again);
    if (yes) {
        CHECK(closed(*old), "and the old one goes");
        close(*old);
        *old = again;
    } else {
        close(again);
    }
    pump();
    return yes;
}

/* send() returns before all it was given has arrived, on a busy machine. */
static void arrived(int more_than)
{
    const PT_Context_Internal *in = (const PT_Context_Internal *)g_alpha.pt;
    int waiting = 0;
    int i;

    for (i = 0; i < 400; i++) {
        if (ioctl(in->peers[0].platform_peer.tcp_fd, FIONREAD, &waiting) == 0
            && waiting > more_than) return;
        pause_ms(5);
    }
}

/* A machine that reconnects while its old link has more to read than one
   read takes, or is not being read, is closed: it calls again. */
static void test_old_link_first(void)
{
    static unsigned char bulk[2 * PT_DEFAULT_TCP_RECV];
    size_t at;
    int old;

    for (at = 0; at + 32 <= sizeof(bulk); at += 32) {
        bulk[at + 1] = 32 - PT_TCP_HEADER_SIZE;
        bulk[at + 2] = RELIABLE_T;
    }
    start();
    announce("127.0.0.2", "alpha");
    old = dial("127.0.0.2");
    say(old, "x");
    PT_ServerMute(g_alpha.pt, PT_GetPeer(g_alpha.pt, 0), 1);
    CHECK(!replaces(&old), "muted: the old one stays");
    PT_ServerMute(g_alpha.pt, PT_GetPeer(g_alpha.pt, 0), 0);
    PT_ServerMute(g_alpha.pt, NULL, 1);
    CHECK(!replaces(&old), "nor while the context is paused");
    PT_ServerMute(g_alpha.pt, NULL, 0);
    g_now++;
    CHECK(send(old, bulk, sizeof(bulk) / 32 * 32, MSG_NOSIGNAL) ==
          (ssize_t)(sizeof(bulk) / 32 * 32), "much waiting");
    arrived(PT_DEFAULT_TCP_RECV);
    CHECK(!replaces(&old), "the old one is read out first");
    CHECK(replaces(&old), "with nothing waiting, the new one is taken");
    g_now++;
    CHECK(send(old, bulk, PT_DEFAULT_TCP_RECV, MSG_NOSIGNAL) ==
          PT_DEFAULT_TCP_RECV, "what one read takes");
    arrived(PT_DEFAULT_TCP_RECV - 1);
    CHECK(replaces(&old), "is read before the new one is taken");
    close(old);
    stop();
}

/* A call from the machine that hangs up again: was it taken? */
static int taken(const char *ip)
{
    int fd = dial(ip);
    int kept;

    pump();
    kept = !closed(fd);
    close(fd);
    pump();
    return kept;
}

static void test_calls_a_second(void)
{
    int i, kept = 0;

    start();
    announce("127.0.0.2", "alpha");
    g_now++;                        /* a second nobody has called in */
    for (i = 0; i < PT_SERVER_CALLS; i++) kept += taken("127.0.0.2");
    CHECK(kept == PT_SERVER_CALLS, "so many are taken");
    CHECK(!taken("127.0.0.2"), "one more is not");
    g_now++;
    CHECK(taken("127.0.0.2"), "the next second he may call again");
    stop();
}

static void test_interface_made_anew(void)
{
    int link;

    start();
    g_now++;
    g_interface_gone = 1;
    PT_ServerReceive();
    CHECK(PT_ServerClosed() && strstr(PT_ServerClosed(), "is gone"), "gone");
    CHECK(watched() == 3, "with no ports to watch");
    g_interface_gone = 0;
    g_now++;
    PT_ServerReceive();
    CHECK(PT_ServerClosed() == NULL, "back");
    announce("127.0.0.2", "alpha");
    link = dial("127.0.0.2");
    say(link, "again");
    CHECK(g_alpha.messages == 1, "and heard");
    close(link);
    stop();
}

/* ---- when something fails ---- */

/* The port of `kind` is another's: PT_ServerOpen says which, and no socket
   and no list of interfaces is left behind. */
static void test_open_fails(void)
{
    int files;

    free_ports();
    files = open_files();
    g_log[0] = '\0';
    g_refuse_listen = 1;
    CHECK(PT_ServerOpen("lo") == PT_ERR_PORT_TAKEN, "listen() says taken");
    g_refuse_listen = 0;
    CHECK(open_files() == files, "no socket left");
    CHECK(PT_ServerClosed() && strstr(PT_ServerClosed(), "TCP port"),
          "the TCP one");
    CHECK(logged("Cannot open TCP port") == 1, "and logged");

    g_refuse_interface = 1;
    CHECK(PT_ServerOpen("lo") == PT_ERR_INIT, "another cause");
    g_refuse_interface = 0;
    CHECK(open_files() == files, "no socket left");
    CHECK(PT_ServerClosed() && strstr(PT_ServerClosed(), "UDP port") &&
          strstr(PT_ServerClosed(), "check the interface name"),
          "with another advice");
    PT_ServerClose();
    CHECK(PT_ServerClosed() && strstr(PT_ServerClosed(), "the log says why"),
          "closing forgets the failure");
    CHECK(g_lists_held == 0, "every list given back");
}

/* A made-up list of interfaces: what is offered for a wrong name. */
static void test_names_offered(void)
{
    static struct sockaddr_in v4;
    static struct sockaddr v6;
    static struct ifaddrs a[40];
    static char name[40][IF_NAMESIZE];
    const char *at;
    int i;

    v4.sin_family = AF_INET;
    v6.sa_family = AF_INET6;
    for (i = 0; i < 40; i++) {
        (void)snprintf(name[i], IF_NAMESIZE, "interface-%02d", i);
        a[i].ifa_name = name[i];
        a[i].ifa_addr = (struct sockaddr *)&v4;
        a[i].ifa_next = i < 39 ? &a[i + 1] : NULL;
    }
    a[0].ifa_addr = NULL;           /* none of these three can be named */
    a[1].ifa_addr = &v6;
    a[2].ifa_flags = IFF_LOOPBACK;
    a[4].ifa_next = NULL;

    g_list = a;
    g_log[0] = '\0';
    CHECK(PT_ServerOpen("nosuch0") == PT_ERR_INVALID_ARG, "no such one");
    CHECK(logged("with an address: interface-03 interface-04\n") == 1,
          "those with an IPv4 address");

    a[4].ifa_next = &a[5];          /* more than the room for them */
    g_log[0] = '\0';
    CHECK(PT_ServerOpen("nosuch0") == PT_ERR_INVALID_ARG, "no such one");
    at = strstr(g_log, "with an address:");
    CHECK(at && strcspn(at, "\n") == strlen("with an address:") + 159,
          "as many as fit");

    g_no_list = 1;
    g_log[0] = '\0';
    CHECK(PT_ServerOpen("nosuch0") == PT_ERR_INVALID_ARG, "no list");
    CHECK(logged("with an address: none\n") == 1, "then none are named");
    CHECK(PT_ServerOpen("lo") == PT_ERR_NO_NETWORK, "nor is there an address");
    g_no_list = 0;
    g_list = NULL;
    CHECK(g_lists_held == 0, "every list given back");
}

/* The interface comes back while another program holds a port: tried every
   second, said once, and said again if it happens again. */
static void test_retries(void)
{
    int turn;

    free_ports();
    g_log[0] = '\0';
    CHECK(PT_ServerOpen("lo") == PT_OK, "open");
    CHECK(logged("Listening on lo (127.0.0.1)") == 1, "and says where");
    g_now++;
    PT_ServerReceive();             /* looked: not again this second */
    g_interface_gone = 1;
    PT_ServerReceive();
    CHECK(PT_ServerClosed() == NULL, "looked at once a second");

    for (turn = 0; turn < 2; turn++) {
        g_interface_gone = 1;
        g_now++;
        PT_ServerReceive();
        g_now++;
        PT_ServerReceive();
        CHECK(logged("is gone") == turn + 1, "gone, said once");
        g_interface_gone = 0;
        g_refuse_listen = 1;
        g_now++;
        PT_ServerReceive();
        g_now++;
        PT_ServerReceive();
        CHECK(logged("Cannot open TCP port") == turn + 1, "failing, said once");
        CHECK(logged("is back") == turn, "not back yet");
        g_refuse_listen = 0;
        g_now++;
        PT_ServerReceive();
        CHECK(PT_ServerClosed() == NULL, "tried again");
        CHECK(logged("is back") == turn + 1, "back");
    }
    PT_ServerClose();
}

/* ---- what is sent ---- */

static void test_sends(void)
{
    PT_Context_Internal *in;
    unsigned char got[PT_DISCOVERY_MAX];
    int mac, link;

    start();
    mac = machine_socket("127.0.0.2", SOCK_DGRAM, PT_UDP_MSG_PORT);
    announce("127.0.0.2", "alpha");
    announce("127.0.0.3", "alpha");
    in = (PT_Context_Internal *)g_alpha.pt;
    CHECK(PT_Send(g_alpha.pt, PT_GetPeer(g_alpha.pt, 0), FAST_T, "f!", 2) ==
          PT_ERR_NOT_CONNECTED, "no link");
    link = dial("127.0.0.2");
    say(link, "x");
    CHECK(PT_Send(g_alpha.pt, PT_GetPeer(g_alpha.pt, 0), FAST_T, "f!", 2) ==
          PT_OK, "a datagram goes");
    pause_ms(10);
    CHECK(recv(mac, got, sizeof(got), MSG_DONTWAIT) > 2, "and arrives");

    g_unreachable = inet_addr("127.0.0.2");
    CHECK(PT_Send(g_alpha.pt, PT_GetPeer(g_alpha.pt, 0), FAST_T, "f!", 2) ==
          PT_ERR_SEND_FAILED, "or is said not to have gone");
    CHECK(server_ops.udp_broadcast(in, PT_DISCOVERY_PORT, "x", 1) ==
          PT_ERR_SEND_FAILED, "one of two not reached");
    g_unreachable = 0;

    in->local_ip = 0;
    in->own_mask[0] = 0;
    CHECK(server_ops.udp_broadcast(in, PT_DISCOVERY_PORT, "x", 1) == PT_OK,
          "both reached");
    CHECK(in->local_ip == inet_addr("127.0.0.1") &&
          in->own_mask[0] == inet_addr("255.0.0.0"),
          "the address is looked at again");
    close(link);
    close(mac);
    stop();
}

/* What PT_Send called PT_OK arrives after PT_Disconnect, then the goodbye,
   though the machine was not reading when the link was closed. */
static void test_disconnect_delivers(void)
{
    static const unsigned char bye[4] = {0, 0, PT_MSG_TYPE_GOODBYE, 0};
    static char block[1024];
    unsigned char buf[4096], tail[4] = {0};
    long sent = 0, got = 0, turns;
    ssize_t n = -1;
    int link;
    PT_Peer *peer;

    start();
    announce("127.0.0.2", "alpha");
    link = dial("127.0.0.2");
    say(link, "x");
    peer = PT_GetPeer(g_alpha.pt, 0);
    while (sent < 100000L &&
           PT_Send(g_alpha.pt, peer, RELIABLE_T, block, sizeof(block)) ==
           PT_OK) {
        sent++;
    }
    CHECK(sent > 0 && sent < 100000L, "sent until no more is taken");
    PT_Disconnect(g_alpha.pt, peer);
    CHECK(PT_IsClosing(g_alpha.pt) && !PT_IsClosing(g_beta.pt),
          "that context's link is closing");
    for (turns = 0; turns < 200000L && n != 0; turns++) {
        PT_ServerReceive();
        PT_Poll(g_alpha.pt);
        n = recv(link, buf, sizeof(buf), MSG_DONTWAIT);
        if (n > 0) {
            got += (long)n;
            if (n >= 4) {
                memcpy(tail, buf + n - 4, 4);
            } else {
                memmove(tail, tail + n, (size_t)(4 - n));
                memcpy(tail + 4 - n, buf, (size_t)n);
            }
        } else if (n < 0) {
            if (errno != EAGAIN && errno != EWOULDBLOCK) break;
            pause_ms(1);
        }
    }
    CHECK(n == 0, "closed in order");
    CHECK(got == sent * (long)(sizeof(block) + 4) + 4 &&
          memcmp(tail, bye, 4) == 0, "every message, then the goodbye");
    close(link);
    pump();
    CHECK(!PT_IsClosing(g_alpha.pt), "done");
    stop();
}

/* ---- what is read at once ---- */

static int left_on(int fd)
{
    char buf[2048];
    int n = 0;

    while (recv(fd, buf, sizeof(buf), MSG_DONTWAIT) >= 0) n++;
    return n;
}

/* One round takes DRAIN_MAX datagrams of a socket, no more, and an empty one
   does not end it. */
static void test_rounds(void)
{
    static const unsigned char fast[] = {0, 2, FAST_T, 'f', '!'};
    int udp, i, port, link;

    start();
    announce("127.0.0.2", "alpha");
    link = dial("127.0.0.2");
    say(link, "x");
    udp = machine_socket("127.0.0.2", SOCK_DGRAM, 0);
    for (port = 0; port < 2; port++) {
        unsigned short to = port ? PT_UDP_MSG_PORT : PT_DISCOVERY_PORT;
        int ours = port ? g.messages : g.discovery;

        for (i = 0; i < DRAIN_MAX + 6; i++) {
            send_to(udp, to, fast, i == 1 ? 0 : sizeof(fast));
        }
        pause_ms(20);
        g_alpha.messages = 0;
        PT_ServerReceive();
        if (port) {
            CHECK(g_alpha.messages == DRAIN_MAX - 1, "so many a round");
            pump();
            CHECK(g_alpha.messages == DRAIN_MAX + 5, "all but the empty one");
        } else {
            CHECK(left_on(ours) == 6, "so many a round");
        }
    }
    for (i = 0; i < DRAIN_MAX + 6; i++) {
        send_to(udp, PT_UDP_MSG_PORT, fast, sizeof(fast));
    }
    pause_ms(20);
    PT_ServerReceive();
    CHECK(left_on(g.messages) == 6, "so many a round");
    close(link);
    close(udp);
    stop();
}

/* ---- PT_Shutdown from a callback ---- */

static int g_watched_after;     /* what is watched when PT_Shutdown returns */

static void shut_alpha(void)
{
    PT_Shutdown(g_alpha.pt);
    g_watched_after = watched();
    g_alpha.pt = NULL;
}

static void shut_on_connected(PT_Peer *peer, void *user)
{
    (void)peer;
    (void)user;
    shut_alpha();
}

static void shut_on_message(PT_Peer *peer, unsigned char type,
                            const void *data, size_t len, void *user)
{
    (void)peer;
    (void)type;
    (void)data;
    (void)len;
    (void)user;
    shut_alpha();
}

/* A callback that PT_ServerReceive runs may call PT_Shutdown: the context
   lasts until what was read has been handled. */
static void test_shutdown_while_received(void)
{
    static const unsigned char fast[] = {0, 2, FAST_T, 'f', '!'};
    int link, udp;

    start();
    announce("127.0.0.2", "alpha");
    PT_OnConnected(g_alpha.pt, shut_on_connected, NULL);
    g_watched_after = 0;
    link = dial("127.0.0.2");
    pump();
    CHECK(g_watched_after == 4 && !g_alpha.pt, "linked: the link is there yet");
    CHECK(watched() == 3 && closed(link), "and goes then");
    close(link);
    stop();

    start();
    announce("127.0.0.2", "alpha");
    link = dial("127.0.0.2");
    say(link, "x");
    PT_OnMessage(g_alpha.pt, FAST_T, shut_on_message, NULL);
    g_watched_after = 0;
    udp = machine_socket("127.0.0.2", SOCK_DGRAM, 0);
    send_to(udp, PT_UDP_MSG_PORT, fast, sizeof(fast));
    pump();
    CHECK(g_watched_after == 4 && !g_alpha.pt, "a datagram: the same");
    CHECK(watched() == 3, "and then it is gone");
    close(link);
    close(udp);
    stop();
}

/* PT_Shutdown from a callback of PT_Poll ends a round of reading half way.
   The next context, which malloc may put where the old one was, must begin a
   round of its own: its first PT_Poll reads what is there. */
static void test_round_ends_with_its_context(void)
{
    static const unsigned char f[] = {0, 1, RELIABLE_T, 0, 'x'};
    static PT_Context_Internal said;
    int taken[8];
    int link, udp, i;

    free_ports();
    CHECK(PT_ServerOpen("lo") == PT_OK, "open");
    serve(&g_alpha, "alpha");
    announce("127.0.0.2", "alpha");
    link = dial("127.0.0.2");
    say(link, "hello");
    PT_OnMessage(g_alpha.pt, RELIABLE_T, shut_on_message, NULL);
    CHECK(send(link, f, sizeof(f), MSG_NOSIGNAL) == (ssize_t)sizeof(f), "said");
    pause_ms(20);
    PT_Poll(g_alpha.pt);
    CHECK(!g_alpha.pt, "shut down in the middle of the round");
    close(link);

    /* the new link gets a descriptor the old round has never seen */
    for (i = 0; i < 8; i++) taken[i] = dup(1);

    serve(&g_alpha, "alpha");
    memset(&said, 0, sizeof(said));
    strcpy(said.name, "mac");
    strcpy(said.app_id, "alpha");
    pt_discovery_build_packet(&said);
    udp = machine_socket("127.0.0.2", SOCK_DGRAM, 0);
    send_to(udp, PT_DISCOVERY_PORT, said.discovery_pkt,
            said.discovery_pkt_len);
    close(udp);
    pause_ms(20);
    PT_ServerReceive();             /* no PT_Poll yet */
    link = dial("127.0.0.2");
    pause_ms(20);
    PT_ServerReceive();
    CHECK(send(link, f, sizeof(f), MSG_NOSIGNAL) == (ssize_t)sizeof(f), "said");
    pause_ms(20);
    PT_Poll(g_alpha.pt);
    CHECK(g_alpha.messages == 1, "read by the first PT_Poll");

    for (i = 0; i < 8; i++) close(taken[i]);
    close(link);
    PT_Shutdown(g_alpha.pt);
    g_alpha.pt = NULL;
    PT_ServerClose();
}

/* ---- descriptor 0 ---- */

/* A server started with its standard input closed has sockets and links
   numbered 0.  They are as good as any. */
static void test_descriptor_zero(void)
{
    struct pollfd fds[8];
    int saved = dup(0);
    int link, again, timeout = 100;
    PT_Context_Internal *in;

    close(0);
    free_ports();
    CHECK(PT_ServerOpen("lo") == PT_OK, "open");
    CHECK(g.discovery == 0 && PT_ServerClosed() == NULL, "the first is 0");
    serve(&g_alpha, "alpha");
    announce("127.0.0.2", "alpha");
    CHECK(PT_GetPeerCount(g_alpha.pt) == 1, "and is read");
    PT_Shutdown(g_alpha.pt);
    PT_ServerClose();
    CHECK(dup2(saved, 0) == 0, "standard input back");

    start();
    announce("127.0.0.2", "alpha");
    close(0);
    link = dup(saved);              /* takes 0 */
    again = machine_socket("127.0.0.2", SOCK_STREAM, 0);
    CHECK(link == 0 && again > 0, "the caller is not 0");
    close(link);
    {
        struct sockaddr_in a = address("127.0.0.1", PT_TCP_PORT);

        CHECK(connect(again, (struct sockaddr *)&a, sizeof(a)) == 0, "dialled");
    }
    pump();
    in = (PT_Context_Internal *)g_alpha.pt;
    CHECK(in->peers[0].platform_peer.tcp_fd == 0, "the link is 0");
    CHECK(fcntl(0, F_GETFD) & FD_CLOEXEC, "closed on exec");
    CHECK(PT_ServerWatch(fds, 8, &timeout) == 4 && fds[3].fd == 0, "watched");
    PT_ServerMute(g_alpha.pt, PT_GetPeer(g_alpha.pt, 0), 1);
    say(again, "muted");
    CHECK(g_alpha.messages == 0, "muted");
    CHECK(old_link_first(in, inet_addr("127.0.0.2")), "and stays");
    PT_ServerMute(g_alpha.pt, PT_GetPeer(g_alpha.pt, 0), 0);
    pump();
    CHECK(g_alpha.messages == 1, "heard");
    PT_Disconnect(g_alpha.pt, PT_GetPeer(g_alpha.pt, 0));
    pump();
    CHECK(closed(again), "and disconnected");
    close(again);
    stop();
    CHECK(dup2(saved, 0) == 0, "standard input back");
    close(saved);
}

/* A link dropped while a round is read takes its number out of the round: the
   next socket to be given it is not read by what was seen of the old one. */
static void reused_number(int dialling)
{
    PT_Context_Internal *in;
    PT_Peer_Internal *a, *b;
    PT_Event ev;
    int one[2], two[2], fd;

    start();
    in = (PT_Context_Internal *)g_alpha.pt;
    a = &in->peers[0];
    b = &in->peers[1];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, one) == 0 &&
          socketpair(AF_UNIX, SOCK_STREAM, 0, two) == 0, "two links");
    CHECK(write(one[1], "x", 1) == 1 && write(two[1], "x", 1) == 1, "data");
    a->in_use = b->in_use = 1;
    a->state = PT_PEER_CONNECTED;
    b->state = dialling ? PT_PEER_DISCOVERED : PT_PEER_CONNECTED;
    b->dial = dialling ? PT_DIAL_PENDING : PT_DIAL_IDLE;
    a->platform_peer.tcp_fd = one[0];
    b->platform_peer.tcp_fd = two[0];
    CHECK(in->platform_ops->next_event(in, &ev) && ev.peer == a,
          "the other link's event first");
    fd = two[0];
    b->tx_failed = !dialling;   /* dropped at once, not closed in the background */
    in->platform_ops->tcp_disconnect(in, b);
    b->platform_peer.tcp_fd = socket(AF_INET, SOCK_STREAM, 0);
    CHECK(b->platform_peer.tcp_fd == fd, "number given again");
    CHECK(!in->platform_ops->next_event(in, &ev),
          "nothing known yet of the new socket");
    close(b->platform_peer.tcp_fd);
    close(one[0]);
    close(one[1]);
    close(two[1]);
    a->platform_peer.tcp_fd = b->platform_peer.tcp_fd = -1;
    a->in_use = b->in_use = 0;
    stop();
}

static void test_reused_number(void)
{
    reused_number(0);
    reused_number(1);
}

/* ---- the callers counted ---- */

static unsigned long caller(int n)
{
    return inet_addr("10.0.0.0") + htonl((unsigned long)n);
}

/* CALLERS addresses are counted apart; a new one takes the place of the one
   that has been silent longest. */
static void test_callers_apart(void)
{
    int i, k, over = 0;

    g_now++;
    for (k = 0; k < PT_SERVER_CALLS; k++) {
        for (i = 1; i <= CALLERS; i++) over += called_too_often(caller(i));
    }
    CHECK(over == 0, "so many each");
    for (i = 1; i <= CALLERS; i++) over += called_too_often(caller(i));
    CHECK(over == CALLERS, "and not one more, whoever asks");

    g_now++;
    for (i = 1; i < CALLERS; i++) (void)called_too_often(caller(i));
    g_now++;
    /* all but the last were heard a second after it */
    for (i = 1; i < CALLERS; i++) (void)called_too_often(caller(i));
    (void)called_too_often(caller(CALLERS + 1));
    for (i = 1, over = 0; i < CALLERS; i++) {
        for (k = 1; k < PT_SERVER_CALLS; k++) {
            over += called_too_often(caller(i));
        }
        CHECK(over == 0, "its count is kept");
        over += called_too_often(caller(i)) ? 0 : 1;
    }
    CHECK(over == 0, "and full");
}

/* A link with more queued than the machine takes is not a new link, and is
   read all the same. */
static void test_connected_once(void)
{
    static char bulk[4000];
    PT_Context_Internal *in;
    int link, i;

    start();
    announce("127.0.0.2", "alpha");
    link = dial("127.0.0.2");
    say(link, "x");
    CHECK(g_alpha.connected == 1, "connected");
    in = (PT_Context_Internal *)g_alpha.pt;
    for (i = 0; i < 2000 && in->peers[0].txq_len == 0; i++) {
        TAKEN(PT_Send(g_alpha.pt, PT_GetPeer(g_alpha.pt, 0), RELIABLE_T, bulk,
                         sizeof(bulk)));
    }
    CHECK(in->peers[0].txq_len > 0, "some waits");
    while (recv(link, bulk, sizeof(bulk), MSG_DONTWAIT) > 0) { }
    pause_ms(20);                   /* room to write again */
    g_alpha.messages = 0;
    {
        static const unsigned char y[] = {0, 1, RELIABLE_T, 0, 'y'};

        CHECK(send(link, y, sizeof(y), MSG_NOSIGNAL) == (ssize_t)sizeof(y),
              "said");
    }
    pause_ms(20);
    CHECK(in->peers[0].txq_len > 0, "some still waits");
    PT_Poll(g_alpha.pt);
    CHECK(g_alpha.messages == 1, "read in the same round");
    pump();
    CHECK(g_alpha.connected == 1, "told once");
    close(link);
    stop();
}

/* A machine is forgotten when it stops announcing, even one heard before the
   program's first PT_Poll; and what it last said is not heard again. */
static void test_silent_machine(void)
{
    int i;

    start();
    announce("127.0.0.2", "alpha");
    CHECK(PT_GetPeerCount(g_alpha.pt) == 1, "known");
    for (i = 0; i < 60; i++) {
        g_now++;
        pump();
    }
    CHECK(PT_GetPeerCount(g_alpha.pt) == 0, "forgotten");
    stop();
}

/* ---- PT_Shutdown from a callback ---- */

static void shut_heard(PT_Peer *peer, unsigned char type, const void *data,
                       size_t len, void *user)
{
    Program *p = (Program *)user;

    (void)peer;
    (void)type;
    (void)data;
    (void)len;
    PT_Shutdown(p->pt);
    p->pt = NULL;
}

static void shut_gone(PT_Peer *peer, PT_DisconnectReason why, void *user)
{
    Program *p = (Program *)user;

    (void)peer;
    (void)why;
    PT_Shutdown(p->pt);
    p->pt = NULL;
}

/* What PT_ServerReceive reads reaches the app outside PT_Poll: a callback
   there may end the context while more is still being done with it. */
static void test_shutdown_in_receive(void)
{
    static const unsigned char fast[] = {0, 2, FAST_T, 'f', '!'};
    static PT_Context_Internal said;
    int leave, udp, link;

    for (leave = 0; leave < 2; leave++) {
        start();
        announce("127.0.0.2", "alpha");
        link = dial("127.0.0.2");
        say(link, "x");
        udp = machine_socket("127.0.0.2", SOCK_DGRAM, 0);
        if (leave) {
            PT_OnDisconnected(g_alpha.pt, shut_gone, &g_alpha);
            memset(&said, 0, sizeof(said));
            strcpy(said.name, "mac");
            strcpy(said.app_id, "alpha");
            pt_discovery_build_packet(&said);
            said.discovery_pkt[5] = PT_DISCOVERY_FLAG_LEAVE;
            send_to(udp, PT_DISCOVERY_PORT, said.discovery_pkt,
                    said.discovery_pkt_len);
        } else {
            PT_OnMessage(g_alpha.pt, FAST_T, shut_heard, &g_alpha);
            send_to(udp, PT_UDP_MSG_PORT, fast, sizeof(fast));
            send_to(udp, PT_UDP_MSG_PORT, fast, sizeof(fast));
        }
        pause_ms(20);
        pump();
        CHECK(g_alpha.pt == NULL, "shut down from the callback");
        CHECK(closed(link), "and its link with it");
        close(udp);
        close(link);
        stop();
    }
}

/* A poll cut short leaves nothing of its round for the next context. */
static void test_round_cut_short(void)
{
    static const unsigned char frame[] = {0, 1, RELIABLE_T, 0, 'y'};
    unsigned char f[PT_TCP_HEADER_SIZE + 1];
    int a, b;

    start();
    announce("127.0.0.2", "alpha");
    announce("127.0.0.3", "beta");
    a = dial("127.0.0.2");
    say(a, "x");
    b = dial("127.0.0.3");
    say(b, "x");
    PT_OnMessage(g_alpha.pt, RELIABLE_T, shut_heard, &g_alpha);
    memset(f, 0, sizeof(f));
    memcpy(f, frame, 3);
    f[PT_TCP_HEADER_SIZE] = 'y';
    CHECK(send(a, f, sizeof(f), MSG_NOSIGNAL) == (ssize_t)sizeof(f), "said");
    CHECK(send(b, f, sizeof(f), MSG_NOSIGNAL) == (ssize_t)sizeof(f), "said");
    pause_ms(20);
    PT_ServerReceive();
    PT_Poll(g_alpha.pt);
    CHECK(g_alpha.pt == NULL, "alpha stopped in its poll");
    g_beta.messages = 0;
    PT_Poll(g_beta.pt);
    CHECK(g_beta.messages == 1, "beta's next poll reads its own link");
    close(a);
    close(b);
    stop();
}

int main(void)
{
    static void (*const tests[])(void) = {
        test_open, test_eight_contexts, test_each_its_own, test_strangers,
        test_announces_to_each, test_mute, test_mute_ends, test_watch,
        test_old_link_first,
        test_calls_a_second, test_interface_made_anew, test_open_fails,
        test_names_offered, test_retries, test_sends, test_rounds,
        test_descriptor_zero, test_callers_apart, test_connected_once,
        test_silent_machine, test_shutdown_in_receive, test_round_cut_short,
        test_shutdown_while_received, test_round_ends_with_its_context,
        test_reused_number, test_disconnect_delivers
    };
    size_t i;

    setvbuf(stdout, NULL, _IONBF, 0);
    (void)clog_init("test_server", CLOG_LVL_INFO);
    clog_set_network_sink(keep_log, NULL);
    for (i = 0; i < sizeof(tests) / sizeof(tests[0]); i++) tests[i]();
    printf("test_server: %d checks, %d failed\n", g_checks, g_failures);
    return g_failures != 0;
}
