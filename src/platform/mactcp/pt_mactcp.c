/*
 * pt_mactcp.c -- MacTCP platform backend
 *
 * Async parameter blocks + polling. ioCompletion=NULL on all PBs.
 * ASR sets volatile flags only; processing happens in poll.
 *
 * Targets 68k Macs with System 6.0.8 - 7.5.5.
 */

#include "pt_internal.h"

#ifdef PT_PLATFORM_MACTCP

#include <MacTCP.h>
#include <Devices.h>
#include <Memory.h>
#include <Events.h>

/* ------------------------------------------------------------------ */
/* Constants                                                           */
/* ------------------------------------------------------------------ */

#define MACTCP_DRIVER_NAME  ((StringPtr)"\004.IPP")
#define TCP_BUF_SIZE        8192
#define UDP_BUF_SIZE        2048
#define MAX_TCP_STREAMS     (PT_MAC_MAX_PEERS + 1)
#define SEND_PBS            2       /* sends in flight per stream */
#define SEND_ULP_SECONDS    PT_TCP_TIMEOUT
#define UDP_DRAIN_MAX       8       /* datagrams per socket per poll */

/* Stream states */
#define STREAM_FREE         0
#define STREAM_LISTENING    1
#define STREAM_CONNECTING   2
#define STREAM_CONNECTED    3
#define STREAM_CLOSING      4       /* no owner; orderly close under way */
#define UDP_TX_BLOCKS       4       /* UDPWrites in flight; [0] broadcast only */
#define UDP_TX_WAIT_TICKS   600     /* longest wait before a UDPRelease */

/* Tests define this to run code where an ASR could interrupt the poll. */
#ifndef PT_ASR_WINDOW
#define PT_ASR_WINDOW()     ((void)0)
#endif

/* UDP_FLAG_DATA removed (T127): poll checks read_pending/ioResult,
   not flags. UDPDataArrival rarely fires when UDPRead outstanding. */

/* ------------------------------------------------------------------ */
/* Per-stream state                                                    */
/* ------------------------------------------------------------------ */

typedef struct {
    StreamPtr   stream;
    TCPiopb     send_pb[SEND_PBS];
    TCPiopb     open_pb;
    Ptr         buffer;
    wdsEntry    wds[SEND_PBS][2];
    /* ASR events, one byte each.  The ASR only stores 1; the main loop
       clears a byte before acting on it.  No read-modify-write is shared,
       so no interrupt masking is needed on either CPU. */
    volatile unsigned char ev_data;
    volatile unsigned char ev_closing;
    volatile unsigned char ev_terminated;
    int         state;
    unsigned char send_busy[SEND_PBS];
    unsigned char send_failed;
    const struct PT_Peer_Internal *send_from; /* whose buffer is in flight */
    unsigned char close_sent;   /* TCPClose issued, in send_pb[0] */
    unsigned char peer_closed;  /* the peer's FIN has arrived */
    PT_Parting  parting;        /* valid while STREAM_CLOSING */
    struct PT_Peer_Internal *owner; /* back-pointer to owning peer, NULL if free */
} TCPStreamSlot;

typedef struct {
    StreamPtr   stream;
    UDPiopb     read_pb;
    Ptr         buffer;
    volatile int read_pending;  /* a callback can re-issue the read */
} UDPStreamSlot;

/* A UDPWrite in flight.  MacTCP may sit on one while ARP looks for a host,
   so writes are asynchronous, each with its own copy of the datagram. */
typedef struct {
    UDPiopb     pb;
    wdsEntry    wds[2];
    unsigned char data[PT_UDP_HEADER_SIZE + PT_UDP_MTU_SAFE];
    unsigned char busy;
} UDPTxBlock;

/* ------------------------------------------------------------------ */
/* Platform state                                                      */
/* ------------------------------------------------------------------ */

typedef struct {
    short         driver_ref;
    ip_addr       local_ip;

    TCPStreamSlot tcp_streams[MAX_TCP_STREAMS];
    int           listen_active;

    UDPTxBlock udp_tx[UDP_TX_BLOCKS];
    UDPStreamSlot discovery_udp;
    UDPStreamSlot message_udp;

    TCPNotifyUPP  tcp_upp;
    UDPNotifyUPP  udp_upp;
    int           listener_count; /* track active listeners to avoid re-scan */

    /* Reusable param blocks for hot-path operations (avoid per-call memset) */
    TCPiopb       recv_pb;     /* TCPRcv in poll loop */
    TCPiopb       status_pb;   /* TCPStatus before TCPRcv */
    UDPiopb       bfr_ret_pb;  /* UDPBfrReturn in poll loop */

    /* next_event() iterator state: UDP + accepts handled once per round,
       then one per-stream lifecycle event handed back per call. */
    int           ev_started;  /* round's one-time work done? */
    int           ev_cursor;   /* next TCP stream index to examine */
} MacTCPState;

static MacTCPState g_mactcp;

static void udp_write_wait(void);

/* ------------------------------------------------------------------ */
/* ASR callbacks (interrupt time -- set flags only)                     */
/* ------------------------------------------------------------------ */

static pascal void tcp_asr(StreamPtr stream, unsigned short event,
                           Ptr userDataPtr, unsigned short terminReason,
                           ICMPReport *icmpMsg)
{
    TCPStreamSlot *ts = (TCPStreamSlot *)userDataPtr;
    (void)stream; (void)terminReason; (void)icmpMsg;

    switch (event) {
    case TCPDataArrival:
        ts->ev_data = 1;
        break;
    case TCPClosing:
        ts->ev_closing = 1;
        break;
    case TCPTerminate:
        ts->ev_terminated = 1;
        break;
    }
}

static pascal void udp_asr(StreamPtr stream, unsigned short event,
                           Ptr userDataPtr, ICMPReport *icmpMsg)
{
    /* T127: udp_asr is a no-op. Poll checks read_pending/ioResult
       directly. UDPDataArrival rarely fires when UDPRead outstanding. */
    (void)stream; (void)event; (void)userDataPtr; (void)icmpMsg;
}

/* ------------------------------------------------------------------ */
/* Helpers                                                             */
/* ------------------------------------------------------------------ */

static OSErr open_mactcp_driver(short *refNum)
{
    ParamBlockRec pb;
    OSErr err;

    memset(&pb, 0, sizeof(pb));
    pb.ioParam.ioNamePtr = MACTCP_DRIVER_NAME;
    pb.ioParam.ioPermssn = fsCurPerm;

    err = PBOpenSync(&pb);
    if (err != noErr) return err;

    *refNum = pb.ioParam.ioRefNum;
    return noErr;
}

static ip_addr get_my_ip(short driverRef)
{
    GetAddrParamBlock pb;
    OSErr err;

    memset(&pb, 0, sizeof(pb));
    pb.ioCRefNum = driverRef;
    pb.csCode = ipctlGetAddr;
    pb.ioCompletion = NULL;

    err = PBControlSync((ParmBlkPtr)&pb);
    if (err != noErr) return 0;

    return pb.ourAddress;
}

static StreamPtr create_tcp_stream(short driverRef, Ptr buffer,
                                   unsigned long bufLen,
                                   TCPNotifyUPP notifyProc,
                                   Ptr userData)
{
    TCPiopb pb;
    OSErr err;

    memset(&pb, 0, sizeof(pb));
    pb.ioCRefNum = driverRef;
    pb.csCode = TCPCreate;
    pb.csParam.create.rcvBuff = buffer;
    pb.csParam.create.rcvBuffLen = bufLen;
    pb.csParam.create.notifyProc = notifyProc;
    pb.csParam.create.userDataPtr = userData;

    err = PBControlSync((ParmBlkPtr)&pb);
    if (err != noErr) return 0;

    return pb.tcpStream;
}

static StreamPtr create_udp_stream(short driverRef, Ptr buffer,
                                   unsigned long bufLen,
                                   UDPNotifyUPP notifyProc,
                                   Ptr userData,
                                   unsigned short localPort)
{
    UDPiopb pb;
    OSErr err;

    memset(&pb, 0, sizeof(pb));
    pb.ioCRefNum = driverRef;
    pb.csCode = UDPCreate;
    pb.csParam.create.rcvBuff = buffer;
    pb.csParam.create.rcvBuffLen = bufLen;
    pb.csParam.create.notifyProc = notifyProc;
    pb.csParam.create.localPort = localPort;
    pb.csParam.create.userDataPtr = userData;

    err = PBControlSync((ParmBlkPtr)&pb);
    if (err != noErr) return 0;

    return pb.udpStream;
}

/* Forget the previous connection's events.  Called before a stream gets a
   new open, so anything a late ASR left behind cannot reach the next one. */
static void clear_events(TCPStreamSlot *ts)
{
    ts->ev_data = 0;
    ts->ev_closing = 0;
    ts->ev_terminated = 0;
    ts->close_sent = 0;
    ts->peer_closed = 0;
}

static void reset_send_state(TCPStreamSlot *ts)
{
    int i;
    for (i = 0; i < SEND_PBS; i++) ts->send_busy[i] = 0;
    ts->send_failed = 0;
    ts->send_from = NULL;
}

/* Collect finished sends.  Returns how many are still in flight. */
static int reap_sends(TCPStreamSlot *ts)
{
    int i;
    int busy = 0;

    for (i = 0; i < SEND_PBS; i++) {
        if (!ts->send_busy[i]) continue;
        if (ts->send_pb[i].ioResult == inProgress) {
            busy++;
            continue;
        }
        ts->send_busy[i] = 0;
        if (ts->send_pb[i].ioResult != noErr) {
            CLOG_INFO("TCPSend err %d", (int)ts->send_pb[i].ioResult);
            ts->send_failed = 1;
        }
    }
    return busy;
}

static void abort_stream(int idx)
{
    TCPiopb pb;
    TCPStreamSlot *ts = &g_mactcp.tcp_streams[idx];

    if (ts->state == STREAM_LISTENING) {
        g_mactcp.listener_count--;
    }

    memset(&pb, 0, sizeof(pb));
    pb.ioCRefNum = g_mactcp.driver_ref;
    pb.tcpStream = ts->stream;
    pb.csCode = TCPAbort;
    PBControlSync((ParmBlkPtr)&pb);

    /* TCPAbort terminates outstanding sends, so their blocks are ours. */
    reset_send_state(ts);
    clear_events(ts);   /* after TCPAbort: it raises its own TCPTerminate */
    ts->state = STREAM_FREE;
    ts->owner = NULL;
}

static int find_free_stream(void)
{
    int i;
    for (i = 0; i < MAX_TCP_STREAMS; i++) {
        if (g_mactcp.tcp_streams[i].stream &&
            g_mactcp.tcp_streams[i].state == STREAM_FREE) {
            return i;
        }
    }
    /* Give up on a lingering close rather than refuse a new connection. */
    for (i = 0; i < MAX_TCP_STREAMS; i++) {
        if (g_mactcp.tcp_streams[i].stream &&
            g_mactcp.tcp_streams[i].state == STREAM_CLOSING) {
            abort_stream(i);
            return i;
        }
    }
    return -1;
}

static void issue_passive_open(int idx, short driverRef,
                               tcp_port localPort)
{
    TCPStreamSlot *ts = &g_mactcp.tcp_streams[idx];

    memset(&ts->open_pb, 0, sizeof(ts->open_pb));
    ts->open_pb.ioCRefNum = driverRef;
    ts->open_pb.tcpStream = ts->stream;
    ts->open_pb.csCode = TCPPassiveOpen;
    ts->open_pb.csParam.open.localPort = localPort;
    ts->open_pb.csParam.open.remoteHost = 0;
    ts->open_pb.csParam.open.remotePort = 0;
    ts->open_pb.csParam.open.commandTimeoutValue = 0;
    ts->open_pb.ioCompletion = NULL;

    clear_events(ts);
    PBControlAsync((ParmBlkPtr)&ts->open_pb);
    ts->state = STREAM_LISTENING;
    g_mactcp.listener_count++;
}

static void re_listen(void)
{
    int idx;
    if (!g_mactcp.listen_active) return;

    idx = find_free_stream();
    if (idx >= 0) {
        issue_passive_open(idx, g_mactcp.driver_ref, PT_TCP_PORT);
    }
}

static void issue_udp_read(UDPStreamSlot *us, short driverRef)
{
    memset(&us->read_pb, 0, sizeof(us->read_pb));
    us->read_pb.ioCRefNum = driverRef;
    us->read_pb.udpStream = us->stream;
    us->read_pb.csCode = UDPRead;
    us->read_pb.csParam.receive.timeOut = 0;  /* infinite -- UDPRelease cancels */
    us->read_pb.ioCompletion = NULL;

    PBControlAsync((ParmBlkPtr)&us->read_pb);
    us->read_pending = 1;
}

/* ------------------------------------------------------------------ */
/* PT_PlatformOps implementation                                       */
/* ------------------------------------------------------------------ */

static PT_Status mactcp_init(PT_Context_Internal *ctx)
{
    int i;
    int count;
    OSErr err;

    memset(&g_mactcp, 0, sizeof(g_mactcp));

    /* Open MacTCP driver */
    err = open_mactcp_driver(&g_mactcp.driver_ref);
    if (err != noErr) {
        CLOG_ERR("Failed to open MacTCP driver: %d", (int)err);
        return PT_ERR_INIT;
    }

    /* Get local IP */
    g_mactcp.local_ip = get_my_ip(g_mactcp.driver_ref);
    if (g_mactcp.local_ip == 0) {
        CLOG_ERR("Failed to get local IP");
        return PT_ERR_INIT;
    }
    ctx->local_ip = g_mactcp.local_ip;

    /* Create UPPs */
    g_mactcp.tcp_upp = NewTCPNotifyUPP(tcp_asr);
    g_mactcp.udp_upp = NewUDPNotifyUPP(udp_asr);
    if (!g_mactcp.tcp_upp || !g_mactcp.udp_upp) {
        CLOG_ERR("Failed to create UPPs (OOM)");
        goto fail_upps;
    }

    /* Create TCP stream pool: one per peer slot plus the listener */
    count = ctx->max_peers + 1;
    if (count > MAX_TCP_STREAMS) count = MAX_TCP_STREAMS;
    for (i = 0; i < count; i++) {
        g_mactcp.tcp_streams[i].buffer = NewPtrClear(TCP_BUF_SIZE);
        if (!g_mactcp.tcp_streams[i].buffer) break;
        g_mactcp.tcp_streams[i].stream = create_tcp_stream(
            g_mactcp.driver_ref,
            g_mactcp.tcp_streams[i].buffer,
            TCP_BUF_SIZE, g_mactcp.tcp_upp,
            (Ptr)&g_mactcp.tcp_streams[i]);
        if (!g_mactcp.tcp_streams[i].stream) {
            DisposePtr(g_mactcp.tcp_streams[i].buffer);
            g_mactcp.tcp_streams[i].buffer = NULL;
            break;
        }
        g_mactcp.tcp_streams[i].state = STREAM_FREE;
        g_mactcp.tcp_streams[i].owner = NULL;
    }
    if (i == 0) {
        CLOG_ERR("No TCP streams");
        goto fail_upps;
    }
    if (i < count) CLOG_WARN("Only %d of %d TCP streams", i, count);

    /* Create UDP discovery stream (port 7353) */
    g_mactcp.discovery_udp.buffer = NewPtrClear(UDP_BUF_SIZE);
    if (!g_mactcp.discovery_udp.buffer) goto fail_tcp;
    g_mactcp.discovery_udp.stream = create_udp_stream(
        g_mactcp.driver_ref, g_mactcp.discovery_udp.buffer,
        UDP_BUF_SIZE, g_mactcp.udp_upp,
        (Ptr)&g_mactcp.discovery_udp,
        PT_DISCOVERY_PORT);
    if (!g_mactcp.discovery_udp.stream) goto fail_disc_buf;

    /* Create UDP message stream (port 7355) */
    g_mactcp.message_udp.buffer = NewPtrClear(UDP_BUF_SIZE);
    if (!g_mactcp.message_udp.buffer) goto fail_disc_udp;
    g_mactcp.message_udp.stream = create_udp_stream(
        g_mactcp.driver_ref, g_mactcp.message_udp.buffer,
        UDP_BUF_SIZE, g_mactcp.udp_upp,
        (Ptr)&g_mactcp.message_udp,
        PT_UDP_MSG_PORT);
    if (!g_mactcp.message_udp.stream) goto fail_msg_buf;

    ctx->platform_state = &g_mactcp;

    CLOG_INFO("MacTCP initialized (IP: %lu.%lu.%lu.%lu)",
              (g_mactcp.local_ip >> 24) & 0xFF,
              (g_mactcp.local_ip >> 16) & 0xFF,
              (g_mactcp.local_ip >> 8) & 0xFF,
              g_mactcp.local_ip & 0xFF);

    /* Pre-init reusable param blocks for hot-path poll operations.
       Only stream, buffer, and length change per call. */
    g_mactcp.recv_pb.ioCRefNum = g_mactcp.driver_ref;
    g_mactcp.recv_pb.csCode = TCPRcv;
    g_mactcp.recv_pb.ioCompletion = NULL;
    g_mactcp.status_pb.ioCRefNum = g_mactcp.driver_ref;
    g_mactcp.status_pb.csCode = TCPStatus;
    g_mactcp.status_pb.ioCompletion = NULL;
    g_mactcp.bfr_ret_pb.ioCRefNum = g_mactcp.driver_ref;
    g_mactcp.bfr_ret_pb.csCode = UDPBfrReturn;

    return PT_OK;

fail_msg_buf:
    DisposePtr(g_mactcp.message_udp.buffer);
    g_mactcp.message_udp.buffer = NULL;
fail_disc_udp:
    {
        UDPiopb upb;
        memset(&upb, 0, sizeof(upb));
        upb.ioCRefNum = g_mactcp.driver_ref;
        upb.udpStream = g_mactcp.discovery_udp.stream;
        upb.csCode = UDPRelease;
        PBControlSync((ParmBlkPtr)&upb);
        g_mactcp.discovery_udp.stream = 0;
    }
fail_disc_buf:
    DisposePtr(g_mactcp.discovery_udp.buffer);
    g_mactcp.discovery_udp.buffer = NULL;
fail_tcp:
    {
        int j;
        TCPiopb pb;
        for (j = 0; j < MAX_TCP_STREAMS; j++) {
            if (g_mactcp.tcp_streams[j].stream) {
                memset(&pb, 0, sizeof(pb));
                pb.ioCRefNum = g_mactcp.driver_ref;
                pb.tcpStream = g_mactcp.tcp_streams[j].stream;
                pb.csCode = TCPRelease;
                PBControlSync((ParmBlkPtr)&pb);
                g_mactcp.tcp_streams[j].stream = 0;
            }
            if (g_mactcp.tcp_streams[j].buffer) {
                DisposePtr(g_mactcp.tcp_streams[j].buffer);
                g_mactcp.tcp_streams[j].buffer = NULL;
            }
        }
    }
fail_upps:
    if (g_mactcp.tcp_upp) {
        DisposeTCPNotifyUPP(g_mactcp.tcp_upp);
        g_mactcp.tcp_upp = NULL;
    }
    if (g_mactcp.udp_upp) {
        DisposeUDPNotifyUPP(g_mactcp.udp_upp);
        g_mactcp.udp_upp = NULL;
    }
    return PT_ERR_INIT;
}

static void mactcp_release_udp_stream(UDPStreamSlot *us, UDPiopb *upb,
                                     const char *label)
{
    /* UDPRelease cancels pending reads per MacTCP Programmer's Guide
     * line 1422: "Any outstanding commands on that stream are terminated
     * with an error."  With cleanup_streams ensuring clean state before
     * rediscovery, the old PPC-specific wait path is unnecessary. */
    if (us->stream) {
        memset(upb, 0, sizeof(*upb));
        upb->ioCRefNum = g_mactcp.driver_ref;
        upb->udpStream = us->stream;
        upb->csCode = UDPRelease;
        PBControlSync((ParmBlkPtr)upb);
        CLOG_DEBUG("  %s UDP: release result=%d", label, (int)upb->ioResult);
    }

    if (us->buffer) {
        DisposePtr(us->buffer);
    }
    CLOG_DEBUG("  %s UDP: released", label);
}

/* ------------------------------------------------------------------ */
/* Stream cleanup for rediscovery                                      */
/* ------------------------------------------------------------------ */

static void mactcp_cleanup_streams(PT_Context_Internal *ctx)
{
    int i;
    TCPiopb pb;
    UDPiopb upb;

    (void)ctx;

    CLOG_INFO("Cleaning up streams for rediscovery");

    /* TCP: TCPRelease each stream, then recreate fresh.
     * TCPRelease does implicit abort per MacTCP docs line 4012.
     * Buffer ownership returns to us (line 2440) -- reuse for
     * fresh TCPCreate (zero allocation per Principle V). */
    for (i = 0; i < MAX_TCP_STREAMS; i++) {
        TCPStreamSlot *ts = &g_mactcp.tcp_streams[i];
        /* a close under way finishes, or times out, by itself */
        if (ts->stream && ts->state != STREAM_CLOSING) {
            memset(&pb, 0, sizeof(pb));
            pb.ioCRefNum = g_mactcp.driver_ref;
            pb.tcpStream = ts->stream;
            pb.csCode = TCPRelease;
            PBControlSync((ParmBlkPtr)&pb);
            /* Buffer returned -- reuse for fresh stream */
            ts->stream = create_tcp_stream(g_mactcp.driver_ref,
                                           ts->buffer, TCP_BUF_SIZE,
                                           g_mactcp.tcp_upp, (Ptr)ts);
            ts->state = STREAM_FREE;
            ts->owner = NULL;
            clear_events(ts);
            reset_send_state(ts);
        }
    }
    g_mactcp.listener_count = 0;
    g_mactcp.listen_active = 0;

    udp_write_wait();

    /* UDP: UDPRelease cancels pending reads per MacTCP docs line 1422.
     * Buffer ownership returns to us (line 1424) -- reuse for
     * fresh UDPCreate (zero allocation per Principle V). */
    if (g_mactcp.discovery_udp.stream) {
        memset(&upb, 0, sizeof(upb));
        upb.ioCRefNum = g_mactcp.driver_ref;
        upb.udpStream = g_mactcp.discovery_udp.stream;
        upb.csCode = UDPRelease;
        PBControlSync((ParmBlkPtr)&upb);
        g_mactcp.discovery_udp.read_pending = 0;
        g_mactcp.discovery_udp.stream = create_udp_stream(
            g_mactcp.driver_ref, g_mactcp.discovery_udp.buffer,
            UDP_BUF_SIZE, g_mactcp.udp_upp,
            (Ptr)&g_mactcp.discovery_udp, PT_DISCOVERY_PORT);
    }

    if (g_mactcp.message_udp.stream) {
        memset(&upb, 0, sizeof(upb));
        upb.ioCRefNum = g_mactcp.driver_ref;
        upb.udpStream = g_mactcp.message_udp.stream;
        upb.csCode = UDPRelease;
        PBControlSync((ParmBlkPtr)&upb);
        g_mactcp.message_udp.read_pending = 0;
        g_mactcp.message_udp.stream = create_udp_stream(
            g_mactcp.driver_ref, g_mactcp.message_udp.buffer,
            UDP_BUF_SIZE, g_mactcp.udp_upp,
            (Ptr)&g_mactcp.message_udp, PT_UDP_MSG_PORT);
    }

    CLOG_INFO("Stream cleanup complete");
}

static void mactcp_shutdown(PT_Context_Internal *ctx)
{
    int i;
    TCPiopb pb;
    UDPiopb upb;

    /* TCP: TCPRelease each stream (does implicit abort if connected).
     * MacTCP Programmer's Guide line 4012: "If there is an open
     * connection on the stream, the connection is first broken as
     * though a TCPAbort command had been issued." */
    for (i = 0; i < MAX_TCP_STREAMS; i++) {
        TCPStreamSlot *ts = &g_mactcp.tcp_streams[i];
        if (ts->stream) {
            memset(&pb, 0, sizeof(pb));
            pb.ioCRefNum = g_mactcp.driver_ref;
            pb.tcpStream = ts->stream;
            pb.csCode = TCPRelease;
            PBControlSync((ParmBlkPtr)&pb);
        }
        if (ts->buffer) {
            DisposePtr(ts->buffer);
        }
    }

    udp_write_wait();

    /* UDP: UDPRelease cancels pending reads per MacTCP docs */
    mactcp_release_udp_stream(&g_mactcp.discovery_udp, &upb, "Discovery");
    mactcp_release_udp_stream(&g_mactcp.message_udp, &upb, "Message");

    /* Dispose UPPs after all async operations complete */
    if (g_mactcp.tcp_upp) {
        DisposeTCPNotifyUPP(g_mactcp.tcp_upp);
        g_mactcp.tcp_upp = NULL;
    }
    if (g_mactcp.udp_upp) {
        DisposeUDPNotifyUPP(g_mactcp.udp_upp);
        g_mactcp.udp_upp = NULL;
    }

    ctx->platform_state = NULL;
}

/* Queue a datagram without waiting.  With every block still in flight it is
   dropped: UDP traffic is allowed to be lost. */
static PT_Status udp_write_async(StreamPtr stream, ip_addr host,
                                 unsigned short port,
                                 const void *data, size_t len, int first)
{
    UDPTxBlock *tx = NULL;
    int i;

    if (len > sizeof(tx->data)) return PT_ERR_SEND_FAILED;
    for (i = first; i < UDP_TX_BLOCKS; i++) {
        if (!g_mactcp.udp_tx[i].busy ||
            g_mactcp.udp_tx[i].pb.ioResult != inProgress) {
            tx = &g_mactcp.udp_tx[i];
            break;
        }
    }
    if (!tx) return PT_ERR_SEND_FAILED;

    memcpy(tx->data, data, len);
    tx->wds[0].length = (unsigned short)len;
    tx->wds[0].ptr = (Ptr)tx->data;
    tx->wds[1].length = 0;
    tx->wds[1].ptr = NULL;

    memset(&tx->pb, 0, sizeof(tx->pb));
    tx->pb.ioCRefNum = g_mactcp.driver_ref;
    tx->pb.udpStream = stream;
    tx->pb.csCode = UDPWrite;
    tx->pb.csParam.send.remoteHost = host;
    tx->pb.csParam.send.remotePort = port;
    tx->pb.csParam.send.wdsPtr = (Ptr)tx->wds;
    tx->pb.csParam.send.checkSum = 1;
    tx->pb.ioCompletion = NULL;

    tx->busy = 1;
    PBControlAsync((ParmBlkPtr)&tx->pb);
    if (tx->pb.ioResult == noErr || tx->pb.ioResult == inProgress)
        return PT_OK;
    return PT_ERR_SEND_FAILED;
}

/* "All pending UDPWrite commands" must be done before UDPRelease (MacTCP
   Programmer's Guide); they cannot be aborted. */
static void udp_write_wait(void)
{
    unsigned long start = TickCount();
    int i;

    for (i = 0; i < UDP_TX_BLOCKS; i++) {
        while (g_mactcp.udp_tx[i].busy &&
               g_mactcp.udp_tx[i].pb.ioResult == inProgress &&
               TickCount() - start < UDP_TX_WAIT_TICKS) {
        }
        g_mactcp.udp_tx[i].busy = 0;
    }
}

static PT_Status mactcp_udp_broadcast(PT_Context_Internal *ctx,
                                      unsigned short port,
                                      const void *data, size_t len)
{
    const UDPStreamSlot *us;

    (void)ctx;

    us = (port == PT_DISCOVERY_PORT) ?
         &g_mactcp.discovery_udp : &g_mactcp.message_udp;

    return udp_write_async(us->stream, 0xFFFFFFFF, port, data, len, 0);
}

static PT_Status mactcp_udp_send(PT_Context_Internal *ctx,
                                 const PT_Peer_Internal *peer,
                                 unsigned short port,
                                 const void *data, size_t len)
{
    (void)ctx;

    return udp_write_async(g_mactcp.message_udp.stream, peer->ip_addr, port,
                           data, len, 1);
}

static PT_Status mactcp_udp_listen(PT_Context_Internal *ctx,
                                   unsigned short port)
{
    UDPStreamSlot *us;
    (void)ctx;

    us = (port == PT_DISCOVERY_PORT) ?
         &g_mactcp.discovery_udp : &g_mactcp.message_udp;

    /* A second read on the same PB would corrupt MacTCP's queue. */
    if (!us->read_pending) issue_udp_read(us, g_mactcp.driver_ref);
    return PT_OK;
}

static PT_Status mactcp_tcp_listen(PT_Context_Internal *ctx)
{
    int idx;
    (void)ctx;

    g_mactcp.listen_active = 1;
    if (g_mactcp.listener_count > 0) return PT_OK;

    idx = find_free_stream();
    if (idx < 0) {
        CLOG_WARN("No free TCP streams for listener");
        return PT_ERR_NO_ROOM;
    }

    issue_passive_open(idx, g_mactcp.driver_ref, PT_TCP_PORT);
    CLOG_INFO("Listening on TCP port %d (stream %d)", PT_TCP_PORT, idx);
    return PT_OK;
}

static PT_Status mactcp_tcp_connect(PT_Context_Internal *ctx,
                                    PT_Peer_Internal *peer)
{
    int idx;
    TCPStreamSlot *ts;

    (void)ctx;

    /* Find a free stream; reclaim listener if necessary */
    idx = find_free_stream();
    if (idx < 0) {
        int i;
        for (i = 0; i < MAX_TCP_STREAMS; i++) {
            if (g_mactcp.tcp_streams[i].stream &&
                g_mactcp.tcp_streams[i].state == STREAM_LISTENING) {
                abort_stream(i);
                idx = i;
                break;
            }
        }
    }
    if (idx < 0) return PT_ERR_NO_ROOM;

    ts = &g_mactcp.tcp_streams[idx];

    memset(&ts->open_pb, 0, sizeof(ts->open_pb));
    ts->open_pb.ioCRefNum = g_mactcp.driver_ref;
    ts->open_pb.tcpStream = ts->stream;
    ts->open_pb.csCode = TCPActiveOpen;
    ts->open_pb.csParam.open.localPort = 0;
    ts->open_pb.csParam.open.remoteHost = peer->ip_addr;
    ts->open_pb.csParam.open.remotePort = PT_TCP_PORT;
    ts->open_pb.csParam.open.commandTimeoutValue = 15;
    ts->open_pb.csParam.open.ulpTimeoutValue = 60;
    ts->open_pb.csParam.open.ulpTimeoutAction = 1;
    ts->open_pb.csParam.open.validityFlags = 0xC0;
    ts->open_pb.ioCompletion = NULL;

    clear_events(ts);
    PBControlAsync((ParmBlkPtr)&ts->open_pb);
    ts->state = STREAM_CONNECTING;

    peer->platform_peer.tcp_stream = ts;
    ts->owner = peer;

    return PT_OK;
}

/* Hand up to len bytes to MacTCP without waiting.  Returns how many were
   taken (0 while both sends are in flight) or -1 if the link is broken.
   Each PB owns half of the peer's send buffer until it completes. */
/* Start TCPSends for as much of src as the free send blocks can take, using
   the peer's send buffer.  Returns the bytes taken, -1 if the link broke. */
static long queue_sends(TCPStreamSlot *ts, const PT_Peer_Internal *peer,
                        const unsigned char *src, size_t len)
{
    size_t half = peer->tcp_send_size / 2;
    size_t taken = 0;
    int i;

    reap_sends(ts);
    if (ts->send_failed) return -1;
    ts->send_from = peer;

    for (i = 0; i < SEND_PBS && taken < len; i++) {
        TCPiopb *pb = &ts->send_pb[i];
        unsigned char *buf = peer->tcp_send_buf + (size_t)i * half;
        size_t n = len - taken;

        if (ts->send_busy[i]) continue;
        if (n > half) n = half;
        memcpy(buf, src + taken, n);

        ts->wds[i][0].length = (unsigned short)n;
        ts->wds[i][0].ptr = (Ptr)buf;
        ts->wds[i][1].length = 0;
        ts->wds[i][1].ptr = NULL;

        memset(pb, 0, sizeof(*pb));
        pb->ioCRefNum = g_mactcp.driver_ref;
        pb->tcpStream = ts->stream;
        pb->csCode = TCPSend;
        pb->csParam.send.ulpTimeoutValue = SEND_ULP_SECONDS;
        pb->csParam.send.ulpTimeoutAction = 1;       /* abort */
        pb->csParam.send.validityFlags = 0xC0;
        pb->csParam.send.wdsPtr = (Ptr)ts->wds[i];
        pb->csParam.send.pushFlag = 1;
        pb->ioCompletion = NULL;

        ts->send_busy[i] = 1;
        PBControlAsync((ParmBlkPtr)pb);
        taken += n;
        reap_sends(ts);
        if (ts->send_failed) return -1;
    }
    return (long)taken;
}

static long mactcp_tcp_send(PT_Context_Internal *ctx,
                            PT_Peer_Internal *peer,
                            const void *data, size_t len)
{
    TCPStreamSlot *ts;
    int i;

    (void)ctx;

    ts = (TCPStreamSlot *)peer->platform_peer.tcp_stream;
    if (!ts || ts->state != STREAM_CONNECTED) return -1;

    /* A closed connection may still be sending out of this peer slot's
       buffer; stop it before overwriting. */
    for (i = 0; i < MAX_TCP_STREAMS; i++) {
        const TCPStreamSlot *old = &g_mactcp.tcp_streams[i];
        if (old->state == STREAM_CLOSING && !old->close_sent &&
            (old->send_from == peer || old->parting.peer == peer)) {
            abort_stream(i);
        }
    }

    return queue_sends(ts, peer, (const unsigned char *)data, len);
}

/* Async TCPClose.  It completes, like a send, when our FIN is acknowledged,
   so it uses the first send block, which is idle by now. */
static void issue_close(TCPStreamSlot *ts)
{
    TCPiopb *pb = &ts->send_pb[0];

    memset(pb, 0, sizeof(*pb));
    pb->ioCRefNum = g_mactcp.driver_ref;
    pb->tcpStream = ts->stream;
    pb->csCode = TCPClose;
    pb->csParam.close.ulpTimeoutValue = SEND_ULP_SECONDS;
    pb->csParam.close.ulpTimeoutAction = 1;          /* abort */
    pb->csParam.close.validityFlags = 0xC0;
    pb->ioCompletion = NULL;

    ts->send_busy[0] = 1;
    ts->close_sent = 1;
    PBControlAsync((ParmBlkPtr)pb);
}

/* One non-blocking step of an orderly close: send what is left, TCPClose,
   wait for the peer to close too.  TCPAbort only then, or on failure: an
   abort resets the connection and can cost the peer data it has not read. */
static void closing_step(int idx)
{
    TCPStreamSlot *ts = &g_mactcp.tcp_streams[idx];
    const unsigned char *buf;
    size_t run;
    long took;
    int busy;

    if (ts->ev_closing) {
        ts->ev_closing = 0;
        ts->peer_closed = 1;
    }

    busy = reap_sends(ts);
    if (!ts->send_failed && !ts->close_sent && busy < SEND_PBS) {
        run = pt_parting_next(&ts->parting, &buf);
        if (run > 0) {
            took = queue_sends(ts, ts->parting.peer, buf, run);
            if (took > 0) pt_parting_took(&ts->parting, (size_t)took);
        } else if (busy == 0) {
            issue_close(ts);
        }
    }

    if (ts->send_failed || ts->ev_terminated ||
        (ts->close_sent && ts->peer_closed && reap_sends(ts) == 0)) {
        abort_stream(idx);
    }
}

static void mactcp_tcp_disconnect(PT_Context_Internal *ctx,
                                  PT_Peer_Internal *peer)
{
    TCPStreamSlot *ts;
    int i, idx;

    ts = (TCPStreamSlot *)peer->platform_peer.tcp_stream;
    if (!ts) return;
    peer->platform_peer.tcp_stream = NULL;
    idx = (int)(ts - g_mactcp.tcp_streams);

    /* A peer has at most one close under way. */
    for (i = 0; i < MAX_TCP_STREAMS; i++) {
        if (g_mactcp.tcp_streams[i].state == STREAM_CLOSING &&
            g_mactcp.tcp_streams[i].parting.peer == peer) {
            abort_stream(i);
        }
    }

    if (ts->state == STREAM_CONNECTED && !ts->send_failed &&
        !ts->ev_terminated) {
        pt_parting_begin(&ts->parting, ctx, peer);
        ts->state = STREAM_CLOSING;
        ts->owner = NULL;
        closing_step(idx);
    } else {
        abort_stream(idx);      /* a dial, or the link is already gone */
    }
}

static unsigned short unread_bytes(const TCPStreamSlot *ts)
{
    g_mactcp.status_pb.tcpStream = ts->stream;
    if (PBControlSync((ParmBlkPtr)&g_mactcp.status_pb) != noErr) return 0;
    return g_mactcp.status_pb.csParam.status.amtUnreadData;
}

/* Append what MacTCP holds to the peer's receive buffer.  TCPRcv is only
   issued for data TCPStatus has counted, so a stale ASR flag cannot make it
   wait.  Returns the number of bytes read; *left is set when more is still
   waiting in MacTCP.  Parsing and state changes are core's job. */
static size_t mactcp_recv_into_peer(const TCPStreamSlot *ts,
                                    PT_Peer_Internal *peer, int *left)
{
    size_t space;
    size_t got = 0;
    unsigned short unread;
    OSErr err;

    *left = 0;
    if (!ts->stream || !peer) return 0;
    unread = unread_bytes(ts);
    if (unread == 0) return 0;
    space = peer->tcp_recv_size - peer->tcp_recv_len;
    if (space > 0) {
        g_mactcp.recv_pb.tcpStream = ts->stream;
        g_mactcp.recv_pb.csParam.receive.commandTimeoutValue = 2;
        g_mactcp.recv_pb.csParam.receive.rcvBuff =
            (Ptr)(peer->tcp_recv_buf + peer->tcp_recv_len);
        g_mactcp.recv_pb.csParam.receive.rcvBuffLen =
            (unsigned short)(space < unread ? space : unread);
        err = PBControlSync((ParmBlkPtr)&g_mactcp.recv_pb);
        if (err == noErr) {
            got = g_mactcp.recv_pb.csParam.receive.rcvBuffLen;
            peer->tcp_recv_len += got;
        } else {
            CLOG_INFO("TCPRcv err %d peer=%s", (int)err,
                      peer->name[0] ? peer->name : "(unnamed)");
            return 0;
        }
    }
    *left = got < unread;
    return got;
}

/* Once-per-round work that is not a per-peer lifecycle transition:
   drain the two UDP sockets, handing datagrams straight to core. */
static void mactcp_drain_udp(PT_Context_Internal *ctx, UDPStreamSlot *us,
                             int discovery)
{
    int n;

    for (n = 0; n < UDP_DRAIN_MAX; n++) {
        if (!us->read_pending || us->read_pb.ioResult == inProgress) return;
        us->read_pending = 0;

        if (us->read_pb.ioResult == noErr) {
            Ptr data_ptr = us->read_pb.csParam.receive.rcvBuff;
            unsigned short data_len = us->read_pb.csParam.receive.rcvBuffLen;
            ip_addr src_addr = us->read_pb.csParam.receive.remoteHost;

            if (discovery) {
                pt_discovery_receive(ctx, data_ptr, data_len, src_addr);
            } else {
                pt_messaging_process_udp_data(ctx, data_ptr, data_len,
                                              src_addr);
            }

            /* The callback restarted discovery: the old buffer went with
               the old stream and read_pb is already reading again. */
            if (us->read_pending) return;

            g_mactcp.bfr_ret_pb.udpStream = us->stream;
            g_mactcp.bfr_ret_pb.csParam.receive.rcvBuff = data_ptr;
            PBControlSync((ParmBlkPtr)&g_mactcp.bfr_ret_pb);
        }

        issue_udp_read(us, g_mactcp.driver_ref);
    }
}

static void mactcp_poll_udp(PT_Context_Internal *ctx)
{
    mactcp_drain_udp(ctx, &g_mactcp.discovery_udp, 1);
    mactcp_drain_udp(ctx, &g_mactcp.message_udp, 0);
}

/* Event iterator (mirrors posix_next_event).  Returns 1 with *out filled,
   or 0 when the round is drained.  Core owns every state transition via
   pt_apply_platform_event(); the adapter only does I/O and reports what
   happened.  At most one event per stream per round: a stream carrying
   both DATA and a close flag is reported as a single CLOSED after the
   final bytes are drained, so no goodbye frame is lost. */
static int mactcp_next_event(PT_Context_Internal *ctx, PT_Event *out)
{
    int i;

    if (!g_mactcp.ev_started) {
        mactcp_poll_udp(ctx);
        g_mactcp.ev_started = 1;
        g_mactcp.ev_cursor = 0;
    }

    for (i = g_mactcp.ev_cursor; i < MAX_TCP_STREAMS; i++) {
        TCPStreamSlot *ts = &g_mactcp.tcp_streams[i];
        if (!ts->stream) continue;

        /* ---- Passive open completion (inbound accept) ---- */
        if (ts->state == STREAM_LISTENING &&
            ts->open_pb.ioResult != inProgress) {
            if (ts->open_pb.ioResult == noErr) {
                ip_addr remote_ip;
                PT_PlatformPeer ppeer;
                PT_Peer_Internal *adopted;

                g_mactcp.listener_count--;
                ts->state = STREAM_CONNECTED; /* tentative */
                remote_ip = ts->open_pb.csParam.open.remoteHost;

                memset(&ppeer, 0, sizeof(ppeer));
                ppeer.tcp_stream = ts;
                ts->owner = NULL;
                adopted = pt_handle_incoming_connection(ctx, remote_ip,
                                                        &ppeer);

                /* Every stream-freeing path clears owner, so a non-NULL
                   owner here can only be a re-entrant on_connected that
                   released this stream and dialled another peer onto the
                   same slot (mactcp_tcp_connect set owner): keep it. */
                if (adopted && adopted->platform_peer.tcp_stream == ts) {
                    ts->owner = adopted;
                }
                if (!ts->owner) {
                    abort_stream(i);
                }
            } else {
                g_mactcp.listener_count--;
                ts->state = STREAM_FREE;
                clear_events(ts);
            }
            continue; /* accept is handled inline; keep scanning */
        }

        /* ---- Active open completion -> CONNECTED event ---- */
        if (ts->state == STREAM_CONNECTING &&
            ts->open_pb.ioResult != inProgress) {
            PT_Peer_Internal *peer = ts->owner;

            if (ts->open_pb.ioResult == noErr && peer) {
                ts->state = STREAM_CONNECTED;
                g_mactcp.ev_cursor = i + 1;
                out->type = PT_EVT_CONNECTED;
                out->peer = peer;
                out->ok = 1;
                return 1;
            }
            if (peer) {
                /* failure: pt_complete_connect(ok=0) calls tcp_disconnect,
                   which aborts this stream — single abort, owned by core. */
                g_mactcp.ev_cursor = i + 1;
                out->type = PT_EVT_CONNECTED;
                out->peer = peer;
                out->ok = 0;
                return 1;
            }
            /* orphan stream (no owner): abort inline, no event */
            abort_stream(i);
            continue;
        }

        /* ---- Closed by us, close under way ---- */
        if (ts->state == STREAM_CLOSING) {
            if (pt_parting_over(&ts->parting, ctx)) abort_stream(i);
            else closing_step(i);
            continue;
        }

        /* ---- Connected stream ---- */
        if (ts->state != STREAM_CONNECTED) continue;

        reap_sends(ts);

        /* An ASR may run at any point here.  A byte is cleared only if it
           was seen set, and always before the work it asks for, so an
           event arriving later is either covered by that work or still
           set next round. */
        {
            int data = ts->ev_data;
            int closing = ts->ev_closing;
            int terminated = ts->ev_terminated;
            int left;
            size_t got;

            PT_ASR_WINDOW();
            if (data) ts->ev_data = 0;
            if (closing) ts->ev_closing = 0;
            if (terminated) ts->ev_terminated = 0;

            if (closing || terminated || ts->send_failed) {
                /* Drain the final bytes (incl. a buffered goodbye) so
                   core's pt_drain_disconnect can choose QUIT vs ERROR.
                   If they do not all fit, deliver DATA first and close on
                   a later round. */
                got = mactcp_recv_into_peer(ts, ts->owner, &left);
                g_mactcp.ev_cursor = i + 1;
                out->peer = ts->owner;
                if (left && got > 0) {
                    if (closing) ts->ev_closing = 1;
                    else ts->ev_terminated = 1;
                    out->type = PT_EVT_DATA;
                    return 1;
                }
                CLOG_INFO("TCP close stream=%d flags=%s peer=%s", i,
                          (terminated || ts->send_failed) ? "TERMINATED"
                                                          : "REMOTE_CLOSE",
                          (ts->owner && ts->owner->name[0]) ? ts->owner->name
                                                            : "(unnamed)");
                out->type = PT_EVT_CLOSED;
                return 1;
            }

            if (data) {
                got = mactcp_recv_into_peer(ts, ts->owner, &left);
                if (left) ts->ev_data = 1;
                if (got > 0) {
                    g_mactcp.ev_cursor = i + 1;
                    out->type = PT_EVT_DATA;
                    out->peer = ts->owner;
                    return 1;
                }
            }
        }
        /* nothing for this stream this round: keep scanning */
    }

    /* Round drained: re-arm the listener if needed, reset for next round. */
    if (g_mactcp.listen_active && g_mactcp.listener_count <= 0) {
        re_listen();
    }
    g_mactcp.ev_started = 0;
    out->type = PT_EVT_NONE;
    out->peer = NULL;
    return 0;
}

/* ------------------------------------------------------------------ */
/* Ops table                                                           */
/* ------------------------------------------------------------------ */

static PT_PlatformOps mactcp_ops = {
    mactcp_init,
    mactcp_shutdown,
    mactcp_udp_broadcast,
    mactcp_udp_send,
    mactcp_udp_listen,
    mactcp_tcp_listen,
    mactcp_tcp_connect,
    mactcp_tcp_send,
    mactcp_tcp_disconnect,
    mactcp_cleanup_streams,
    mactcp_next_event
};

PT_PlatformOps *mactcp_get_ops(void)
{
    return &mactcp_ops;
}

#endif /* PT_PLATFORM_MACTCP */
