/*
 * test_server.c -- peertalk_server.h over real sockets on the loopback
 * interface.  The machines it serves are raw sockets at 127.0.0.2 and on.
 *
 * It includes pt_server.c with if_nametoindex renamed, so that the interface
 * can be taken away and another invented.
 */

#define _DEFAULT_SOURCE 1
#define _GNU_SOURCE 1

#include <net/if.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static unsigned t_if_nametoindex(const char *name);
#define if_nametoindex t_if_nametoindex
#include "../src/platform/posix/pt_server.c"
#undef if_nametoindex

#include <time.h>

#include "check.h"


#define RELIABLE_T 5
#define FAST_T     6

static int g_interface_gone;

static unsigned t_if_nametoindex(const char *name)
{
    if (strcmp(name, "bare0") == 0) return 99;  /* there, with no address */
    return g_interface_gone ? 0 : if_nametoindex(name);
}

/* ---- what the contexts hear ---- */

typedef struct {
    PT_Context *pt;
    int messages;
    char last[64];
    char other[PT_APP_ID_MAX + 1];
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

static void serve(Program *p, const char *app)
{
    memset(p, 0, sizeof(*p));
    CHECK(PT_Init(&p->pt, "server") == PT_OK, "a context");
    PT_SetAppID(p->pt, app);
    PT_OnOtherApp(p->pt, on_other, p);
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
    pause_ms(1100);
    CHECK(send(old, bulk, sizeof(bulk) / 32 * 32, MSG_NOSIGNAL) ==
          (ssize_t)(sizeof(bulk) / 32 * 32), "much waiting");
    arrived(PT_DEFAULT_TCP_RECV);
    CHECK(!replaces(&old), "the old one is read out first");
    CHECK(replaces(&old), "with nothing waiting, the new one is taken");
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
    unsigned long second;

    start();
    announce("127.0.0.2", "alpha");
    second = pt_platform_time();        /* start at the top of a second */
    while (pt_platform_time() == second) pause_ms(5);
    for (i = 0; i < PT_SERVER_CALLS; i++) kept += taken("127.0.0.2");
    CHECK(kept == PT_SERVER_CALLS, "so many are taken");
    CHECK(!taken("127.0.0.2"), "one more is not");
    pause_ms(1100);
    CHECK(taken("127.0.0.2"), "the next second he may call again");
    stop();
}

static void test_interface_made_anew(void)
{
    int link;

    start();
    pause_ms(1100);
    g_interface_gone = 1;
    PT_ServerReceive();
    CHECK(PT_ServerClosed() && strstr(PT_ServerClosed(), "is gone"), "gone");
    CHECK(watched() == 3, "with no ports to watch");
    g_interface_gone = 0;
    pause_ms(1100);
    PT_ServerReceive();
    CHECK(PT_ServerClosed() == NULL, "back");
    announce("127.0.0.2", "alpha");
    link = dial("127.0.0.2");
    say(link, "again");
    CHECK(g_alpha.messages == 1, "and heard");
    close(link);
    stop();
}

int main(void)
{
    static void (*const tests[])(void) = {
        test_open, test_eight_contexts, test_each_its_own, test_strangers,
        test_announces_to_each, test_mute, test_watch, test_old_link_first,
        test_calls_a_second, test_interface_made_anew
    };
    size_t i;

    setvbuf(stdout, NULL, _IONBF, 0);
    for (i = 0; i < sizeof(tests) / sizeof(tests[0]); i++) tests[i]();
    printf("test_server: %d checks, %d failed\n", g_checks, g_failures);
    return g_failures != 0;
}
