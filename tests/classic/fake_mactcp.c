/*
 * Fake MacTCP driver.  Synchronous calls that would wait forever on a real
 * Mac (TCPRcv with nothing to read, TCPSend to a dead peer) are counted in
 * fake_blocked and fail instead.
 */
#include <MacTCP.h>
#include "fake.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define NSTREAM 64
#define RXCAP   65536
#define TXCAP   262144
#define NSEND   8
#define NUDP    64

typedef struct {
    int           used;
    TCPNotifyUPP  notify;
    Ptr           user;
    TCPiopb      *open_pb;
    TCPiopb      *send_pb[NSEND];
    int           nsend;
    int           connected, dead;
    ip_addr       remote;
    unsigned char rx[RXCAP];
    size_t        rxlen;
    unsigned char tx[TXCAP];
    size_t        txlen, seen;
    TCPiopb      *close_pb;
    int           closed, aborts, peer_closed, fin, fail_send, fin_lost;
    long          window;
} Stream;

typedef struct { int port; size_t len; ip_addr ip; unsigned char d[1600]; } Dgram;

int fake_udp_misuse;
int fake_udp_late;

#define NREAD 32

typedef struct {
    int      used, port;
    UDPiopb *read_pb[NREAD];    /* in the order they were issued */
    int      nread;
    Dgram    held[NREAD];
    int      holding[NREAD];
    Ptr      rcv;
    size_t   rcv_len;
} UStream;

static int s_port_taken;
void fake_port_taken(void) { s_port_taken = 1; }

/* Note a request the real driver would not take as meant. */
void fake_feed(int c, const void *data, size_t len);

static void require(int ok, const char *what)
{
    if (ok) return;
    if (!fake_bad_request++) printf("  bad request: %s\n", what);
}

#define REQUIRE(c) require((c) != 0, #c)

/* The blocks sends have been made with, for fake_junk_send_blocks. */
#define NSEEN 32
static TCPiopb *s_tcp_seen[NSEEN];
static UDPiopb *s_udp_seen[NSEEN];

#define REMEMBER(list, p) do { int k_;                                  \
    for (k_ = 0; k_ < NSEEN - 1 && list[k_] && list[k_] != (p); k_++) {} \
    list[k_] = (p); } while (0)

int fake_junk_send_blocks(void)
{
    int i, n = 0;

    for (i = 0; i < NSEEN; i++) {
        if (s_tcp_seen[i]) {
            memset(&s_tcp_seen[i]->csParam, 0x5A,
                   sizeof(s_tcp_seen[i]->csParam));
            n++;
        }
        if (s_udp_seen[i]) {
            memset(&s_udp_seen[i]->csParam, 0x5A,
                   sizeof(s_udp_seen[i]->csParam));
            n++;
        }
    }
    return n;
}

/* "abort the connection if not acknowledged within this long" */
#define ULP_ABORTS(f) ((f).ulpTimeoutValue > 0 && (f).ulpTimeoutAction == 1 && \
                       (unsigned char)(f).validityFlags == 0xC0)

static int s_udp_releases;
static unsigned char s_last[1500];
static size_t s_last_len;

static void udpw_complete(void);
static int udp_pending_on(StreamPtr stream);
static Stream  s_tcp[NSTREAM];
static UStream s_udp[4];
static Dgram   s_q[NUDP];
static int     s_abort_calls;
static int     s_slow_abort, s_nlate, s_reused;
static TCPiopb *s_late[16];          /* opens an abort has not ended yet */
void fake_slow_abort(void) { s_slow_abort = 1; }
int  fake_reused_pending(void) { return s_reused; }

void fake_abort_done(void)
{
    s_slow_abort = 0;
    while (s_nlate) s_late[--s_nlate]->ioResult = connectionTerminated;
}
static int     s_nq;
static void  (*s_window_hook)(void);

void fake_asr_window(void)
{
    void (*fn)(void) = s_window_hook;
    s_window_hook = NULL;
    if (fn) fn();
}

void fake_at_asr_window(void (*fn)(void)) { s_window_hook = fn; }

static void notify(Stream *s, unsigned short ev)
{
    if (!s->notify) return;
    fake_at_interrupt++;
    s->notify((StreamPtr)(s - s_tcp) + 1, ev, s->user, 0, NULL);
    fake_at_interrupt--;
}

/* "all data has been delivered to the user": the closing notification waits
   until the last byte has been received. */
static void closing_notice(Stream *s)
{
    if (!s->fin || s->rxlen || !s->connected) return;
    s->fin = 0;
    s->peer_closed = 1;
    notify(s, TCPClosing);
}

static void fail_pending(Stream *s)
{
    int i;
    if (s->open_pb) s->open_pb->ioResult = connectionTerminated;
    s->open_pb = NULL;
    for (i = 0; i < s->nsend; i++) s->send_pb[i]->ioResult = connectionTerminated;
    s->nsend = 0;
    if (s->close_pb) s->close_pb->ioResult = connectionTerminated;
    s->close_pb = NULL;
}

/* Sends complete in order as far as the window allows. */
static void pump_sends(Stream *s)
{
    while (s->nsend > 0 && !s->dead) {
        TCPiopb *pb = s->send_pb[0];
        const wdsEntry *w = (const wdsEntry *)(const void *)pb->csParam.send.wdsPtr;
        if (s->fail_send) {
            s->fail_send = 0;
            pb->ioResult = -1;
        } else {
            if (s->window >= 0 && (long)w->length > s->window) return;
            if (s->window >= 0) s->window -= w->length;
            memcpy(s->tx + s->txlen, w->ptr, w->length);
            s->txlen += w->length;
            pb->ioResult = noErr;
        }
        s->nsend--;
        memmove(s->send_pb, s->send_pb + 1, sizeof(s->send_pb[0]) * (size_t)s->nsend);
    }
    if (s->close_pb && !s->nsend && !s->dead && !s->fin_lost) {
        s->close_pb->ioResult = noErr;
        s->close_pb = NULL;
    }
}

static void udp_complete(UStream *u)
{
    int i = 0, h;
    while (u->nread && i < s_nq) {
        UDPiopb *pb = u->read_pb[0];
        if (s_q[i].port != u->port) { i++; continue; }
        for (h = 0; h < NREAD && u->holding[h]; h++) {}
        if (h == NREAD) return;
        u->holding[h] = 1;
        u->held[h] = s_q[i];
        memmove(s_q + i, s_q + i + 1, sizeof(Dgram) * (size_t)(s_nq - i - 1));
        s_nq--;
        pb->csParam.receive.rcvBuff = (Ptr)u->held[h].d;
        pb->csParam.receive.rcvBuffLen = (unsigned short)u->held[h].len;
        pb->csParam.receive.remoteHost = u->held[h].ip;
        /* a block reused must be filled in again where it is read */
        pb->csParam.receive.timeOut = 1;
        pb->csParam.receive.secondTimeStamp = 1;
        pb->csParam.receive.userDataPtr = (Ptr)u;
        pb->ioResult = noErr;
        u->nread--;
        memmove(u->read_pb, u->read_pb + 1,
                sizeof(u->read_pb[0]) * (size_t)u->nread);
    }
}

static void udp_open(UStream *u, const UDPiopb *ub)
{
    memset(u, 0, sizeof(*u));
    u->used = 1;
    u->port = ub->csParam.create.localPort;
    u->rcv = ub->csParam.create.rcvBuff;
    u->rcv_len = ub->csParam.create.rcvBuffLen;
}

static OSErr udp_create(UDPiopb *ub)
{
    int i;

    /* "at least 2N + 256 bytes", N the largest datagram */
    if (ub->csParam.create.rcvBuffLen < 2 * 1404 + 256)
        fake_udp_misuse++;
    /* no code in the application may be called at interrupt time,
       and nothing it frees written, if the stream outlives it */
    if (ub->csParam.create.notifyProc ||
        (ub->csParam.create.localPort == 7353 && !fake_no_sys_heap &&
         !fake_in_sys_heap(ub->csParam.create.rcvBuff,
                           ub->csParam.create.rcvBuffLen)))
        fake_udp_misuse++;
    if (fake_fail_udp && !--fake_fail_udp)
        return ub->ioResult = -1;
    if (fake_fail_create && !--fake_fail_create)
        return ub->ioResult = -1;
    if (s_port_taken) {
        s_port_taken = 0;
        return ub->ioResult = duplicateSocket;
    }
    for (i = 0; i < 4; i++) {
        if (s_udp[i].used) continue;
        udp_open(&s_udp[i], ub);
        ub->udpStream = (StreamPtr)i + 1;
        return noErr;
    }
    return ub->ioResult = -1;
}

static OSErr udp_read(UDPiopb *ub, UStream *u)
{
    int i;

    for (i = 0; i < u->nread; i++)
        if (u->read_pb[i] == ub) fake_udp_misuse++; /* queued */
    if (u->nread == NREAD) return ub->ioResult = -1;
    REQUIRE(!ub->csParam.receive.timeOut && !ub->csParam.receive.secondTimeStamp &&
            !ub->csParam.receive.userDataPtr && !ub->ioCompletion);
    if (u->port == 7353 && !fake_no_sys_heap &&
        !fake_in_sys_heap(ub, sizeof(*ub)))
        fake_udp_misuse++;
    u->read_pb[u->nread++] = ub;
    ub->ioResult = inProgress;
    if (!fake_udp_late) udp_complete(u);
    return ub->ioResult == inProgress ? noErr : ub->ioResult;
}

/* What the driver still has of a stream left open must outlive us. */
static int stream_unsafe(const UStream *u)
{
    int i, n = !fake_in_sys_heap(u->rcv, u->rcv_len);

    for (i = 0; i < u->nread; i++)
        n += !fake_in_sys_heap(u->read_pb[i], sizeof(*u->read_pb[i]));
    return n;
}

int fake_udp_left_unsafe(void)
{
    int i, n = 0;

    for (i = 0; i < 4; i++)
        if (s_udp[i].used) n += stream_unsafe(&s_udp[i]);
    return n;
}

static int s_hang_release;     /* UDPRelease never completes */
static UDPiopb *s_held[2];      /* releases not answered yet */
static unsigned long s_release_until;
void fake_udp_hang_release(void) { s_hang_release = 1; }
void fake_udp_hang_release_for(unsigned long ticks)
{
    s_hang_release = 1;
    s_release_until = fake_ticks + ticks;
}

/* A buffer comes back: only one this stream is holding may. */
static void udp_buffer_back(UStream *u, UDPiopb *ub)
{
    int i;

    for (i = 0; i < NREAD; i++)
        if (u->holding[i] &&
            ub->csParam.receive.rcvBuff == (Ptr)u->held[i].d) break;
    if (i == NREAD) fake_udp_misuse++;
    else u->holding[i] = 0;
}

static OSErr udp_control(UDPiopb *ub, int code)
{
    UStream *u = ub->udpStream ? &s_udp[ub->udpStream - 1] : NULL;
    int i;

    ub->ioResult = noErr;
    if (code == UDPCreate) return udp_create(ub);
    if (code == UDPBfrReturn) udp_buffer_back(u, ub);
    if (code == UDPRelease) s_udp_releases++;
    if (code == UDPRelease && s_hang_release) {
        s_held[s_held[0] ? 1 : 0] = ub;
        ub->ioResult = inProgress;
        return noErr;
    }
    if (code == UDPRead) {
        return udp_read(ub, u);
    } else if (code == UDPRelease) {
        for (i = 0; i < u->nread; i++)
            u->read_pb[i]->ioResult = connectionTerminated;
        u->nread = 0;
        u->used = 0;
    }
    return ub->ioResult == inProgress ? noErr : ub->ioResult;
}

unsigned long fake_tcp_rcv_len;

static OSErr tcp_create(TCPiopb *pb)
{
    int i;

    if (fake_fail_create && !--fake_fail_create) return pb->ioResult = -1;
    if (!pb->csParam.create.rcvBuff ||
        pb->csParam.create.rcvBuffLen < 4096) return pb->ioResult = -1;
    fake_tcp_rcv_len = pb->csParam.create.rcvBuffLen;
    for (i = 0; i < NSTREAM; i++) {
        if (s_tcp[i].used) continue;
        memset(&s_tcp[i], 0, sizeof(s_tcp[i]));
        s_tcp[i].used = 1;
        s_tcp[i].window = -1;
        s_tcp[i].notify = pb->csParam.create.notifyProc;
        s_tcp[i].user = pb->csParam.create.userDataPtr;
        pb->tcpStream = (StreamPtr)i + 1;
        return noErr;
    }
    return pb->ioResult = -1;
}

/* Nothing of the link before is left.  A stream that only listens keeps it,
   for the tests to ask, until a call comes. */
static void forget_link(Stream *s)
{
    s->rxlen = s->txlen = s->seen = 0;
    s->closed = s->aborts = s->peer_closed = s->fin = s->fin_lost = 0;
    s->window = -1;
}

static void tcp_open(Stream *s, TCPiopb *pb, int code)
{
    int i;

    require(!s->connected && !s->open_pb, "open on a stream in use");
    for (i = 0; i < s_nlate; i++) if (s_late[i] == pb) s_reused++;
    if (code == TCPActiveOpen) {
        REQUIRE(pb->csParam.open.remotePort == 7354);
        REQUIRE(pb->csParam.open.localPort == 0);
        /* a dial gives up after 15 s, unanswered bytes after a minute */
        REQUIRE(pb->csParam.open.commandTimeoutValue == 15);
        REQUIRE(pb->csParam.open.ulpTimeoutValue == 60);
        REQUIRE(ULP_ABORTS(pb->csParam.open));
    } else {
        REQUIRE(pb->csParam.open.localPort == 7354);
    }
    s->open_pb = pb;
    s->connected = s->dead = 0;
    if (code == TCPActiveOpen) forget_link(s);
    s->remote = pb->csParam.open.remoteHost;
    pb->ioResult = inProgress;
}

static OSErr tcp_rcv(Stream *s, TCPiopb *pb)
{
    size_t n = pb->csParam.receive.rcvBuffLen;
    REQUIRE(n > 0);
    REQUIRE(pb->csParam.receive.commandTimeoutValue > 0);
    if (s->rxlen == 0) {
        if (!pb->csParam.receive.commandTimeoutValue) fake_blocked++;
        pb->csParam.receive.rcvBuffLen = 0;
        return pb->ioResult = commandTimeout;
    }
    if (n > s->rxlen) n = s->rxlen;
    memcpy(pb->csParam.receive.rcvBuff, s->rx, n);
    memmove(s->rx, s->rx + n, s->rxlen - n);
    s->rxlen -= n;
    pb->csParam.receive.rcvBuffLen = (unsigned short)n;
    fake_note_rcv(pb->csParam.receive.rcvBuff, n);
    closing_notice(s);
    return pb->ioResult;
}

#define NPEND 16
static struct { UDPiopb *pb; unsigned char copy[1500]; size_t len; } s_wr[NPEND];
int fake_releases_over_writes;      /* TCPRelease with a UDPWrite pending */
unsigned long fake_released_at;     /* fake_ticks at the last TCPRelease */

static int write_pending(void)
{
    int i;
    for (i = 0; i < NPEND; i++) if (s_wr[i].pb) return 1;
    return 0;
}

static OSErr control(void *p, int async)
{
    TCPiopb *pb = (TCPiopb *)p;
    UDPiopb *ub = (UDPiopb *)p;
    int code = pb->csCode;
    Stream *s = NULL;

    /* The three PB layouts share their leading fields. */
    require(pb->ioCRefNum == -49, "the driver's reference number");
    if (code == ipctlGetAddr) {
        GetAddrParamBlock *g = (GetAddrParamBlock *)p;
        if (fake_fail_init == 2) return g->ioResult = -1;
        g->ourAddress = 0x0A000002UL;
        g->ioResult = noErr;
        return noErr;
    }
    if (code == UDPRelease && udp_pending_on(ub->udpStream)) fake_udp_misuse++;
    if (code >= UDPCreate && code <= UDPRelease) return udp_control(ub, code);

    if (code != TCPCreate) s = &s_tcp[pb->tcpStream - 1];
    pb->ioResult = noErr;
    switch (code) {
    case TCPCreate:
        return tcp_create(pb);
    case TCPPassiveOpen:
    case TCPActiveOpen:
        fake_dials++;
        tcp_open(s, pb, code);
        break;
    case TCPSend:
        REQUIRE(ULP_ABORTS(pb->csParam.send));
        /* the list of buffers ends with an empty one */
        REQUIRE(((const wdsEntry *)(const void *)
                 pb->csParam.send.wdsPtr)[1].length == 0);
        REQUIRE(pb->csParam.send.pushFlag);
        REQUIRE(!pb->csParam.send.urgentFlag && !pb->csParam.send.sendFree &&
                !pb->csParam.send.sendLength && !pb->csParam.send.userDataPtr);
        if (!s->connected || s->closed) return pb->ioResult = connectionClosing;
        if (s->nsend >= NSEND) return pb->ioResult = -1;
        REMEMBER(s_tcp_seen, pb);
        pb->ioResult = inProgress;
        s->send_pb[s->nsend++] = pb;
        pump_sends(s);
        if (!async && pb->ioResult == inProgress) {
            fake_blocked++;
            s->nsend--;
            return pb->ioResult = commandTimeout;
        }
        break;
    case TCPClose:
        REQUIRE(ULP_ABORTS(pb->csParam.close));
        require(!s->closed, "a second TCPClose");
        if (!s->connected) return pb->ioResult = connectionClosing;
        if (!async) fake_blocked++;
        s->closed = 1;
        pb->ioResult = inProgress;
        s->close_pb = pb;
        pump_sends(s);
        break;
    case TCPRcv:
        return tcp_rcv(s, pb);
    case TCPStatus:
        pb->csParam.status.amtUnreadData =
            (unsigned short)(s->rxlen > 65535 ? 65535 : s->rxlen);
        pb->csParam.status.connectionState = (unsigned char)(s->connected ? 8 : 0);
        break;
    case TCPAbort:
        s_abort_calls++;
        /* "You are also given a terminate notification." */
        if (s->connected || s->open_pb) notify(s, TCPTerminate);
        if (s->connected && !s->peer_closed) {
            s->aborts++;
            s->txlen = s->seen;
        }
        if (s_slow_abort && s->open_pb && s_nlate < 16) {
            s_late[s_nlate++] = s->open_pb;
            s->open_pb = NULL;
        }
        fail_pending(s);
        s->connected = 0;
        s->rxlen = 0;
        break;
    case TCPRelease:
        if (write_pending()) fake_releases_over_writes++;
        fake_released_at = fake_ticks;
        fail_pending(s);
        s->used = 0;
        break;
    }
    return pb->ioResult == inProgress ? noErr : pb->ioResult;
}

OSErr PBOpenSync(ParamBlockRec *pb)
{
    if (fake_fail_init == 1 || !pb->ioParam.ioNamePtr) return -1;
    pb->ioParam.ioRefNum = -49;
    return noErr;
}

static int s_udp_stall, s_fail_write, s_writes[2];
static unsigned long s_stall_until;
extern void (*fake_tick_hook)(void);

static void udp_done(UDPiopb *pb)
{
    s_writes[pb->csParam.send.remoteHost == 0xFFFFFFFFUL]++;
    pb->ioResult = noErr;
}

static void udpw_complete(void)
{
    int i;
    for (i = 0; i < NPEND; i++) {
        wdsEntry *w;
        if (!s_wr[i].pb) continue;
        w = (wdsEntry *)s_wr[i].pb->csParam.send.wdsPtr;
        /* the block and its buffers must be untouched until completion */
        if (w->length != s_wr[i].len ||
            memcmp(w->ptr, s_wr[i].copy, s_wr[i].len)) fake_udp_misuse++;
        udp_done(s_wr[i].pb);
        s_wr[i].pb = NULL;
    }
}

/* The driver comes round to the releases it sat on. */
static void releases_answered(void)
{
    int i;
    s_release_until = 0;
    s_hang_release = 0;
    for (i = 0; i < 2; i++) {
        if (!s_held[i]) continue;
        s_udp[s_held[i]->udpStream - 1].used = 0;
        s_udp[s_held[i]->udpStream - 1].nread = 0;
        s_held[i]->ioResult = noErr;
        s_held[i] = NULL;
    }
}

/* Time passes while someone waits on a write or a release. */
static void udp_tick(void)
{
    int i;
    if (s_release_until && fake_ticks >= s_release_until)
        releases_answered();
    for (i = 0; i < NPEND && !s_wr[i].pb; i++) {}
    if (i == NPEND) {
        fake_ticks += s_held[0] != NULL;
        return;
    }
    if (s_stall_until && fake_ticks >= s_stall_until) {
        s_stall_until = 0;
        s_udp_stall = 0;
    }
    if (s_udp_stall || s_hang_release) fake_ticks++;
    else udpw_complete();
}

static int udp_pending_on(StreamPtr stream)
{
    int i;
    for (i = 0; i < NPEND; i++) {
        if (s_wr[i].pb && s_wr[i].pb->udpStream == stream) return 1;
    }
    return 0;
}

static void require_write(const UDPiopb *pb)
{
    require(pb->ioCRefNum == -49, "the driver's reference number");
    require(pb->udpStream > 0 && pb->udpStream <= 4 &&
            s_udp[pb->udpStream - 1].used, "write on a released stream");
    REQUIRE(pb->csParam.send.checkSum == 1);
    /* MacTCP's guide: a reserved field must be 0 */
    REQUIRE(pb->csParam.send.reserved == 0 &&
            pb->csParam.send.sendLength == 0 &&
            pb->csParam.send.userDataPtr == NULL &&
            pb->csParam.send.localPort == 0);
    {
        const wdsEntry *w = (const wdsEntry *)pb->csParam.send.wdsPtr;
        int ours = w->length >= 4 && !memcmp(w->ptr, "PTLK", 4);

        REQUIRE(w[1].length == 0);
        /* an announcement and a leave to one port, a fast message to the
           other */
        require(pb->csParam.send.remotePort == (ours ? 7353 : 7355),
                "sent to its port");
    }
    /* announcements come from the port they go to */
    require(pb->csParam.send.remotePort != 7353 ||
            s_udp[pb->udpStream - 1].port == 7353, "announced from its port");
}

static OSErr udp_write(UDPiopb *pb, int async)
{
    wdsEntry *w = (wdsEntry *)pb->csParam.send.wdsPtr;
    int i;

    fake_tick_hook = udp_tick;
    require_write(pb);
    REMEMBER(s_udp_seen, pb);
    if (w->length <= sizeof(s_last)) {
        memcpy(s_last, w->ptr, w->length);
        s_last_len = w->length;
    }
    if (s_fail_write) {
        s_fail_write = 0;
        return pb->ioResult = -1;
    }
    if (!async) {
        if (s_udp_stall) fake_blocked++;
        udp_done(pb);
        return noErr;
    }
    if (!fake_no_sys_heap &&
        (!fake_in_sys_heap(pb, sizeof(*pb)) ||
         !fake_in_sys_heap(w, sizeof(*w) * 2) ||
         !fake_in_sys_heap(w->ptr, w->length))) fake_udp_misuse++;
    for (i = 0; i < NPEND; i++) {
        if (s_wr[i].pb == pb) { fake_udp_misuse++; return noErr; }
    }
    for (i = 0; i < NPEND && s_wr[i].pb; i++) {}
    if (i == NPEND || w->length > sizeof(s_wr[i].copy))
        return pb->ioResult = -1;
    s_wr[i].pb = pb;
    s_wr[i].len = w->length;
    memcpy(s_wr[i].copy, w->ptr, w->length);
    pb->ioResult = inProgress;
    return noErr;
}

void fake_udp_stall(int on) { s_udp_stall = on; }
void fake_fail_send(int c) { s_tcp[c].fail_send = 1; }
int fake_udp_releases(void) { return s_udp_releases; }

size_t fake_udp_last(unsigned char *out, size_t cap)
{
    size_t n = s_last_len < cap ? s_last_len : cap;
    memcpy(out, s_last, n);
    return n;
}

int fake_listening(void)
{
    int i, n = 0;
    for (i = 0; i < NSTREAM; i++)
        n += s_tcp[i].used && s_tcp[i].open_pb &&
             s_tcp[i].open_pb->csCode == TCPPassiveOpen;
    return n;
}
void fake_udp_stall_for(unsigned long ticks)
{
    s_udp_stall = 1;
    s_stall_until = fake_ticks + ticks;
}
int fake_udp_writes(int broadcast) { return s_writes[broadcast]; }
void fake_fail_accept(void) {}
void fake_fail_accept_sync(void) {}
void fake_accept_cookie_listener(void) {}
int fake_tcp_aborts(void) { return s_abort_calls; }

static OSErr dispatch(ParmBlkPtr p, int async)
{
    TCPiopb *head = (TCPiopb *)p;
    if (head->csCode == UDPWrite) return udp_write((UDPiopb *)p, async);
    return control(p, async);
}

OSErr PBControlSync(ParmBlkPtr p)  { return dispatch(p, 0); }
OSErr PBControlAsync(ParmBlkPtr p) { return dispatch(p, 1); }

/* ---- script ---- */

int fake_callers_speak;

int fake_incoming(unsigned long ip)
{
    int i;
    for (i = 0; i < NSTREAM; i++) {
        Stream *s = &s_tcp[i];
        if (s->used && s->open_pb && s->open_pb->csCode == TCPPassiveOpen) {
            forget_link(s);
            s->open_pb->csParam.open.remoteHost = ip;
            s->open_pb->ioResult = noErr;
            s->open_pb = NULL;
            s->connected = 1;
            s->remote = ip;
            if (fake_callers_speak) fake_feed(i, "\0\0\376\0", 4);
            return i;
        }
    }
    return -1;
}

int fake_dialed(unsigned long ip)
{
    int i;
    for (i = 0; i < NSTREAM; i++) {
        Stream *s = &s_tcp[i];
        if (s->used && s->open_pb && s->open_pb->csCode == TCPActiveOpen &&
            s->remote == ip) return i;
    }
    return -1;
}

void fake_dial_result(int c, int ok)
{
    Stream *s = &s_tcp[c];
    s->connected = ok;
    s->open_pb->ioResult = ok ? noErr :
                           fake_dial_error ? (OSErr)fake_dial_error :
                           connectionTerminated;
    s->open_pb = NULL;
    if (ok && fake_callers_speak) fake_feed(c, "\0\0\376\0", 4);
}

void fake_feed(int c, const void *data, size_t len)
{
    Stream *s = &s_tcp[c];
    memcpy(s->rx + s->rxlen, data, len);
    s->rxlen += len;
    notify(s, TCPDataArrival);
}

void fake_stale_data_flag(int c) { notify(&s_tcp[c], TCPDataArrival); }
void fake_late_terminate(int c) { notify(&s_tcp[c], TCPTerminate); }

void fake_close(int c, int orderly)
{
    if (orderly) {
        s_tcp[c].fin = 1;
        closing_notice(&s_tcp[c]);
    } else {
        notify(&s_tcp[c], TCPTerminate);
    }
}

/* A passive open fails and leaves a terminate event behind. */
void fake_fail_listen(void)
{
    int i;
    for (i = 0; i < NSTREAM; i++) {
        Stream *s = &s_tcp[i];
        if (s->used && s->open_pb && s->open_pb->csCode == TCPPassiveOpen) {
            notify(s, TCPTerminate);
            s->open_pb->ioResult = connectionTerminated;
            s->open_pb = NULL;
            return;
        }
    }
}

int fake_open_handles(void)
{
    int i, n = 0;
    for (i = 0; i < NSTREAM; i++) n += s_tcp[i].used;
    for (i = 0; i < 4; i++) n += s_udp[i].used;
    return n;
}

size_t fake_sent(int c, unsigned char *out, size_t cap)
{
    size_t n = s_tcp[c].txlen < cap ? s_tcp[c].txlen : cap;
    memcpy(out, s_tcp[c].tx, n);
    return n;
}

void fake_set_window(int c, long bytes) { s_tcp[c].window = bytes; }
int fake_closed_orderly(int c) { return s_tcp[c].closed; }
int fake_aborted(int c) { return s_tcp[c].aborts; }
void fake_no_orderly_release(void) {}
void fake_set_peer_dead(int c) { s_tcp[c].dead = 1; }
size_t fake_unread(int c) { return s_tcp[c].rxlen; }

void fake_advance(void)
{
    int i;
    if (!s_udp_stall) udpw_complete();
    for (i = 0; i < NSTREAM; i++) {
        Stream *s = &s_tcp[i];
        if (!s->used) continue;
        if (!s->dead) s->seen = s->txlen;
        pump_sends(s);
    }
}

void fake_udp(int port, const void *data, size_t len, unsigned long ip)
{
    int i;
    Dgram *d;
    if (s_nq >= NUDP) return;
    d = &s_q[s_nq++];
    d->port = port;
    d->len = len;
    d->ip = ip;
    memcpy(d->d, data, len);
    for (i = 0; i < 4; i++)
        if (s_udp[i].used && s_udp[i].port == port) udp_complete(&s_udp[i]);
}

int fake_udp_pending(int port)
{
    int i, n = 0;
    for (i = 0; i < s_nq; i++) n += (s_q[i].port == port);
    return n;
}

void fake_fail_write(void) { s_fail_write = 1; }
void fake_lose_fin(int c) { s_tcp[c].fin_lost = 1; }
int fake_sends_pending(int c) { return s_tcp[c].nsend; }

size_t fake_send_len(int c)
{
    const TCPiopb *pb = s_tcp[c].send_pb[0];
    return ((const wdsEntry *)(const void *)pb->csParam.send.wdsPtr)->length;
}
