/*
 * pt_ot.c -- Open Transport platform backend
 *
 * Notifier sets volatile flags only; processing happens in poll.
 * Uses tilisten,tcp for concurrent accept handling.
 *
 * Built for PPC and 68040/68030 Macs with System 7.6.1 to 9, and for
 * Carbon (CarbonLib, Mac OS 8.6 to 9).
 */

#include "pt_internal.h"  /* IWYU pragma: keep: used under the #ifdef */
#include "../mac/pt_mac.h"

#ifdef PT_PLATFORM_OT

#include <ConditionalMacros.h>   /* TARGET_API_MAC_CARBON */

/*
 * Carbon (CarbonLib on Mac OS 8.6 to 9, not Mac OS X) OT: with
 * OTCARBONAPPLICATION the header keeps
 * the *InContext macros but supplies the client context for us, so the
 * call sites below stay identical to the classic ones and we do NOT undo
 * the redirects.  Must be defined before including <OpenTransport.h>.
 */
#if TARGET_API_MAC_CARBON
#define OTCARBONAPPLICATION 1
#endif

#include <OpenTransport.h>
#include <OpenTransportProviders.h>

#if !TARGET_API_MAC_CARBON
/*
 * Classic 68k/PPC OT: Retro68 import libraries export the non-InContext
 * symbols (OTOpenEndpoint, InitOpenTransport, CloseOpenTransport) but the
 * header #defines those names as macros that expand to the InContext
 * variants, which don't exist in the import libs.  Undo the redirects
 * so we can call the real library symbols directly.
 */
#undef OTOpenEndpoint
#undef InitOpenTransport
#undef CloseOpenTransport
#endif

/* ------------------------------------------------------------------ */
/* Constants                                                           */
/* ------------------------------------------------------------------ */

#define OT_TCP_QLEN         4
#define OT_ACCEPT_MAX       OT_TCP_QLEN     /* callers answered per poll */
#define OT_MAX_ENDPOINTS    (PT_MAC_MAX_PEERS + 1)
#define UDP_DRAIN_MAX       32      /* datagrams/errors per socket per poll */

#ifndef PT_ROUND_WINDOW
#define PT_ROUND_WINDOW()   ((void)0)
#endif

#define CLOSING_DRAIN_MAX   8       /* events consumed per step */

/* Event flag bit indices for OTAtomicSetBit/ClearBit (0-7 per byte).
   OTAtomic* functions are in Table C-1: safe at hardware interrupt time. */
#define EVT_BIT_DATA        0
#define EVT_BIT_DISCONNECT  1
#define EVT_BIT_ORDREL      2
#define EVT_BIT_CONNECT     3
#define EVT_BIT_LISTEN      4
#define EVT_BIT_PASSCON     5
#define EVT_BIT_ACCEPTFAIL  6       /* the endpoint the accept was for */

#define END_BITS            ((1 << EVT_BIT_DISCONNECT) | (1 << EVT_BIT_ORDREL))

/* UDP uses same bit index */
#define EVT_BIT_UDP_DATA    0

/* ------------------------------------------------------------------ */
/* Per-endpoint state                                                  */
/* ------------------------------------------------------------------ */

typedef struct {
    EndpointRef     ep;
    volatile UInt8  flags;
    PT_Link         link;
    const PT_Wake  *wake;       /* the notifier ends the program's sleep */
    UInt8           ending;     /* END_BITS seen before this round's UDP */
    unsigned char   sent_release, got_release;
    unsigned long   accept_ip;  /* these three while PT_LINK_ACCEPTING */
    unsigned long   accept_since;
    long            accept_seq; /* the call, to refuse it if the accept fails */
} OTEndpointSlot;

typedef struct {
    EndpointRef     ep;
    volatile UInt8  flags;
    const PT_Wake  *wake;
} OTUDPSlot;

/* ------------------------------------------------------------------ */
/* Platform state                                                      */
/* ------------------------------------------------------------------ */

typedef struct {
    /* Listener endpoint (tilisten,tcp) */
    EndpointRef     listener_ep;
    volatile UInt8  listener_flags;
    PT_Wake         wake;
    SInt8           lost_accepts;   /* failures that named only the listener */
    SInt8           overdue_accepts; /* timed out, may still report that */
    unsigned long   overdue_at;     /* when the last of them did */

    /* Per-peer TCP endpoints for data transfer */
    OTEndpointSlot  tcp_eps[OT_MAX_ENDPOINTS];
    unsigned long   healed_at;  /* last try at the unbound ones */

    /* UDP endpoints */
    OTUDPSlot       discovery_udp;
    OTUDPSlot       message_udp;

    /* UPP handles (must be disposed on shutdown) */
    OTNotifyUPP     listener_upp;
    OTNotifyUPP     tcp_upp;
    OTNotifyUPP     udp_upp;

    /* Event-iterator state (next_event) */
    int             ev_cursor;   /* next TCP endpoint; 0 starts a round */
    int             open;       /* between PT_Init and PT_Shutdown */
    OSStatus        bind_err;   /* why the last port was not had */
} OTState;

static OTState g_ot;

/* ------------------------------------------------------------------ */
/* Notifier callbacks (deferred task time -- set flags only)            */
/* ------------------------------------------------------------------ */

/* T_ACCEPTCOMPLETE goes to the listener's notifier.  Its cookie is described
   as the accepting endpoint and, under OTAccept, as the listener.  On OS 9.2.2
   (emulated) successful accepts gave neither: one constant pointer for every
   one, its 4th long the listener.  No failure has been seen.  So a failure
   whose cookie is no accepting endpoint is taken to name only the listener:
   service_accepting works out which accept it was.  The cookie is only ever
   compared, never read through. */
static void accept_failed(OTState *st, const void *cookie)
{
    int i;
    for (i = 0; i < OT_MAX_ENDPOINTS; i++) {   /* mull-ignore: cxx_lt_to_le, one past is no endpoint */
        if (st->tcp_eps[i].link.state == PT_LINK_ACCEPTING &&
            st->tcp_eps[i].ep == (EndpointRef)cookie) {
            OTAtomicSetBit((UInt8 *)&st->tcp_eps[i].flags,
                           EVT_BIT_ACCEPTFAIL);
            return;
        }
    }
    OTAtomicAdd8(1, &st->lost_accepts);
}

static pascal void listener_notifier(void *context, OTEventCode code,
                                     OTResult result, void *cookie)
{
    OTState *st = (OTState *)context;

    if (code == T_ACCEPTCOMPLETE && result != kOTNoError) {
        accept_failed(st, cookie);
    } else if (code == T_LISTEN) {
        OTAtomicSetBit((UInt8 *)&st->listener_flags, EVT_BIT_LISTEN);
    } else if (code == T_DISCONNECT) {
        /* A queued connection was aborted before we accepted it.
         * Must track this so service_listener can take it (OTRcvDisconnect) --
         * OT won't deliver new T_LISTEN events while T_DISCONNECT is
         * pending on the listener (per XTI state machine rules). */
        OTAtomicSetBit((UInt8 *)&st->listener_flags, EVT_BIT_DISCONNECT);
    }
    pt_mac_wake(&st->wake);
}

static pascal void tcp_notifier(void *context, OTEventCode code,
                                OTResult result, void *cookie)
{
    OTEndpointSlot *slot = (OTEndpointSlot *)context;
    (void)result; (void)cookie;

    switch (code) {
    case T_DATA:
        OTAtomicSetBit((UInt8 *)&slot->flags, EVT_BIT_DATA);
        break;
    case T_DISCONNECT:
        OTAtomicSetBit((UInt8 *)&slot->flags, EVT_BIT_DISCONNECT);
        break;
    case T_ORDREL:
        OTAtomicSetBit((UInt8 *)&slot->flags, EVT_BIT_ORDREL);
        break;
    case T_CONNECT:
        OTAtomicSetBit((UInt8 *)&slot->flags, EVT_BIT_CONNECT);
        break;
    case T_PASSCON:
        OTAtomicSetBit((UInt8 *)&slot->flags, EVT_BIT_PASSCON);   /* mull-ignore: cxx_remove_void_call, finish_accept asks the state too */
        break;
    default:
        return;
    }
    pt_mac_wake(slot->wake);
}

static pascal void udp_notifier(void *context, OTEventCode code,
                                OTResult result, void *cookie)
{
    OTUDPSlot *slot = (OTUDPSlot *)context;
    (void)result; (void)cookie;

    /* A unit data error (ICMP reply to an earlier send) blocks the
       endpoint until consumed, so it wakes the poll too. */
    if (code == T_DATA || code == T_UDERR) {
        OTAtomicSetBit((UInt8 *)&slot->flags, EVT_BIT_UDP_DATA);
        pt_mac_wake(slot->wake);
    }
}

/* ------------------------------------------------------------------ */
/* Helpers                                                             */
/* ------------------------------------------------------------------ */

/* Drain all pending events from an endpoint so it's clean for reuse.
   OT refuses OTConnect/OTSndDisconnect with kOTLookErr (-3155) if
   events are pending.  Must consume them before reusing the endpoint. */
static void drain_endpoint_events(EndpointRef ep)
{
    OTResult look;
    int safety = 10;   /* mull-ignore: cxx_init_const, any few will do */

    while (safety-- > 0) {   /* mull-ignore: cxx_gt_to_ge, only a bound for an endpoint that never goes quiet */
        look = OTLook(ep);
        switch (look) {
        case T_DISCONNECT:
            OTRcvDisconnect(ep, NULL);
            CLOG_DEBUG("Drained T_DISCONNECT from endpoint");
            break;
        case T_ORDREL:
            OTRcvOrderlyDisconnect(ep);
            CLOG_DEBUG("Drained T_ORDREL from endpoint");
            break;
        case T_CONNECT:
            OTRcvConnect(ep, NULL);   /* mull-ignore: cxx_replace_scalar_call, the abort or rebind clears it too */
            CLOG_DEBUG("Drained T_CONNECT from endpoint");
            break;
        case T_DATA:
        case T_EXDATA:
            {
                unsigned char junk[256];
                OTFlags fl;
                OTRcv(ep, junk, sizeof(junk), &fl);
            }
            CLOG_DEBUG("Drained pending data from endpoint");
            break;
        default:
            return;
        }
    }
    CLOG_DEBUG("Endpoint drain hit safety limit, events may remain (last=%ld)",
               (long)OTLook(ep));
}

/* A buffer for a call to read.  Only a call that fills one in reads maxlen. */
static void net_buf(TNetbuf *b, void *buf, size_t len)
{
    b->maxlen = (OTByteCount)len;   /* mull-ignore: cxx_assign_const, a datagram too long is turned down below */
    b->len = (OTByteCount)len;
    b->buf = (unsigned char *)buf;
}

/* Reset an endpoint to T_IDLE for reuse: unbind then rebind with an
   ephemeral port.  One that will not rebind is kept and tried again: no
   endpoint is opened after PT_Init. */
static OSStatus reset_endpoint(OTEndpointSlot *slot)
{
    InetAddress addr;
    TBind req;
    OSStatus err;

    OTSetSynchronous(slot->ep);
    OTSetBlocking(slot->ep);   /* mull-ignore: cxx_replace_scalar_call, these synchronous calls wait for nothing either way */
    OTUnbind(slot->ep);

    OTInitInetAddress(&addr, 0, 0);
    net_buf(&req.addr, &addr, sizeof(addr));
    req.qlen = 0;

    err = OTBind(slot->ep, &req, NULL);
    if (err != kOTNoError) {
        CLOG_DEBUG("OTBind failed on reset (%d), will retry", (int)err);
        pt_link_to(&slot->link, PT_LINK_BROKEN);
    } else {
        OTSetAsynchronous(slot->ep);
        OTSetNonBlocking(slot->ep);
        pt_link_to(&slot->link, PT_LINK_FREE);
    }

    slot->sent_release = slot->got_release = 0;
    return err;
}

static void reset_link(EndpointRef ep)
{
    /* OTSndDisconnect returns kOTLookErr, and resets nothing, if events are
       pending */
    drain_endpoint_events(ep);
    /* Synchronous, so the abort is over before the endpoint is unbound or
       closed: an OTUnbind overtaking it fails and costs the endpoint. */
    OTSetSynchronous(ep);
    OTSetBlocking(ep);   /* mull-ignore: cxx_replace_scalar_call, these synchronous calls wait for nothing either way */
    OTSndDisconnect(ep, NULL);
}

/* Abortive close: unsent data may be lost. */
static void abort_endpoint(OTEndpointSlot *slot)
{
    reset_link(slot->ep);
    reset_endpoint(slot);
}

/* One non-blocking step of an orderly close: send what is left, release our
   side and wait for the peer's release. */
static void closing_step(OTEndpointSlot *slot)
{
    const unsigned char *buf;
    size_t run;
    OTResult res;
    int n;

    for (n = 0; n < CLOSING_DRAIN_MAX; n++) {
        res = OTLook(slot->ep);
        if (res == T_DISCONNECT) {
            OTRcvDisconnect(slot->ep, NULL);
            reset_endpoint(slot);   /* mull-ignore: cxx_replace_scalar_call, else the release below fails and resets it */
            return;
        }
        if (res == T_ORDREL) {
            OTRcvOrderlyDisconnect(slot->ep);
            slot->got_release = 1;
        } else if (res == T_DATA) {
            unsigned char junk[256];
            OTFlags fl;
            OTRcv(slot->ep, junk, sizeof(junk), &fl);
        } else {
            break;
        }
    }

    if (!slot->sent_release) {
        while ((run = pt_parting_next(&slot->link.parting, &buf)) > 0) {
            res = OTSnd(slot->ep, (void *)buf, (OTByteCount)run, 0);
            if (res == 0 || res == kOTFlowErr || res == kOTLookErr) return;
            if (res < 0) {   /* mull-ignore: cxx_lt_to_le, 0 has just left */
                abort_endpoint(slot);
                return;
            }
            pt_parting_took(&slot->link.parting, (size_t)res);
        }
        pt_parting_release(&slot->link.parting);     /* all of it is taken */
        res = OTSndOrderlyDisconnect(slot->ep);
        if (res == kOTLookErr || res == kOTFlowErr) return;
        if (res != kOTNoError) {
            /* no orderly release on this endpoint */
            abort_endpoint(slot);
            return;
        }
        slot->sent_release = 1;
    }

    if (slot->got_release) reset_endpoint(slot);
}

static PT_Link *ep_link(int i)
{
    OTEndpointSlot *slot = &g_ot.tcp_eps[i];
    return slot->ep != kOTInvalidEndpointRef ? &slot->link : NULL;
}

static void abort_ep(int i)
{
    abort_endpoint(&g_ot.tcp_eps[i]);
}

static void step_ep(int i)
{
    closing_step(&g_ot.tcp_eps[i]);
}

static const PT_LinkPool g_eps = {
    OT_MAX_ENDPOINTS, ep_link, abort_ep, step_ep
};

/* A call we could not accept stays outstanding, and holds back later ones,
   until it is refused.  One already gone is refused harmlessly. */
static void refuse_call(long sequence)
{
    TCall call;

    memset(&call, 0, sizeof(call));
    call.sequence = sequence;
    if (OTSndDisconnect(g_ot.listener_ep, &call) == kOTLookErr) {
        drain_endpoint_events(g_ot.listener_ep);
        OTSndDisconnect(g_ot.listener_ep, &call);
    }
}

/* Give up an accept that has not connected, if it is over. */
static void check_accept(const PT_Context_Internal *ctx, OTEndpointSlot *slot)
{
    if (OTAtomicTestBit((UInt8 *)&slot->flags, EVT_BIT_ACCEPTFAIL)) {
        refuse_call(slot->accept_seq);
    } else if (OTAtomicTestBit((UInt8 *)&slot->flags, EVT_BIT_DISCONNECT) ||
               pt_age(&slot->accept_since, ctx->current_time) >=
                   PT_TCP_TIMEOUT) {   /* mull-ignore: cxx_ge_to_gt, a tick either way */
        /* it may be the one a failure meant, or one may still come */
        if (g_ot.lost_accepts > 0) {
            OTAtomicAdd8(-1, &g_ot.lost_accepts);
        } else {
            g_ot.overdue_accepts++;
            g_ot.overdue_at = ctx->current_time;
        }
        refuse_call(slot->accept_seq);
    } else {
        return;
    }
    abort_endpoint(slot);
}

/* With an asynchronous listener OTAccept only starts the accept; the
   connection is on the data endpoint at T_PASSCON. */
static void finish_accept(PT_Context_Internal *ctx, OTEndpointSlot *slot)
{
    PT_PlatformPeer ppeer;
    PT_Peer_Internal *adopted;
    int connected;

    /* two sources of one fact: either will do */
    /* mull-off: cxx_replace_scalar_call */
    connected = OTAtomicTestBit((UInt8 *)&slot->flags, EVT_BIT_PASSCON) ||
                OTGetEndpointState(slot->ep) == T_DATAXFER;
    /* mull-on */
    if (!connected) {
        check_accept(ctx, slot);
        return;
    }

    memset(&ppeer, 0, sizeof(ppeer));
    ppeer.endpoint = slot;
    pt_link_to(&slot->link, PT_LINK_OPEN);

    adopted = pt_handle_incoming_connection(ctx, slot->accept_ip, &ppeer);

    /* Did a peer take this endpoint (and keep it)? */
    if (adopted && adopted->platform_peer.endpoint == slot) {
        slot->link.owner = adopted;
    }
    /* one on_connected has already disconnected is closing by itself */
    if (!slot->link.owner && slot->link.state == PT_LINK_OPEN) {
        /* No room in peer table -- disconnect */
        abort_endpoint(slot);
    }
}

/* Lets a listener bind while the last program's links still linger on its
   port: without it, a program started soon after one that closed a link is
   refused for a minute or so.  Another program that is listening still keeps
   the port. */
static void reuse_address(EndpointRef ep)
{
    unsigned long buf[(kOTFourByteOptionSize + 3) / 4];
    TOption *opt = (TOption *)buf;
    TOptMgmt call;
    OSStatus err;

    opt->len = kOTFourByteOptionSize;
    opt->level = INET_IP;
    opt->name = IP_REUSEADDR;
    opt->status = 0;
    opt->value[0] = T_YES;
    call.opt.buf = (unsigned char *)buf;
    call.opt.len = opt->len;
    call.opt.maxlen = sizeof(buf);
    call.flags = T_NEGOTIATE;

    err = OTOptionManagement(ep, &call, &call);
    if (err != kOTNoError || opt->status != T_SUCCESS) {
        CLOG_WARN("Address reuse refused: %d, status %ld", (int)err,
                  (long)opt->status);
    }
}

/* OTBind, and for a listener a check that it got the port asked for: OT may
   give a busy one's caller another, which nobody would dial. */
static OSStatus bind_port(EndpointRef ep, InetPort port, OTQLen qlen)
{
    InetAddress addr, got;
    TBind req, ret;
    OSStatus err;

    OTInitInetAddress(&addr, port, 0);
    net_buf(&req.addr, &addr, sizeof(addr));
    req.qlen = qlen;
    if (!qlen) return OTBind(ep, &req, NULL);

    reuse_address(ep);
    net_buf(&ret.addr, &got, sizeof(got));
    err = OTBind(ep, &req, &ret);
    if (err == kOTNoError && got.fPort != port) err = kOTAddressBusyErr;
    return err;
}

/* An endpoint given its notifier and bound while still synchronous (OTBind
   must complete before use; port 0 is any), then switched to asynchronous
   and non-blocking.  qlen above 0 makes it a listener. */
static EndpointRef create_endpoint(const char *name, InetPort port,
                                   OTQLen qlen, OTNotifyUPP notifyUPP,
                                   void *context)
{
    EndpointRef ep;
    OSStatus err;
    OTConfigurationRef config;

    config = OTCreateConfiguration(name);
    if (!config) return kOTInvalidEndpointRef;

    ep = OTOpenEndpoint(config, 0, NULL, &err);
    if (err != kOTNoError || ep == kOTInvalidEndpointRef) {
        CLOG_ERR("Failed to open %s, port %u: %d", name, (unsigned)port,
                 (int)err);
        return kOTInvalidEndpointRef;
    }

    /* notifier first: what arrives as the port is bound is raised once */
    err = OTInstallNotifier(ep, notifyUPP, context);
    if (err == kOTNoError) {
        err = bind_port(ep, port, qlen);
    }
    if (err != kOTNoError) {
        CLOG_ERR("Failed to set up %s, port %u: %d", name, (unsigned)port,
                 (int)err);
        g_ot.bind_err = err;
        OTCloseProvider(ep);
        return kOTInvalidEndpointRef;
    }
    OTSetAsynchronous(ep);
    OTSetNonBlocking(ep);

    return ep;
}

/* ------------------------------------------------------------------ */
/* PT_PlatformOps implementation                                       */
/* ------------------------------------------------------------------ */

static int create_upps(void)
{
    g_ot.listener_upp = NewOTNotifyUPP(listener_notifier);
    g_ot.tcp_upp = NewOTNotifyUPP(tcp_notifier);
    g_ot.udp_upp = NewOTNotifyUPP(udp_notifier);
    return g_ot.listener_upp && g_ot.tcp_upp && g_ot.udp_upp;
}

/* The data endpoints: one per peer and a spare so a restarted peer can get
   back in.  Returns how many opened; *wanted says how many were asked for.
   Each is bound synchronously inside create_endpoint. */
static int open_tcp_pool(const PT_Context_Internal *ctx, int *wanted)
{
    int i;
    int count = ctx->max_links + 1;

    *wanted = count;
    for (i = 0; i < count; i++) {
        g_ot.tcp_eps[i].ep = create_endpoint("tcp", 0, 0,
            g_ot.tcp_upp, &g_ot.tcp_eps[i]);
        if (g_ot.tcp_eps[i].ep == kOTInvalidEndpointRef) break;
    }
    return i;
}

static void close_endpoint(EndpointRef *ep)
{
    if (*ep != kOTInvalidEndpointRef) {
        OTCloseProvider(*ep);
        *ep = kOTInvalidEndpointRef;
    }
}

static void dispose_upp(OTNotifyUPP *upp)
{
    if (*upp) {
        DisposeOTNotifyUPP(*upp);
        *upp = NULL;
    }
}

/* Close whatever is open: after a failed ot_init, however far it got, and
   at shutdown. */
static void release_all(void)
{
    int i;

    close_endpoint(&g_ot.message_udp.ep);
    close_endpoint(&g_ot.discovery_udp.ep);
    for (i = 0; i < OT_MAX_ENDPOINTS; i++) {   /* mull-ignore: cxx_lt_to_le, one past is no endpoint */
        close_endpoint(&g_ot.tcp_eps[i].ep);
    }
    close_endpoint(&g_ot.listener_ep);
    dispose_upp(&g_ot.listener_upp);
    dispose_upp(&g_ot.tcp_upp);
    dispose_upp(&g_ot.udp_upp);
    CloseOpenTransport();
}

/* The discovery (7353) and message (7355) endpoints: 1 if both opened. */
static int open_udp_endpoints(void)
{
    g_ot.discovery_udp.ep = create_endpoint(
        "udp", PT_DISCOVERY_PORT, 0, g_ot.udp_upp, &g_ot.discovery_udp);
    if (g_ot.discovery_udp.ep == kOTInvalidEndpointRef) {
        CLOG_ERR("Failed to create discovery UDP endpoint");
        return 0;
    }
    g_ot.message_udp.ep = create_endpoint(
        "udp", PT_UDP_MSG_PORT, 0, g_ot.udp_upp, &g_ot.message_udp);
    if (g_ot.message_udp.ep == kOTInvalidEndpointRef) {
        CLOG_ERR("Failed to create message UDP endpoint");
        return 0;
    }
    return 1;
}

/* ------------------------------------------------------------------ */

static PT_Status ot_init(PT_Context_Internal *ctx)
{
    OSStatus err;
    int i;
    int count;
    InetInterfaceInfo info;
    PT_Status status = PT_ERR_INIT;

    if (g_ot.open) {
        CLOG_ERR("%s", PT_RUNNING_TEXT);
        return PT_ERR_ALREADY_RUNNING;
    }

    /* every endpoint invalid (kOTInvalidEndpointRef is 0), every link free */
    memset(&g_ot, 0, sizeof(g_ot));

    /* Initialize Open Transport */
    err = InitOpenTransport();
    if (err != kOTNoError) {
        CLOG_ERR("Failed to init Open Transport: %d", (int)err);
        return PT_ERR_NO_NETWORK;
    }

    /* Get local IP */
    err = OTInetGetInterfaceInfo(&info, kDefaultInetInterface);
    if (err != kOTNoError) {
        CLOG_ERR("Failed to get interface info: %d", (int)err);
        CloseOpenTransport();
        return PT_ERR_NO_NETWORK;
    }
    ctx->local_ip = (unsigned long)info.fAddress;

    pt_mac_wake_init(&g_ot.wake);
    for (i = 0; i < OT_MAX_ENDPOINTS; i++) {   /* mull-ignore: cxx_lt_to_le, one past is no endpoint */
        g_ot.tcp_eps[i].wake = &g_ot.wake;
    }
    g_ot.discovery_udp.wake = &g_ot.wake;
    g_ot.message_udp.wake = &g_ot.wake;

    if (!create_upps()) {
        CLOG_ERR("Failed to create OT UPPs (OOM)");
        status = PT_ERR_NO_MEMORY;
        goto fail;
    }
    /* release_all closes whatever did open */
    g_ot.listener_ep = create_endpoint("tilisten,tcp", PT_TCP_PORT,
                                       OT_TCP_QLEN, g_ot.listener_upp,
                                       &g_ot);
    if (g_ot.listener_ep == kOTInvalidEndpointRef) goto fail;

    i = open_tcp_pool(ctx, &count);
    if (i == 0) {
        CLOG_ERR("No TCP endpoints");
        goto fail;
    }
    if (i < count) CLOG_WARN("Only %d of %d TCP endpoints", i, count);

    if (!open_udp_endpoints()) goto fail;


    CLOG_INFO("Open Transport initialized (IP: %lu.%lu.%lu.%lu)",
              (ctx->local_ip >> 24) & 0xFF,
              (ctx->local_ip >> 16) & 0xFF,
              (ctx->local_ip >> 8) & 0xFF,
              ctx->local_ip & 0xFF);

    pt_mac_leave_watch(ctx);
    g_ot.open = 1;
    return PT_OK;

fail:
    /* a busy port shows as either */
    if (g_ot.bind_err == kOTAddressBusyErr ||
        g_ot.bind_err == kOTNoAddressErr) status = PT_ERR_PORT_TAKEN;
    release_all();
    return status;
}

static void ot_shutdown(PT_Context_Internal *ctx)
{
    int i;

    pt_mac_leave_unwatch();
    for (i = 0; i < OT_MAX_ENDPOINTS; i++) {   /* mull-ignore: cxx_lt_to_le, one past is no endpoint */
        if (g_ot.tcp_eps[i].ep != kOTInvalidEndpointRef) {
            reset_link(g_ot.tcp_eps[i].ep);
        }
    }
    release_all();
    g_ot.open = 0;
}

/* Returns 1 if a pending unit data error was consumed.  Not logged: a log
   line sent by PT_DebugSend would take the place of the line being sent. */
static int clear_uderr(EndpointRef ep, OTResult res)
{
    if (res != kOTLookErr || OTLook(ep) != T_UDERR) return 0;
    return OTRcvUDErr(ep, NULL) == kOTNoError;
}

static PT_Status send_datagram(EndpointRef ep, InetHost host,
                               unsigned short port,
                               const void *data, size_t len)
{
    TUnitData udata;
    InetAddress dest;
    OTResult res;

    OTInitInetAddress(&dest, port, host);

    memset(&udata, 0, sizeof(udata));
    net_buf(&udata.addr, &dest, sizeof(dest));
    net_buf(&udata.udata, (void *)data, len);

    res = OTSndUData(ep, &udata);
    if (clear_uderr(ep, res)) res = OTSndUData(ep, &udata);
    if (res == kOTFlowErr) return PT_ERR_QUEUE_FULL;
    return (res == kOTNoError) ? PT_OK : PT_ERR_SEND_FAILED;
}

/* TCP/IP may have had no address at init, or have been given a new one.
   The default interface's is the one the peers see; every interface's is
   one of ours. */
static void ot_refresh_address(PT_Context_Internal *ctx)
{
    InetInterfaceInfo info;
    long i;

    ctx->local_ip = 0;
    if (OTInetGetInterfaceInfo(&info, kDefaultInetInterface) == kOTNoError) {
        ctx->local_ip = (unsigned long)info.fAddress;
    }
    ctx->own_count = 0;
    for (i = 0; i < PT_MAX_IFACES; i++) {
        if (OTInetGetInterfaceInfo(&info, i) != kOTNoError) break;
        ctx->own_ip[i] = (unsigned long)info.fAddress;
        ctx->own_mask[i] = (unsigned long)info.fNetmask;
        ctx->own_count++;
    }
}

static PT_Status ot_udp_broadcast(PT_Context_Internal *ctx,
                                  unsigned short port,
                                  const void *data, size_t len)
{
    OTUDPSlot *us;

    us = (port == PT_DISCOVERY_PORT) ?   /* mull-ignore: cxx_eq_to_ne, either socket reaches the port */
         &g_ot.discovery_udp : &g_ot.message_udp;

    if (port == PT_DISCOVERY_PORT) {
        ot_refresh_address(ctx);
        if (ctx->local_ip == 0) return PT_ERR_SEND_FAILED;
    }

    return send_datagram(us->ep, 0xFFFFFFFF, port, data, len);
}

static PT_Status ot_udp_send(PT_Context_Internal *ctx,
                             const PT_Peer_Internal *peer,
                             unsigned short port,
                             const void *data, size_t len)
{
    (void)ctx;
    return send_datagram(g_ot.message_udp.ep, (InetHost)peer->ip_addr, port,
                         data, len);
}

static PT_Status ot_udp_listen(PT_Context_Internal *ctx,
                               unsigned short port)
{
    /* UDP endpoints are already bound and async -- notifier
       will set flags when data arrives. Nothing to do here. */
    (void)ctx; (void)port;
    return PT_OK;
}

static PT_Status ot_tcp_listen(PT_Context_Internal *ctx)
{
    /* Listener is already bound with qlen > 0 in ot_init.
       OTListen will be called from poll when T_LISTEN fires. */
    (void)ctx;
    CLOG_INFO("TCP listener active on port %d", PT_TCP_PORT);
    return PT_OK;
}

static PT_Status ot_tcp_connect(PT_Context_Internal *ctx,
                                PT_Peer_Internal *peer)
{
    int idx;
    OTEndpointSlot *slot;
    TCall sndcall;
    InetAddress dest;
    OTResult res;

    (void)ctx;

    idx = pt_link_take(&g_eps);
    if (idx < 0) return PT_ERR_NO_ROOM;

    slot = &g_ot.tcp_eps[idx];

    OTInitInetAddress(&dest, PT_TCP_PORT, (InetHost)peer->ip_addr);

    memset(&sndcall, 0, sizeof(sndcall));
    net_buf(&sndcall.addr, &dest, sizeof(dest));

    /* Drain stale events from previous use of this endpoint.
       Without this, OTConnect returns kOTLookErr (-3155) if a
       T_DISCONNECT from a prior session is still pending. */
    /* mull-ignore-next: cxx_remove_void_call, for what real OT may still hold */
    drain_endpoint_events(slot->ep);
    slot->flags = 0;   /* mull-ignore: cxx_assign_const, at worst a read that finds nothing */

    res = OTConnect(slot->ep, &sndcall, NULL);
    /* Async connect returns kOTNoDataErr (not yet complete) */
    if (res != kOTNoError && res != kOTNoDataErr) {
        CLOG_DEBUG("OTConnect failed: %d", (int)res);
        return PT_ERR_DIAL_FAILED;
    }

    pt_link_to(&slot->link, PT_LINK_DIALING);

    peer->platform_peer.endpoint = slot;
    slot->link.owner = peer;

    return PT_OK;
}

/* Returns how many bytes OT took (it copies them), 0 under flow control,
   -1 if the link is broken.  The caller keeps the rest and retries, so no
   state about T_GODATA is needed and none can go stale. */
static long ot_tcp_send(PT_Context_Internal *ctx,
                        PT_Peer_Internal *peer,
                        const void *data, size_t len)
{
    OTEndpointSlot *slot;
    unsigned char *buf = (unsigned char *)data;
    size_t done = 0;
    OTResult res;

    (void)ctx;

    slot = (OTEndpointSlot *)peer->platform_peer.endpoint;
    if (!slot || slot->link.state != PT_LINK_OPEN) return -1;

    while (done < len) {
        res = OTSnd(slot->ep, buf + done, (OTByteCount)(len - done), 0);
        if (res == 0 || res == kOTFlowErr) break;
        /* a pending disconnect or release: the notifier reports it */
        if (res == kOTLookErr) break;
        if (res < 0) return done > 0 ? (long)done : -1L;
        done += (size_t)res;
    }

    return (long)done;
}

static void ot_tcp_disconnect(PT_Context_Internal *ctx,
                              PT_Peer_Internal *peer)
{
    const OTEndpointSlot *slot;

    (void)ctx;

    slot = (const OTEndpointSlot *)peer->platform_peer.endpoint;
    if (!slot) return;
    peer->platform_peer.endpoint = NULL;

    pt_link_close(&g_eps, (int)(slot - g_ot.tcp_eps), peer,
                  slot->link.state == PT_LINK_OPEN &&
                  /* mull-ignore-next: cxx_replace_scalar_call, the closing step sees the reset too */
                  OTLook(slot->ep) != T_DISCONNECT);
}

static void poll_udp(PT_Context_Internal *ctx, OTUDPSlot *us,
                     int is_discovery)
{
    int n;

    if (!OTAtomicClearBit((UInt8 *)&us->flags, EVT_BIT_UDP_DATA)) return;   /* mull-ignore: cxx_replace_scalar_call, that only saves an empty read */

    /* Read until OT says there is nothing left: only then does it raise
       T_DATA again. */
    for (n = 0; n < UDP_DRAIN_MAX; n++) {
        /* static: the app's callbacks run below this, on a small stack */
        static unsigned char buf[1500];
        TUnitData udata;
        InetAddress src;
        OTFlags flags;
        OTResult res;

        memset(&src, 0, sizeof(src));
        memset(&udata, 0, sizeof(udata));
        udata.addr.maxlen = sizeof(src);
        udata.addr.buf = (unsigned char *)&src;
        udata.udata.maxlen = sizeof(buf);
        udata.udata.buf = buf;

        res = OTRcvUData(us->ep, &udata, &flags);
        if (clear_uderr(us->ep, res)) continue;
        if (res != kOTNoError) break;

        /* Longer than anything we send: drop all of it.  The rest comes in
           further reads, each flagged T_MORE or, the last, with no sender
           address. */
        if ((flags & T_MORE) ||
            udata.addr.len < offsetof(InetAddress, fHost) + sizeof(src.fHost))
            continue;

        if (is_discovery) {
            pt_discovery_receive(ctx, buf, udata.udata.len,
                                 (unsigned long)src.fHost);
        } else {
            pt_messaging_process_udp_data(ctx, buf, udata.udata.len,
                                          (unsigned long)src.fHost);
        }
    }
    if (n == UDP_DRAIN_MAX) {
        OTAtomicSetBit((UInt8 *)&us->flags, EVT_BIT_UDP_DATA);
    }
}

/* Read into the peer's TCP receive buffer until OT has nothing left (only
   then does it raise T_DATA again) or the buffer is full, in which case
   *left is set and the caller must come back.  Returns the bytes read.
   Core parses the buffer; the adapter only fills it. */
static size_t ot_recv_into_peer(OTEndpointSlot *slot, PT_Peer_Internal *peer,
                                int *left)
{
    size_t before = peer->tcp_recv_len;
    size_t space;
    OTResult nread;
    OTFlags rflags;

    while ((space = peer->tcp_recv_size - peer->tcp_recv_len) > 0) {
        nread = OTRcv(slot->ep, peer->tcp_recv_buf + peer->tcp_recv_len,
                      (OTByteCount)space, &rflags);
        /* nothing more, or an end that the notifier reports */
        if (nread <= 0) break;   /* mull-ignore: cxx_le_to_lt, OT never takes 0 bytes */
        peer->tcp_recv_len += (size_t)nread;
    }
    *left = space == 0;
    return peer->tcp_recv_len - before;
}

static long ot_tcp_read(PT_Context_Internal *ctx, PT_Peer_Internal *peer)
{
    OTEndpointSlot *slot = (OTEndpointSlot *)peer->platform_peer.endpoint;
    size_t got;
    int left;

    (void)ctx;
    if (!slot) return 0;
    got = ot_recv_into_peer(slot, peer, &left);
    if (got > 0) return (long)got;
    return (slot->flags & END_BITS) ? -1 : 0;
}

static void service_closing(const PT_Context_Internal *ctx)
{
    int i;
    for (i = 0; i < OT_MAX_ENDPOINTS; i++) {   /* mull-ignore: cxx_lt_to_le, one past is no endpoint */
        const OTEndpointSlot *slot = &g_ot.tcp_eps[i];
        if (slot->link.state != PT_LINK_PARTING) continue;
        pt_link_service(&g_eps, i, ctx);
    }
}

/* Drop the failures that are those of accepts already given up on, so that
   none is taken for a later one's. */
static void retire_overdue(const PT_Context_Internal *ctx)
{
    while (g_ot.overdue_accepts > 0 && g_ot.lost_accepts > 0) {
        OTAtomicAdd8(-1, &g_ot.lost_accepts);
        g_ot.overdue_accepts--;
    }
    if (pt_age(&g_ot.overdue_at, ctx->current_time) >= PT_TCP_TIMEOUT) {   /* mull-ignore: cxx_ge_to_gt, a second either way */
        g_ot.overdue_accepts = 0;   /* it is not coming */
    }
}

/* Failures that named only the listener: once there are as many as there are
   accepts still pending, those are the ones that failed. */
static void settle_lost_accepts(PT_Context_Internal *ctx)
{
    int i;
    int pending = 0;

    retire_overdue(ctx);
    if (g_ot.lost_accepts <= 0) return;   /* mull-ignore: cxx_le_to_lt, with none and nothing pending the rest does nothing */
    for (i = 0; i < OT_MAX_ENDPOINTS; i++) {   /* mull-ignore: cxx_lt_to_le, one past is no endpoint */
        if (g_ot.tcp_eps[i].link.state == PT_LINK_ACCEPTING) pending++;
    }
    if (pending > g_ot.lost_accepts) return;    /* some will yet connect */
    OTAtomicAdd8(-g_ot.lost_accepts, &g_ot.lost_accepts);
    for (i = 0; i < OT_MAX_ENDPOINTS; i++) {   /* mull-ignore: cxx_lt_to_le, one past is no endpoint */
        if (g_ot.tcp_eps[i].link.state != PT_LINK_ACCEPTING) continue;
        OTAtomicSetBit((UInt8 *)&g_ot.tcp_eps[i].flags, EVT_BIT_ACCEPTFAIL);
        finish_accept(ctx, &g_ot.tcp_eps[i]);
    }
}

static void service_accepting(PT_Context_Internal *ctx)
{
    int i;
    for (i = 0; i < OT_MAX_ENDPOINTS; i++) {   /* mull-ignore: cxx_lt_to_le, one past is no endpoint */
        if (g_ot.tcp_eps[i].link.state == PT_LINK_ACCEPTING) {
            finish_accept(ctx, &g_ot.tcp_eps[i]);
        }
    }
    settle_lost_accepts(ctx);
}

/* Once a second, try again to rebind the endpoints that would not. */
static void heal_pool(PT_Context_Internal *ctx)
{
    int i;
    if (ctx->current_time == g_ot.healed_at) return;
    g_ot.healed_at = ctx->current_time;
    for (i = 0; i < OT_MAX_ENDPOINTS; i++) {   /* mull-ignore: cxx_lt_to_le, one past is no endpoint */
        OSStatus err;
        if (g_ot.tcp_eps[i].link.state != PT_LINK_BROKEN) continue;
        err = reset_endpoint(&g_ot.tcp_eps[i]);
        if (err != kOTNoError && pt_warn_due(ctx, &ctx->pool_warned)) {
            CLOG_WARN("Cannot rebind an endpoint, error %d; will retry",
                      (int)err);
        }
    }
}

/* Answer the connections waiting on the listener.  A few each poll, so a
   host that calls faster than we refuse cannot keep PT_Poll. */
static void accept_listening(PT_Context_Internal *ctx)
{
    int look_retries = 3; /* mull-ignore: cxx_init_const, any few will do */
    int taken;

    for (taken = 0; taken < OT_ACCEPT_MAX; taken++) {
        TCall call;
        InetAddress remote_addr;
        OTResult res;
        int idx;
        OTEndpointSlot *slot;

        memset(&call, 0, sizeof(call));
        call.addr.maxlen = sizeof(remote_addr);
        call.addr.buf = (unsigned char *)&remote_addr;

        res = OTListen(g_ot.listener_ep, &call);
        if (res != kOTNoError) {
            /* OTListen can fail with kOTLookErr if T_DISCONNECT is
             * pending on the listener (connection aborted between
             * T_LISTEN and our OTListen call).  Drain it and retry. */
            if (res == kOTLookErr && look_retries-- > 0) {   /* mull-ignore: cxx_gt_to_ge, a bound */
                drain_endpoint_events(g_ot.listener_ep);
                continue;
            }
            break;
        }

        /* Find a free endpoint to accept onto */
        idx = pt_link_take(&g_eps);
        if (idx < 0) {
            /* No room -- reject */
            pt_no_link(ctx);
            refuse_call(call.sequence);
            continue;
        }

        slot = &g_ot.tcp_eps[idx];
        pt_link_to(&slot->link, PT_LINK_ACCEPTING);
        slot->flags = 0;   /* mull-ignore: cxx_assign_const, at worst a read that finds nothing */

        res = OTAccept(g_ot.listener_ep, slot->ep, &call);
        if (res != kOTNoError) {
            pt_link_to(&slot->link, PT_LINK_FREE);
            /* kOTLookErr means T_DISCONNECT arrived while we were
             * accepting; refuse_call drains it.  Whatever the error, the
             * call must not be left unanswered. */
            refuse_call(call.sequence);
            continue;
        }

        slot->accept_ip = (unsigned long)remote_addr.fHost;
        slot->accept_since = ctx->current_time;
        slot->accept_seq = call.sequence;
        finish_accept(ctx, slot);   /* mull-ignore: cxx_remove_void_call, else service_accepting next poll */
    }
    /* there may be more, and OT does not say so again */
    if (taken == OT_ACCEPT_MAX) {
        OTAtomicSetBit((UInt8 *)&g_ot.listener_flags, EVT_BIT_LISTEN);
    }
}

static void service_listener(PT_Context_Internal *ctx)
{
    /* ---- Handle listener T_DISCONNECT (queued connection aborted) ---- */
    if (OTAtomicClearBit((UInt8 *)&g_ot.listener_flags, EVT_BIT_DISCONNECT)) {   /* mull-ignore: cxx_replace_scalar_call, draining a quiet listener does nothing */
        /* A connection queued by tilisten was aborted before we accepted it.
         * Must consume via OTRcvDisconnect or OT blocks future T_LISTEN
         * events (XTI state machine requires all events be acknowledged). */
        drain_endpoint_events(g_ot.listener_ep);
    }

    /* ---- Handle listener events (T_LISTEN) ---- */
    if (OTAtomicClearBit((UInt8 *)&g_ot.listener_flags, EVT_BIT_LISTEN)) {   /* mull-ignore: cxx_replace_scalar_call, asking an empty listener does nothing */
        accept_listening(ctx);
    }
}

/* A link is only treated as ended if it had ended before this round read
   UDP: a peer's leave is sent ahead of its close, so it is then heard first
   and the peer reported as having quit. */
static void note_endings(void)
{
    int i;

    for (i = 0; i < OT_MAX_ENDPOINTS; i++) {   /* mull-ignore: cxx_lt_to_le, one past is no endpoint */
        g_ot.tcp_eps[i].ending =
            (UInt8)(g_ot.tcp_eps[i].flags & END_BITS);
    }
}

/* One-time work at the start of each drain round: service the listener
   (accept incoming connections inline, as MacTCP does) and the UDP
   endpoints.  These produce no PT_Event — incoming connections are wired
   up via pt_handle_incoming_connection, which fires on_connected. */
static void ot_round_start(PT_Context_Internal *ctx)
{
    heal_pool(ctx);
    service_closing(ctx);
    service_accepting(ctx);
    service_listener(ctx);

    /* ---- UDP sockets ---- */
    note_endings();
    poll_udp(ctx, &g_ot.discovery_udp, 1);
    poll_udp(ctx, &g_ot.message_udp, 0);
    PT_ROUND_WINDOW();
}

/* A dial has been confirmed: the CONNECTED event.  Any other indication
   taken in the same pass is put back for the next round. */
static void connected_event(OTEndpointSlot *slot, int had_discon,
                            int had_ordrel, PT_Event *out)
{
    OTResult res = OTRcvConnect(slot->ep, NULL);

    out->type = PT_EVT_CONNECTED;
    out->peer = slot->link.owner;
    if (res == kOTNoError && slot->link.owner) {
        pt_link_to(&slot->link, PT_LINK_OPEN);
        out->ok = 1;
        /* Look for data next round: it may have come with (or
           ahead of) the confirmation, and so may a close. */
        OTAtomicSetBit((UInt8 *)&slot->flags, EVT_BIT_DATA);
        if (had_discon) {
            OTAtomicSetBit((UInt8 *)&slot->flags,
                           EVT_BIT_DISCONNECT);
        }
        if (had_ordrel) {
            OTAtomicSetBit((UInt8 *)&slot->flags, EVT_BIT_ORDREL);
        }
    } else {
        /* core's pt_complete_connect(ok=0) calls ot_tcp_disconnect,
           which drains + OTSndDisconnect + resets the endpoint. */
        out->ok = 0;
    }
}

/* A connected endpoint is closing: fill in the DATA or CLOSED event.
   Drain the final bytes (incl. a buffered goodbye) into the peer buffer,
   consume the OT indication, then report CLOSED.  Core's
   pt_drain_disconnect parses the buffer (QUIT) or fires ERROR.  If they do
   not all fit, deliver DATA and close next round. */
static void closed_event(OTEndpointSlot *slot, int had_discon, PT_Event *out)
{
    int left;
    size_t got;
    PT_Peer_Internal *peer = slot->link.owner;

    got = ot_recv_into_peer(slot, peer, &left);   /* mull-ignore: cxx_assign_const, only compared with 0 */
    out->peer = peer;
    if (left && got > 0) {   /* mull-ignore: cxx_gt_to_ge, a full buffer with nothing read is a link core drops */
        OTAtomicSetBit((UInt8 *)&slot->flags, had_discon ?
                       EVT_BIT_DISCONNECT : EVT_BIT_ORDREL);
        out->type = PT_EVT_DATA;
        return;
    }
    if (had_discon) {
        OTRcvDisconnect(slot->ep, NULL);   /* mull-ignore: cxx_replace_scalar_call, the close that follows takes it too */
    } else {
        /* our own release is closing_step's, after what is still queued */
        OTRcvOrderlyDisconnect(slot->ep);   /* mull-ignore: cxx_replace_scalar_call, the closing step takes it too */
        slot->got_release = 1;
    }
    out->type = PT_EVT_CLOSED;
}

/* Data is waiting: 1 with a DATA event if any could be taken. */
static int data_event(OTEndpointSlot *slot, PT_Event *out)
{
    int left;
    size_t got;

    got = ot_recv_into_peer(slot, slot->link.owner, &left);
    if (left) OTAtomicSetBit((UInt8 *)&slot->flags, EVT_BIT_DATA);
    if (got > 0) {   /* mull-ignore: cxx_gt_to_ge, an empty DATA event reads nothing */
        out->type = PT_EVT_DATA;
        out->peer = slot->link.owner;
        return 1;
    }
    return 0;
}

/* TDiscon.reason is an XTI errno, plain or as its kE...Err OSStatus. */
static int dial_why(long reason)
{
    if (reason <= -3200) reason = -3199 - reason;   /* mull-ignore: cxx_le_to_lt, both say unknown */
    switch (reason) {
    case 61: return PT_WHY_REFUSED;          /* ECONNREFUSED */
    case 60: return PT_WHY_TIMEOUT;          /* ETIMEDOUT */
    case 50:                                 /* ENETDOWN */
    case 51:                                 /* ENETUNREACH */
    case 64:                                 /* EHOSTDOWN */
    case 65: return PT_WHY_UNREACHABLE;      /* EHOSTUNREACH */
    default: return PT_WHY_UNKNOWN;
    }
}

static void dial_refused(OTEndpointSlot *slot)
{
    TDiscon discon;

    memset(&discon, 0, sizeof(discon));
    OTRcvDisconnect(slot->ep, &discon);
    CLOG_DEBUG("Dial failed, reason %ld", (long)discon.reason);
    PT_DIAL_FAILED(slot->link.owner, dial_why((long)discon.reason));
}

/* What an endpoint with a dial under way has to report. */
static int dialing_event(OTEndpointSlot *slot, int had_discon,
                         int had_ordrel, int had_connect, PT_Event *out)
{
    /* ---- Active connect completion -> CONNECTED event ---- */
    if (had_connect) {
        connected_event(slot, had_discon, had_ordrel, out);
        return 1;
    }
    if (had_discon) {
        dial_refused(slot);
        out->type = PT_EVT_CONNECTED;
        out->peer = slot->link.owner;
        out->ok = 0;
        return 1;
    }
    return 0;
}

/* What one endpoint has to report: 1 with *out filled, else 0. */
static int ot_slot_event(OTEndpointSlot *slot, PT_Event *out)
{
    int had_data, had_discon, had_ordrel, had_connect;
    UInt8 due;

    if (slot->ep == kOTInvalidEndpointRef) return 0;
    /* the flags of an unfinished accept are read by finish_accept */
    if (slot->link.state == PT_LINK_ACCEPTING) return 0;

    /* Atomic test-and-clear each flag individually (R27).
       OTAtomicClearBit returns previous state; notifier flags
       set after clear are preserved for the next round. */
    /* reading when nothing came finds nothing */
    /* mull-off: cxx_replace_scalar_call */
    had_data    = OTAtomicClearBit((UInt8 *)&slot->flags, EVT_BIT_DATA);
    /* mull-on */
    /* an open link's end waits until the round after it arrived */
    due = slot->link.state == PT_LINK_OPEN ? slot->ending : (UInt8)END_BITS;
    had_discon  = (due & (1 << EVT_BIT_DISCONNECT)) &&
        OTAtomicClearBit((UInt8 *)&slot->flags, EVT_BIT_DISCONNECT);
    had_ordrel  = (due & (1 << EVT_BIT_ORDREL)) &&
        OTAtomicClearBit((UInt8 *)&slot->flags, EVT_BIT_ORDREL);
    had_connect = OTAtomicClearBit((UInt8 *)&slot->flags, EVT_BIT_CONNECT);
    /* PASSCON needs no event: service_accepting wires up an incoming one */

    if (!had_data && !had_discon && !had_ordrel && !had_connect) {
        return 0;
    }

    if (slot->link.state == PT_LINK_DIALING) {
        /* data is left for the confirmation, which looks for it */
        return dialing_event(slot, had_discon, had_ordrel, had_connect, out);
    }
    if (slot->link.state != PT_LINK_OPEN) return 0;

    if (had_discon || had_ordrel) {
        closed_event(slot, had_discon, out);
        return 1;
    }

    return had_data ? data_event(slot, out) : 0;
}

/* Event-driven seam: hand core one platform event per call, draining the
   round when it returns 0.  Core owns every state transition via
   pt_apply_platform_event (CONNECTED/DATA/CLOSED); the adapter only reports
   what the OT notifier observed.  T_DISCONNECT and T_ORDREL collapse into a
   single CLOSED after the final bytes (a buffered goodbye) are drained, so
   core can choose QUIT vs ERROR in exactly one place. */
static int ot_next_event(PT_Context_Internal *ctx, PT_Event *out)
{
    int i;

    if (g_ot.ev_cursor == 0) ot_round_start(ctx);

    for (i = g_ot.ev_cursor; i < OT_MAX_ENDPOINTS; i++) {
        if (ot_slot_event(&g_ot.tcp_eps[i], out)) {
            g_ot.ev_cursor = i + 1;   /* mull-ignore: cxx_add_to_sub, a slot looked at again has nothing left */
            return 1;
        }
    }

    g_ot.ev_cursor = 0;          /* round drained */
    return 0;
}

/* ------------------------------------------------------------------ */
/* Stream cleanup for rediscovery (feature parity with MacTCP backend) */
/* ------------------------------------------------------------------ */

static void ot_cleanup_streams(PT_Context_Internal *ctx)
{
    (void)ctx;

    /* A connection queued and given up during the last game must be taken
       off the listener, or OT reports no more.  The flags stay: a T_LISTEN
       seen by now is a caller still to be accepted.  The data endpoints
       need nothing: each was rebound when its link ended. */
    CLOG_INFO("Cleaning up OT endpoints for rediscovery");
    drain_endpoint_events(g_ot.listener_ep);
}

int PT_IsClosing(const PT_Context *ctx)
{
    int i;

    for (i = 0; ctx && i < OT_MAX_ENDPOINTS; i++) {
        if (g_ot.tcp_eps[i].link.state == PT_LINK_PARTING) return 1;
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* Ops table                                                           */
/* ------------------------------------------------------------------ */

static PT_PlatformOps ot_ops = {
    ot_init,
    ot_shutdown,
    ot_udp_broadcast,
    ot_udp_send,
    ot_udp_listen,
    ot_tcp_listen,
    ot_tcp_connect,
    ot_tcp_send,
    ot_tcp_disconnect,
    ot_tcp_read,
    ot_cleanup_streams,
    ot_next_event
};

PT_PlatformOps *ot_get_ops(void)
{
    return &ot_ops;
}

#endif /* PT_PLATFORM_OT */
