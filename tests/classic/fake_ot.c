/*
 * Fake Open Transport.  OTRcv hands out one arrived segment per call and
 * returns kOTNoDataErr after the last; T_DATA is raised only when data
 * arrives at an endpoint that had been drained, as in XTI.
 */
#include <OpenTransport.h>
#include "fake.h"

#include <stdio.h>
#include <string.h>

#define NEP   64
#define NSEG  64
#define SEG   2048
#define TXCAP 262144
#define NUDP  64

struct FakeEP {
    int           used;
    OTNotifyUPP   notify;
    void         *ctx;
    int           port, listener_qlen, udp;
    int           connecting, connected, dead;
    InetHost      remote;
    unsigned char seg[NSEG][SEG];
    size_t        seglen[NSEG];
    int           nseg, armed;
    unsigned char tx[TXCAP];
    size_t        txlen, seen;
    int           orderly, aborts, peer_released, accepting;
    int           sync, aborting;
    long          window;
    int           flow_blocked, godata_inline;
    int           pend;      /* T_CONNECT / T_DISCONNECT / T_ORDREL bits */
    InetHost      listen_ip[24];
    int           nlisten;
    int           uderr, unbound;
    int           bound, blocking, fail_send, binds, reuse;
    size_t        chunk;
};

/* off: how much of it earlier reads have taken */
typedef struct {
    int port;
    size_t len, off;
    InetHost ip;
    unsigned char d[4096];
} Dgram;

static struct FakeEP s_ep[NEP];
static Dgram         s_q[NUDP];
static int           s_nq;
static int           s_no_orderly, s_fail_accept, s_fail_bind, s_opens;
static EndpointRef   s_listener;
static int           s_hang_accept;
static InetHost      s_early_call;
static int s_udp_flow;
static unsigned long s_udp_delay, s_udp_sent;  /* a datagram still queued */
int fake_releases_over_writes;
unsigned long fake_released_at;
static int           s_sync_fail;
static enum { COOKIE_EP, COOKIE_LISTENER, COOKIE_OPAQUE } s_cookie;
static EndpointRef   s_hung_ep, s_last_ep;  /* named by a late failure */
static long          s_stuck;   /* sequence of a call neither taken nor refused */
static int           s_abort_after_listen;
static int           s_lingers, s_held, s_elsewhere, s_refuse_option;
static int           s_cfg_tcp, s_cfg_udp, s_cfg_listen;
static int           s_fail_connect;
static int           s_bind_tries, s_rebinds;
static unsigned char s_last_udp[4096];
static size_t        s_last_udp_len;
int fake_upps;

/* What a real endpoint would refuse, or would block on. */
static void require(int ok, const char *what)
{
    if (ok) return;
    printf("  bad request: %s\n", what);
    fake_bad_request++;
}
#define REQUIRE(c) require((c) != 0, #c)
/* Calls made from the poll must neither wait nor complete later unseen. */
#define IN_POLL_MODE(ep) REQUIRE(!(ep)->sync && !(ep)->blocking)

static void require_address(const TNetbuf *b)
{
    const InetAddress *a = (const InetAddress *)(const void *)b->buf;
    REQUIRE(b->len == sizeof(InetAddress) && a->fAddressType == 2);
}

static void notify_of(EndpointRef ep, OTEventCode code, OTResult result,
                      void *cookie)
{
    fake_at_interrupt++;
    ep->notify(ep->ctx, code, result, cookie);
    fake_at_interrupt--;
}

static void notify(EndpointRef ep, OTEventCode code)
{
    if (ep->notify) notify_of(ep, code, 0, NULL);
}

/* What was already waiting for a port is announced as it is bound, once: a
   notifier not yet installed misses it, and XTI does not repeat it. */
static void arrive_at_bind(EndpointRef ep)
{
    int i;
    if (ep->listener_qlen && s_early_call) {
        ep->listen_ip[ep->nlisten++] = s_early_call;
        s_early_call = 0;
        notify(ep, T_LISTEN);
    }
    for (i = 0; ep->udp && i < s_nq; i++) {
        if (s_q[i].port != ep->port) continue;
        ep->armed = 1;
        notify(ep, T_DATA);
        break;
    }
}

static int s_ot_open;

OSStatus InitOpenTransport(void)
{
    if (fake_fail_init == 1) return -1;
    s_ot_open++;
    return kOTNoError;
}
/* From the goodbye to the close, time passes while it is watched: the
   backend waits for the datagram to go. */
extern void (*fake_tick_hook)(void);
static void one_tick(void) { fake_ticks++; }

void     CloseOpenTransport(void) { s_ot_open--; fake_tick_hook = NULL; }

OTConfigurationRef OTCreateConfiguration(const char *path)
{
    if (strcmp(path, "udp") == 0) return &s_cfg_udp;
    if (strcmp(path, "tcp") == 0) return &s_cfg_tcp;
    return &s_cfg_listen;
}

EndpointRef OTOpenEndpoint(OTConfigurationRef cfg, UInt32 flags, void *info,
                           OSStatus *err)
{
    int i;
    (void)flags; (void)info;
    if ((cfg == &s_cfg_udp && fake_fail_udp && !--fake_fail_udp) ||
        (fake_fail_create && !--fake_fail_create)) {
        *err = -1;
        return kOTInvalidEndpointRef;
    }
    for (i = 0; i < NEP; i++) {
        if (s_ep[i].used) continue;
        memset(&s_ep[i], 0, sizeof(s_ep[i]));
        s_ep[i].used = 1;
        s_ep[i].udp = (cfg == &s_cfg_udp);
        s_ep[i].window = -1;
        s_ep[i].sync = s_ep[i].blocking = 1;
        *err = kOTNoError;
        s_opens++;
        return &s_ep[i];
    }
    *err = -1;
    return kOTInvalidEndpointRef;
}

OSStatus OTCloseProvider(EndpointRef ep) { ep->used = 0; return kOTNoError; }
OSStatus OTBind(EndpointRef ep, TBind *req, TBind *ret)
{
    const InetAddress *a = (const InetAddress *)(const void *)req->addr.buf;
    if (ep->aborting) return kOTOutStateErr;
    s_bind_tries++;
    REQUIRE(ep->sync);              /* nothing here awaits a late bind */
    REQUIRE(!ep->bound);
    require_address(&req->addr);
    REQUIRE(req->qlen < 64);
    if (s_fail_bind) {
        OSStatus err = s_fail_bind;

        s_fail_bind = 0;
        ep->unbound = 1;
        return err;
    }
    /* a listener's port: the last program's links linger on it, or another
       program has it */
    if (req->qlen && (s_held || (s_lingers && !ep->reuse)))
        return kOTNoAddressErr;
    ep->unbound = 0;
    ep->bound = 1;
    s_rebinds += !ep->udp && !req->qlen && ep->binds++ > 0;
    ep->port = a->fPort;
    ep->listener_qlen = (int)req->qlen;
    if (req->qlen && s_elsewhere) ep->port = 49152;
    if (ret) {
        InetAddress *b = (InetAddress *)(void *)ret->addr.buf;

        REQUIRE(ret->addr.maxlen >= sizeof(InetAddress));
        OTInitInetAddress(b, (InetPort)ep->port, 0);
        ret->addr.len = sizeof(InetAddress);
    }
    arrive_at_bind(ep);
    return kOTNoError;
}
OSStatus OTOptionManagement(EndpointRef ep, TOptMgmt *req, TOptMgmt *ret)
{
    const TOption *asked = (const TOption *)(const void *)req->opt.buf;
    TOption *told = (TOption *)(void *)ret->opt.buf;

    REQUIRE(ep->sync && !ep->bound);
    REQUIRE(req->flags == T_NEGOTIATE);
    REQUIRE(req->opt.len == kOTFourByteOptionSize &&
            asked->len == kOTFourByteOptionSize);
    REQUIRE(ret->opt.maxlen >= kOTFourByteOptionSize);
    REQUIRE(asked->level == INET_IP && asked->name == IP_REUSEADDR &&
            asked->value[0] == T_YES);
    *told = *asked;
    told->status = s_refuse_option ? T_FAILURE : T_SUCCESS;
    ret->opt.len = kOTFourByteOptionSize;
    ep->reuse = !s_refuse_option;
    return kOTNoError;
}
OSStatus OTUnbind(EndpointRef ep)
{
    if (ep->aborting) return kOTOutStateErr;
    REQUIRE(ep->sync);
    if (ep->connected) return kOTOutStateErr;
    ep->bound = 0;
    ep->accepting = 0;              /* unbinding cancels it */
    return kOTNoError;
}
OSStatus OTInstallNotifier(EndpointRef ep, OTNotifyUPP proc, void *context)
{
    ep->notify = proc;
    ep->ctx = context;
    return kOTNoError;
}
OSStatus OTSetSynchronous(EndpointRef ep) { ep->sync = 1; return 0; }
OSStatus OTSetAsynchronous(EndpointRef ep) { ep->sync = 0; return 0; }
OSStatus OTSetBlocking(EndpointRef ep) { ep->blocking = 1; return 0; }
OSStatus OTSetNonBlocking(EndpointRef ep) { ep->blocking = 0; return 0; }

void OTInitInetAddress(InetAddress *addr, InetPort port, InetHost host)
{
    addr->fAddressType = 2;
    addr->fPort = port;
    addr->fHost = host;
}

OSStatus OTInetGetInterfaceInfo(InetInterfaceInfo *info, long index)
{
    if (fake_fail_init == 2) return -1;
    if (index > 0 && fake_other_ip == 0) return -1;
    info->fAddress = index > 0 ? fake_other_ip : fake_local_ip;
    info->fNetmask = 0xFFFFFF00UL;
    info->fBroadcastAddr = 0x0A0000FFUL;
    return kOTNoError;
}

OTResult OTLook(EndpointRef ep)
{
    if (ep->pend & T_DISCONNECT) return T_DISCONNECT;
    if (ep->uderr) return T_UDERR;
    if (ep->nlisten) return T_LISTEN;
    if (ep->pend & T_CONNECT) return T_CONNECT;
    if (ep->nseg) return T_DATA;
    if (ep->pend & T_ORDREL) return T_ORDREL;
    return 0;
}

static void reset_conn(EndpointRef ep)
{
    ep->connected = ep->connecting = ep->accepting = 0;
    ep->nseg = 0;
    ep->pend = 0;
}

OSStatus OTConnect(EndpointRef ep, TCall *snd, TCall *rcv)
{
    const InetAddress *a = (const InetAddress *)(const void *)snd->addr.buf;
    (void)rcv;
    IN_POLL_MODE(ep);
    if ((ep->pend & (T_DISCONNECT | T_ORDREL)) || ep->nseg) return kOTLookErr;
    REQUIRE(ep->bound && !ep->connected && !ep->connecting);
    require_address(&snd->addr);
    fake_dials++;
    REQUIRE(a->fPort == 7354 && !snd->opt.len && !snd->udata.len);
    if (s_fail_connect) {
        s_fail_connect = 0;
        return kOTOutStateErr;
    }
    reset_conn(ep);
    ep->dead = ep->flow_blocked = 0;
    ep->txlen = ep->seen = 0;
    ep->orderly = ep->aborts = ep->peer_released = 0;
    ep->window = -1;
    ep->remote = a->fHost;
    ep->connecting = 1;
    return kOTNoDataErr;
}

OSStatus OTRcvConnect(EndpointRef ep, TCall *call)
{
    (void)call;
    if (!(ep->pend & T_CONNECT)) return kOTNoDataErr;
    ep->pend &= ~T_CONNECT;
    ep->connecting = 0;
    ep->connected = 1;
    return kOTNoError;
}

static int s_names[NEP];
static InetHost s_name_ip[NEP];
static int s_nnames;

OSStatus OTListen(EndpointRef ep, TCall *call)
{
    InetAddress *a = (InetAddress *)(void *)call->addr.buf;
    IN_POLL_MODE(ep);
    REQUIRE(ep->listener_qlen && call->addr.maxlen >= sizeof(InetAddress));
    if (ep->pend & T_DISCONNECT) return kOTLookErr;
    if (s_stuck || !ep->nlisten) return kOTNoDataErr;
    OTInitInetAddress(a, 4000, ep->listen_ip[0]);
    call->sequence = (long)ep->listen_ip[0];
    ep->nlisten--;
    memmove(ep->listen_ip, ep->listen_ip + 1,
            sizeof(ep->listen_ip[0]) * (size_t)ep->nlisten);
    if (s_abort_after_listen) {
        s_abort_after_listen = 0;
        ep->pend |= T_DISCONNECT;
    }
    return kOTNoError;
}

OSStatus OTAccept(EndpointRef listener, EndpointRef data, TCall *call)
{
    if (s_sync_fail) {
        s_sync_fail = 0;
        s_stuck = call->sequence;
        return kOTOutStateErr;
    }
    REQUIRE(!listener->sync);
    REQUIRE(data->bound && !data->connected && !data->connecting &&
            !data->listener_qlen);
    reset_conn(data);
    data->dead = data->flow_blocked = 0;
    data->txlen = data->seen = 0;
    data->orderly = data->aborts = data->peer_released = 0;
    data->window = -1;
    data->connected = 0;
    data->accepting = 1;
    s_last_ep = data;
    s_listener = listener;
    data->remote = (InetHost)call->sequence;
    {
        int i;
        for (i = 0; i < s_nnames; i++) {
            if (!s_names[i] && s_name_ip[i] == data->remote) {
                s_names[i] = (int)(data - s_ep) + 1;
                break;
            }
        }
    }
    return kOTNoError;
}

OTResult OTSnd(EndpointRef ep, void *buf, OTByteCount n, OTFlags flags)
{
    size_t take = n;
    (void)flags;
    IN_POLL_MODE(ep);
    if (ep->fail_send) {
        ep->fail_send = 0;
        return kOTOutStateErr;
    }
    if (ep->pend & (T_DISCONNECT | T_ORDREL)) return kOTLookErr;
    if (!ep->connected || ep->orderly) return kOTOutStateErr;
    REQUIRE(n > 0);
    if (ep->window >= 0 && (long)take > ep->window) take = (size_t)ep->window;
    if (ep->chunk && take > ep->chunk) take = ep->chunk;
    if (ep->dead) take = 0;
    if (take == 0) {
        ep->flow_blocked = 1;
        if (ep->godata_inline) {
            /* flow control lifts before the failed call returns */
            ep->godata_inline = 0;
            ep->flow_blocked = 0;
            ep->window = -1;
            notify(ep, T_GODATA);
        }
        return kOTFlowErr;
    }
    memcpy(ep->tx + ep->txlen, buf, take);
    ep->txlen += take;
    if (ep->window >= 0) ep->window -= (long)take;
    return (OTResult)take;
}

OTResult OTRcv(EndpointRef ep, void *buf, OTByteCount n, OTFlags *flags)
{
    size_t take;
    IN_POLL_MODE(ep);
    *flags = 0;
    if (ep->pend & T_DISCONNECT) return kOTLookErr;
    if (!ep->nseg) {
        ep->armed = 0;
        return (ep->pend & T_ORDREL) ? kOTLookErr : kOTNoDataErr;
    }
    take = ep->seglen[0];
    if (take > n) take = n;
    memcpy(buf, ep->seg[0], take);
    fake_note_rcv(buf, take);
    if (take < ep->seglen[0]) {
        memmove(ep->seg[0], ep->seg[0] + take, ep->seglen[0] - take);
        ep->seglen[0] -= take;
    } else {
        ep->nseg--;
        memmove(ep->seg[0], ep->seg[1], (size_t)ep->nseg * SEG);
        memmove(ep->seglen, ep->seglen + 1,
                sizeof(ep->seglen[0]) * (size_t)ep->nseg);
    }
    return (OTResult)take;
}

static int s_refusals;
int fake_refusals(void) { return s_refusals; }

OSStatus OTSndDisconnect(EndpointRef ep, TCall *call)
{
    if (ep->listener_qlen) {
        if (ep->pend & T_DISCONNECT) return kOTLookErr;
        s_refusals++;
        if (call && s_stuck && call->sequence == s_stuck) {
            s_stuck = 0;
            if (ep->nlisten) notify(ep, T_LISTEN);
        }
        return kOTNoError;
    }
    if (ep->connected) {
        if (ep->pend & (T_DISCONNECT | T_ORDREL)) return kOTLookErr;
        ep->aborts++;
        ep->txlen = ep->seen;
        if (!ep->sync) ep->aborting = 1;
        fake_released_at = fake_ticks;
        if (fake_ticks - s_udp_sent < s_udp_delay) fake_releases_over_writes++;
    } else if (!ep->connecting) {
        return kOTOutStateErr;
    }
    reset_conn(ep);
    return kOTNoError;
}
OSStatus OTRcvDisconnect(EndpointRef ep, TDiscon *d)
{
    if (d) d->reason = fake_dial_error;
    reset_conn(ep);
    return kOTNoError;
}
OSStatus OTSndOrderlyDisconnect(EndpointRef ep)
{
    if (s_no_orderly) return -3151; /* kOTNotSupportedErr */
    if (!ep->connected || ep->orderly) return kOTOutStateErr;
    ep->orderly = 1;
    if (ep->peer_released) ep->connected = 0;
    return kOTNoError;
}
OSStatus OTRcvOrderlyDisconnect(EndpointRef ep)
{
    ep->pend &= ~T_ORDREL;
    ep->peer_released = 1;
    if (ep->orderly) ep->connected = 0;
    return kOTNoError;
}

static int s_broadcasts;
OSStatus OTSndUData(EndpointRef ep, TUnitData *u)
{
    IN_POLL_MODE(ep);
    if (ep->uderr) return kOTLookErr;
    if (s_udp_flow) {
        s_udp_flow = 0;
        return kOTFlowErr;
    }
    require_address(&u->addr);
    s_udp_sent = fake_ticks;
    if (u->udata.len > 5 && (((const unsigned char *)u->udata.buf)[5] & 1) &&
        !memcmp(u->udata.buf, "PTLK", 4))
        fake_tick_hook = one_tick;
    if (((InetAddress *)u->addr.buf)->fHost == 0xFFFFFFFFUL) s_broadcasts++;
    REQUIRE(!u->opt.len && u->udata.buf && u->udata.len > 0 &&
            u->udata.len <= sizeof(s_last_udp));
    if (u->udata.buf && u->udata.len <= sizeof(s_last_udp)) {
        s_last_udp_len = u->udata.len;
        memcpy(s_last_udp, u->udata.buf, s_last_udp_len);
    }
    return kOTNoError;
}

OSStatus OTRcvUData(EndpointRef ep, TUnitData *u, OTFlags *flags)
{
    int i;
    InetAddress *a;
    IN_POLL_MODE(ep);
    REQUIRE(u->addr.maxlen >= sizeof(InetAddress) && !u->opt.maxlen &&
            u->udata.maxlen);
    *flags = 0;
    if (ep->uderr) return kOTLookErr;
    for (i = 0; i < s_nq; i++) {
        size_t n;
        if (s_q[i].port != ep->port) continue;
        /* As XTI: the sender comes with the first piece only, and T_MORE
           says there is more of this datagram to read. */
        u->addr.len = 0;
        if (s_q[i].off == 0) {
            a = (InetAddress *)(void *)u->addr.buf;
            OTInitInetAddress(a, 4000, s_q[i].ip);
            u->addr.len = sizeof(*a);
        }
        n = s_q[i].len - s_q[i].off;
        if (n > u->udata.maxlen) n = u->udata.maxlen;
        memcpy(u->udata.buf, s_q[i].d + s_q[i].off, n);
        u->udata.len = (OTByteCount)n;
        s_q[i].off += n;
        if (s_q[i].off < s_q[i].len) {
            *flags = T_MORE;
            return kOTNoError;
        }
        memmove(s_q + i, s_q + i + 1, sizeof(Dgram) * (size_t)(s_nq - i - 1));
        s_nq--;
        return kOTNoError;
    }
    ep->armed = 0;
    return kOTNoDataErr;
}

OSStatus OTRcvUDErr(EndpointRef ep, TUDErr *e)
{
    (void)e;
    if (!ep->uderr) return kOTNoDataErr;
    ep->uderr = 0;
    return kOTNoError;
}

SInt8 OTAtomicAdd8(SInt32 toAdd, SInt8 *dest) { return *dest = (SInt8)(*dest + toAdd); }
void OTAtomicSetBit(UInt8 *b, unsigned long bit) { *b |= (UInt8)(1u << bit); }
int OTAtomicClearBit(UInt8 *b, unsigned long bit)
{
    int was = (*b >> bit) & 1;
    *b &= (UInt8)~(1u << bit);
    return was;
}
int OTAtomicTestBit(UInt8 *b, unsigned long bit)
{
    return (*b >> bit) & 1;
}

/* ---- script ---- */

static EndpointRef listener(void)
{
    int i;
    for (i = 0; i < NEP; i++)
        if (s_ep[i].used && s_ep[i].listener_qlen) return &s_ep[i];
    return NULL;
}

static EndpointRef udp_on(int port)
{
    int i;
    for (i = 0; i < NEP; i++)
        if (s_ep[i].used && s_ep[i].udp && s_ep[i].port == port) return &s_ep[i];
    return NULL;
}

/* The connection index of an incoming call is only known after the SDK
   accepts it, so it is named by the address: ip's endpoint. */
static EndpointRef conn(int c)
{
    int i;
    if (s_names[c]) return &s_ep[s_names[c] - 1];
    for (i = 0; i < NEP; i++) {
        if (s_ep[i].used && !s_ep[i].udp && !s_ep[i].listener_qlen &&
            (s_ep[i].connected || s_ep[i].connecting) &&
            s_ep[i].remote == s_name_ip[c]) {
            s_names[c] = i + 1;
            return &s_ep[i];
        }
    }
    return NULL;
}

/* conn() for an endpoint that may no longer be connected. */
static EndpointRef conn_any(int c)
{
    EndpointRef ep = conn(c);
    return ep;
}

int fake_incoming_at_bind(unsigned long ip)
{
    s_early_call = (InetHost)ip;
    s_name_ip[s_nnames] = (InetHost)ip;
    s_names[s_nnames] = 0;
    return s_nnames++;
}

int fake_incoming(unsigned long ip)
{
    EndpointRef l = listener();
    if (!l) return -1;
    l->listen_ip[l->nlisten++] = (InetHost)ip;
    s_name_ip[s_nnames] = (InetHost)ip;
    s_names[s_nnames] = 0;
    notify(l, T_LISTEN);
    return s_nnames++;
}

int fake_dialed(unsigned long ip)
{
    int i;
    for (i = 0; i < NEP; i++) {
        if (s_ep[i].used && s_ep[i].connecting && s_ep[i].remote == ip) {
            s_name_ip[s_nnames] = (InetHost)ip;
            s_names[s_nnames] = i + 1;
            return s_nnames++;
        }
    }
    return -1;
}

int fake_callers_speak;

static void ep_feed(EndpointRef ep, const void *data, size_t len);

void fake_dial_result(int c, int ok)
{
    EndpointRef ep = conn(c);
    if (ok) {
        ep->pend |= T_CONNECT;
        notify(ep, T_CONNECT);
        if (fake_callers_speak) ep_feed(ep, "\0\0\376\0", 4);
    } else {
        ep->pend |= T_DISCONNECT;
        notify(ep, T_DISCONNECT);
    }
}


void fake_close(int c, int orderly)
{
    EndpointRef ep = conn(c);
    ep->pend |= orderly ? T_ORDREL : T_DISCONNECT;
    notify(ep, orderly ? T_ORDREL : T_DISCONNECT);
}

int fake_open_handles(void)
{
    int i, n = s_ot_open + fake_upps;
    for (i = 0; i < NEP; i++) n += s_ep[i].used;
    return n;
}

size_t fake_sent(int c, unsigned char *out, size_t cap)
{
    EndpointRef ep = conn(c);
    size_t n;
    if (!ep) return 0;
    n = ep->txlen < cap ? ep->txlen : cap;
    memcpy(out, ep->tx, n);
    return n;
}

void fake_set_window(int c, long bytes)
{
    EndpointRef ep = conn(c);
    ep->window = bytes;
}
OTResult OTGetEndpointState(EndpointRef ep)
{
    return ep->connected ? T_DATAXFER : T_IDLE;
}
void fake_udp_flow(void) { s_udp_flow = 1; }
void fake_fail_accept(void) { s_fail_accept = 1; }
void fake_fail_accept_sync(void) { s_sync_fail = 1; }
void fake_accept_cookie_listener(void) { s_cookie = COOKIE_LISTENER; }
void fake_accept_cookie_opaque(void) { s_cookie = COOKIE_OPAQUE; }
void fake_fail_bind(void) { s_fail_bind = kOTOutStateErr; }
void fake_port_taken(void) { s_fail_bind = kOTAddressBusyErr; }
void fake_port_lingers(void) { s_lingers = 1; }
void fake_port_held(int on) { s_held = on; }
void fake_bind_elsewhere(int on) { s_elsewhere = on; }
void fake_refuse_option(int on) { s_refuse_option = on; }
void fake_fail_connect(void) { s_fail_connect = 1; }
void fake_fail_send(int c) { conn(c)->fail_send = 1; }
size_t fake_udp_last(unsigned char *out, size_t cap)
{
    size_t n = s_last_udp_len < cap ? s_last_udp_len : cap;
    memcpy(out, s_last_udp, n);
    return n;
}
int fake_opens(void) { return s_opens; }
int fake_unbound(void)
{
    int i, n = 0;
    for (i = 0; i < NEP; i++) n += s_ep[i].used && s_ep[i].unbound;
    return n;
}
void fake_udp_stall(int on) { (void)on; }
void fake_udp_stall_for(unsigned long ticks) { s_udp_delay = ticks; }
int fake_udp_writes(int broadcast) { return broadcast ? s_broadcasts : 0; }
int fake_closed_orderly(int c) { return conn_any(c)->orderly; }
int fake_aborted(int c) { return conn_any(c)->aborts; }
/* an abort that was not over when the call returned */
int fake_abort_pending(int c) { return conn_any(c)->aborting; }
void fake_no_orderly_release(void) { s_no_orderly = 1; }
void fake_set_peer_dead(int c) { conn(c)->dead = 1; }
size_t fake_unread(int c)
{
    EndpointRef ep = conn(c);
    size_t n = 0;
    int i;
    if (!ep) return 0;
    for (i = 0; i < ep->nseg; i++) n += ep->seglen[i];
    return n;
}

void fake_godata_during_flow_err(int c) { conn(c)->godata_inline = 1; }

void fake_hang_accept(void) { s_hang_accept = 1; }

/* What a failed T_ACCEPTCOMPLETE carries: the accepting endpoint or the
   listener (Apple describes both), or what OS 9.2.2 gave for successful
   accepts: one constant pointer to neither, its 4th long the listener. */
static void accept_error(EndpointRef ep)
{
    static const void *opaque[4];
    void *cookie = ep;

    if (s_cookie == COOKIE_LISTENER) {
        cookie = s_listener;
    } else if (s_cookie == COOKIE_OPAQUE) {
        opaque[3] = s_listener;
        cookie = (void *)opaque;
    }
    notify_of(s_listener, T_ACCEPTCOMPLETE, -3155, cookie);
}

void fake_late_accept_error(int hung)
{
    accept_error(hung ? s_hung_ep : s_last_ep);
}

static void ep_feed(EndpointRef ep, const void *data, size_t len)
{
    const unsigned char *p = (const unsigned char *)data;
    while (len > 0 && ep->nseg < NSEG) {
        size_t n = len > SEG ? SEG : len;
        memcpy(ep->seg[ep->nseg], p, n);
        ep->seglen[ep->nseg++] = n;
        p += n;
        len -= n;
    }
    if (!ep->armed) {
        ep->armed = 1;
        notify(ep, T_DATA);
    }
}

void fake_feed(int c, const void *data, size_t len)
{
    ep_feed(conn(c), data, len);
}

void fake_advance(void)
{
    int i, failed = 0;
    for (i = 0; i < NEP; i++) {
        EndpointRef ep = &s_ep[i];
        if (!ep->dead) ep->seen = ep->txlen;
        ep->aborting = 0;
        if (ep->used && ep->accepting && !failed) {
            ep->accepting = 0;
            if (s_hang_accept) {
                s_hang_accept = 0;
                s_stuck = (long)ep->remote;
                s_hung_ep = ep;
            } else if (s_fail_accept) {
                s_fail_accept = 0;
                failed = 1;
                s_stuck = (long)ep->remote;
                accept_error(ep);
            } else {
                ep->connected = 1;
                notify(ep, T_PASSCON);
                if (fake_callers_speak) ep_feed(ep, "\0\0\376\0", 4);
            }
        }
        if (ep->used && ep->flow_blocked && !ep->dead && ep->window != 0) {
            ep->flow_blocked = 0;
            notify(ep, T_GODATA);
        }
    }
}

void fake_udp(int port, const void *data, size_t len, unsigned long ip)
{
    EndpointRef ep = udp_on(port);
    Dgram *d;
    if (s_nq >= NUDP || len > sizeof(d->d)) return;
    d = &s_q[s_nq++];
    d->off = 0;
    d->port = port;
    d->len = len;
    d->ip = (InetHost)ip;
    memcpy(d->d, data, len);
    if (ep && !ep->armed) {
        ep->armed = 1;
        notify(ep, T_DATA);
    }
}

int fake_udp_pending(int port)
{
    int i, n = 0;
    for (i = 0; i < s_nq; i++) n += (s_q[i].port == port);
    return n;
}

void fake_abort_after_listen(void) { s_abort_after_listen = 1; }

void fake_listener_abort(int noticed)
{
    EndpointRef l = listener();
    l->pend |= T_DISCONNECT;
    if (noticed) notify(l, T_DISCONNECT);
}

int fake_listener_pending(void) { return (listener()->pend != 0); }
int fake_listener_queued(void) { return listener()->nlisten; }

void fake_udp_error(int port)
{
    EndpointRef ep = udp_on(port);
    ep->uderr = 1;
    notify(ep, T_UDERR);
}

void fake_set_chunk(int c, size_t most) { conn(c)->chunk = most; }
int fake_bind_tries(void) { return s_bind_tries; }
int fake_rebinds(void) { return s_rebinds; }
void fake_bad_confirm(int c) { notify(conn(c), T_CONNECT); }
int fake_udp_error_pending(int port) { return udp_on(port)->uderr; }
