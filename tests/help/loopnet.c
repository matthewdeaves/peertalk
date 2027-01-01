/*
 * loopnet.c -- Several PeerTalk programs on one machine without a network, for
 * tests, PeerTalk's own and those of whatever is built on it. Linux only.
 *
 * PeerTalk's ports are fixed, so each program has a loopback address of its
 * own, 127.0.0.1 to 8. To PeerTalk they look like machines in a local net
 * (192.0.2.1 to 8, addresses kept for examples), and a broadcast goes to all
 * of them. It stands before the system's own calls, in one of two ways:
 *
 *   linked into a test, which says which machine it is with Loopnet_Is(3);
 *
 *   built as a library for a program as it is:
 *     cc -shared -fPIC loopnet.c -o loopnet.so -ldl
 *     LD_PRELOAD=./loopnet.so LOOPNET=3 program
 *
 * It needs no header of PeerTalk's.
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <dlfcn.h>
#include <errno.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include "loopnet.h"

#define COUNT 8
#define NET 0xC0000200UL
#define LOOP 0x7F000000UL
static int sIs;                 /* 0: not said */

void Loopnet_Is(int n) { sIs = n; }

static unsigned Mine(void)
{
    const char *n;

    if (!sIs) {
        n = getenv("LOOPNET");
        sIs = n ? atoi(n) : 1;
    }
    return (unsigned)sIs;
}

/* The system's own function of that name */
#define REAL(result, name, args) \
    static result (*real) args; \
    if (!real) *(void **)&real = dlsym(RTLD_NEXT, name)

/* A copy of an address, moved from one of the two nets to the other */
static struct sockaddr_in Moved(const struct sockaddr *from, unsigned long net, unsigned long to)
{
    struct sockaddr_in a;
    unsigned long ip;

    memcpy(&a, from, sizeof a);
    ip = ntohl(a.sin_addr.s_addr);
    if ((ip & 0xFFFFFF00UL) == net) a.sin_addr.s_addr = htonl((unsigned)(to | (ip & 255)));
    return a;
}

/* What the system told: seen as in the net */
static void Tells(struct sockaddr *at)
{
    struct sockaddr_in a;

    if (!at || at->sa_family != AF_INET) return;
    a = Moved(at, LOOP, NET);
    memcpy(at, &a, sizeof a);
}

int bind(int fd, const struct sockaddr *to, socklen_t len)
{
    struct sockaddr_in a;
    REAL(int, "bind", (int, const struct sockaddr *, socklen_t));

    if (to->sa_family != AF_INET) return real(fd, to, len);
    memcpy(&a, to, sizeof a);
    a.sin_addr.s_addr = htonl((unsigned)(LOOP | Mine()));
    return real(fd, (struct sockaddr *)&a, sizeof a);
}

int connect(int fd, const struct sockaddr *to, socklen_t len)
{
    struct sockaddr_in a, from;
    REAL(int, "connect", (int, const struct sockaddr *, socklen_t));

    if (to->sa_family != AF_INET) return real(fd, to, len);
    a = Moved(to, NET, LOOP);
    if (ntohl(a.sin_addr.s_addr) >> 24 != 127) {
        errno = ENETUNREACH;
        return -1;
    }
    memset(&from, 0, sizeof from);
    from.sin_family = AF_INET;
    if (bind(fd, (struct sockaddr *)&from, sizeof from)) return -1;
    return real(fd, (struct sockaddr *)&a, sizeof a);
}

ssize_t sendto(int fd, const void *data, size_t n, int flags, const struct sockaddr *to, socklen_t len)
{
    struct sockaddr_in a;
    int i;
    REAL(ssize_t, "sendto", (int, const void *, size_t, int, const struct sockaddr *, socklen_t));

    if (!to || to->sa_family != AF_INET) return real(fd, data, n, flags, to, len);
    a = Moved(to, NET, LOOP);
    if ((ntohl(a.sin_addr.s_addr) & 255) != 255) return real(fd, data, n, flags, (struct sockaddr *)&a, sizeof a);
    for (i = 1; i <= COUNT; i++) {
        a.sin_addr.s_addr = htonl((unsigned)(LOOP | (unsigned)i));
        (void)real(fd, data, n, flags, (struct sockaddr *)&a, sizeof a);
    }
    return (ssize_t)n;
}

ssize_t recvfrom(int fd, void *data, size_t n, int flags, struct sockaddr *from, socklen_t *len)
{
    ssize_t got;
    REAL(ssize_t, "recvfrom", (int, void *, size_t, int, struct sockaddr *, socklen_t *));

    got = real(fd, data, n, flags, from, len);
    if (got >= 0) Tells(from);
    return got;
}

/* What recvfrom is called where a compiler checks sizes (_FORTIFY_SOURCE: Ubuntu's does
 * in each build with -O) */
ssize_t __recvfrom_chk(int fd, void *data, size_t n, size_t room, int flags, struct sockaddr *from,
                       socklen_t *len);
ssize_t __recvfrom_chk(int fd, void *data, size_t n, size_t room, int flags, struct sockaddr *from,
                       socklen_t *len)
{
    if (n > room) abort();
    return recvfrom(fd, data, n, flags, from, len);
}

int accept(int fd, struct sockaddr *from, socklen_t *len)
{
    int got;
    REAL(int, "accept", (int, struct sockaddr *, socklen_t *));

    got = real(fd, from, len);
    if (got >= 0) Tells(from);
    return got;
}

int getsockname(int fd, struct sockaddr *at, socklen_t *len)
{
    int bad;
    REAL(int, "getsockname", (int, struct sockaddr *, socklen_t *));

    bad = real(fd, at, len);
    if (!bad) Tells(at);
    return bad;
}

int getifaddrs(struct ifaddrs **list)
{
    static struct ifaddrs one;
    static struct sockaddr_in at, mask;
    static char name[] = "net";

    at.sin_family = mask.sin_family = AF_INET;
    at.sin_addr.s_addr = htonl((unsigned)(NET | Mine()));
    mask.sin_addr.s_addr = htonl(0xFFFFFF00U);
    one.ifa_name = name;
    one.ifa_flags = IFF_UP | IFF_BROADCAST | IFF_RUNNING;
    one.ifa_addr = (struct sockaddr *)&at;
    one.ifa_netmask = (struct sockaddr *)&mask;
    *list = &one;
    return 0;
}

void freeifaddrs(struct ifaddrs *list) { (void)list; }
