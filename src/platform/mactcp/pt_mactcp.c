/*
 * pt_mactcp.c -- MacTCP platform backend
 *
 * Async parameter blocks + polling. ioCompletion=NULL on all PBs.
 * ASR sets volatile flags only; processing happens in poll.
 *
 * Built for 68k and PPC Macs with MacTCP, System 6.0.8 and later.
 */

#include "pt_internal.h"  /* IWYU pragma: keep: used under the #ifdef */
#include "../mac/pt_mac.h"
#include "pt_copy.h"

#ifdef PT_PLATFORM_MACTCP

#include <MacTCP.h>
#include <Devices.h>
#include <Memory.h>
#include <Events.h>
#include <Files.h>
#include <Notification.h>

/* ------------------------------------------------------------------ */
/* Constants                                                           */
/* ------------------------------------------------------------------ */

#define MACTCP_DRIVER_NAME  ((StringPtr)"\004.IPP")
/* "at least 2N + 256 bytes", N the largest datagram (1404) */
#define UDP_BUF_SIZE        3072
/* Messages get more: MacTCP drops what does not fit until the next poll. */
#define UDP_MSG_BUF_SIZE    8192
/* Reads kept outstanding per socket.  MacTCP finishes a read at interrupt
   time, so one read would bring one datagram a poll however many wait. */
#define UDP_READS           16
#define MAX_TCP_STREAMS     (PT_MAC_MAX_PEERS + 1)
/* A passive open takes one call and a second caller is refused, so this
   many streams wait, where there are free ones: as many callers can come in
   one instant, as with Open Transport. */
#define MAX_LISTENERS       4
#define SEND_PBS            2       /* sends in flight per stream */
/* The core drops a silent peer sooner; a send only has to outlast a lossy
   patch.  A close is given up sooner. */
#define SEND_ULP_SECONDS    PT_TCP_STALLED
#define CLOSE_ULP_SECONDS   PT_TCP_TIMEOUT
/* Datagrams per socket per poll. A slow Mac may poll only three times a second
   while its peers send fifteen each: whatever is left waits a whole frame, and
   the application falls behind. */
#define UDP_DRAIN_MAX       32
#define CLOSING_DRAIN_MAX   8       /* receives per closing step */

#define UDP_TX_BLOCKS       4       /* UDPWrites in flight; [0] broadcast only */
/* The wait at quit for a write or a release, when the memory it touches can
   be left behind; and how long before the user is told, when it cannot. */
#define UDP_QUIT_TICKS      180
#define LEAVE_TICKS         6       /* for the goodbye to go before the links */
#define UDP_NOTICE_TICKS    600
/* System heap left to others when the receive buffer goes there too. */
#define SYS_HEAP_SPARE      8192L
#define RETRY_TICKS         60      /* between attempts to create a stream */

/* Tests define this to run code where an ASR could interrupt the poll. */
#ifndef PT_ASR_WINDOW
#define PT_ASR_WINDOW()     ((void)0)
#endif
#ifndef PT_ROUND_WINDOW
#define PT_ROUND_WINDOW()   ((void)0)
#endif


/* ------------------------------------------------------------------ */
/* Per-stream state                                                    */
/* ------------------------------------------------------------------ */

#define END_CLOSING     1
#define END_TERMINATED  2
#define END_FAILED      4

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
    unsigned char ending;       /* END_ bits seen before this round's UDP */
    PT_Link     link;
    unsigned char send_busy[SEND_PBS];
    unsigned char send_failed;
    unsigned char close_sent;   /* TCPClose issued, in send_pb[0] */
    unsigned char peer_closed;  /* the peer's FIN has arrived */
    const unsigned char *send_buf;  /* what its sends in flight read */
} TCPStreamSlot;

/* What a stream's ASR is given: it can reach no globals on a 68k.  Beside the
   slot and not in it, where a pointer more costs an SE 28 us a poll. */
typedef struct {
    TCPStreamSlot *ts;
    const PT_Wake *wake;        /* to end the program's sleep */
} AsrArg;

typedef struct {
    StreamPtr   stream;
    UDPiopb    *read_pb;        /* UDP_READS of them, used in turn */
    int         next_read;      /* the oldest */
    volatile int released;      /* set by a release, perhaps in a callback */
    Ptr         buffer;
    unsigned short buffer_len;
    unsigned short port;
    unsigned char restart;      /* to be released (if open) and created */
    unsigned char listening;    /* keep a read outstanding */
    unsigned char survives;     /* its memory is in the system heap */
    unsigned long retry_at;     /* after a failed create */
    int         reading;        /* its reads are outstanding */
} UDPStreamSlot;

/* A UDPWrite in flight.  MacTCP may sit on one while ARP looks for a host,
   so writes are asynchronous, each with its own copy of the datagram. */
typedef struct {
    UDPiopb     pb;
    wdsEntry    wds[2];
    unsigned char data[1 + PT_UDP_HEADER_SIZE + PT_MAX_FAST_SIZE];
    unsigned char busy;
} UDPTxBlock;

/* The memory the driver reads or writes for UDP.  A UDPWrite cannot be
   aborted and its stream cannot be released while one is pending, so a stream
   with a write stuck can only be left open at quit, and its memory with it, in
   the system heap.  Every write therefore goes out on the discovery stream:
   that one needs about 10 KB there, which a System 6 Mac has, and the message
   stream only reads, so it can always be released. */
typedef struct {
    UDPTxBlock  tx[UDP_TX_BLOCKS];
    UDPiopb     release_pb[2];  /* for the releases at quit */
    UDPiopb     read_pb[UDP_READS];
    char        rcv[UDP_BUF_SIZE];
} UDPOutMemory;

typedef struct {
    UDPiopb     read_pb[UDP_READS];
    char        rcv[UDP_MSG_BUF_SIZE];
} UDPInMemory;

/* the platform layer keeps this much back for them */
typedef char udp_memory_fits_budget[
    sizeof(UDPOutMemory) + sizeof(UDPInMemory) <= PT_MACTCP_UDP_BYTES ? 1 : -1];

/* ------------------------------------------------------------------ */
/* Platform state                                                      */
/* ------------------------------------------------------------------ */

typedef struct {
    short         driver_ref;

    TCPStreamSlot tcp_streams[MAX_TCP_STREAMS];
    int           listen_active;
    unsigned short stream_buf;      /* each stream's receive buffer */
    unsigned long tcp_retry_at;     /* after a failed TCPCreate */
    char pool_short;                /* a stream is missing */
    OSErr         create_err;       /* why the last create failed */

    UDPOutMemory *udp_out;
    UDPInMemory  *udp_in;
    NMRec         notice;           /* "cannot quit yet" */
    unsigned char notice_up;
    unsigned char warn_quit;        /* tell the program, at its first poll */
    UDPStreamSlot discovery_udp;
    UDPStreamSlot message_udp;

    TCPNotifyUPP  tcp_upp;
    PT_Wake       wake;
    int           listener_count; /* track active listeners to avoid re-scan */

    /* Reusable param blocks for hot-path operations (avoid per-call memset) */
    TCPiopb       recv_pb;     /* TCPRcv in poll loop */
    TCPiopb       status_pb;   /* TCPStatus before TCPRcv */
    UDPiopb       bfr_ret_pb;  /* UDPBfrReturn in poll loop */

    /* next_event() iterator state: UDP + accepts handled once per round,
       then one per-stream lifecycle event handed back per call. */
    int           ev_cursor;   /* next TCP stream index to examine */
    int             open;       /* between PT_Init and PT_Shutdown */
    AsrArg          asr[MAX_TCP_STREAMS];
} MacTCPState;

static MacTCPState g_mactcp;

/* ------------------------------------------------------------------ */
/* ASR callbacks (interrupt time -- set flags only)                     */
/* ------------------------------------------------------------------ */

static pascal void tcp_asr(StreamPtr stream, unsigned short event,
                           Ptr userDataPtr, unsigned short terminReason,
                           ICMPReport *icmpMsg)
{
    const AsrArg *arg = (const AsrArg *)userDataPtr;
    TCPStreamSlot *ts = arg->ts;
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
    default:
        return;
    }
    pt_mac_wake(arg->wake);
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
    if (err != noErr) {
        CLOG_DEBUG("TCPCreate failed, port %u, error %d",
                  (unsigned)PT_TCP_PORT, (int)err);
        g_mactcp.create_err = err;
        return 0;
    }

    return pb.tcpStream;
}

/* No notify routine: our code is gone after quit, and a stream may not be. */
static StreamPtr create_udp_stream(short driverRef, Ptr buffer,
                                   unsigned short bufLen,
                                   unsigned short localPort)
{
    UDPiopb pb;
    OSErr err;

    memset(&pb, 0, sizeof(pb));
    pb.ioCRefNum = driverRef;
    pb.csCode = UDPCreate;
    pb.csParam.create.rcvBuff = buffer;
    pb.csParam.create.rcvBuffLen = bufLen;
    pb.csParam.create.localPort = localPort;

    err = PBControlSync((ParmBlkPtr)&pb);
    if (err != noErr) {
        CLOG_DEBUG("UDPCreate failed, port %u, error %d",
                  (unsigned)localPort, (int)err);
        g_mactcp.create_err = err;
        return 0;
    }

    return pb.udpStream;
}

/* Forget the previous connection's events.  Called before a stream gets a
   new open, so anything a late ASR left behind cannot reach the next one. */
static void clear_events(TCPStreamSlot *ts)
{
    /* mull-ignore-next: cxx_assign_const, a stale flag costs a TCPStatus */
    ts->ev_data = 0;
    ts->ev_closing = 0;
    ts->ev_terminated = 0;
    /* mull-ignore-next: cxx_assign_const, set afresh each round */
    ts->ending = 0;
    ts->close_sent = 0;
    ts->peer_closed = 0;
}

static void reset_send_state(TCPStreamSlot *ts)
{
    int i;
    for (i = 0; i < SEND_PBS; i++) ts->send_busy[i] = 0;
    ts->send_failed = 0;
}

/* Collect finished sends.  Returns how many are still in flight. */
static int reap_sends(TCPStreamSlot *ts)
{
    int i;
    int busy = 0;

    for (i = 0; i < SEND_PBS; i++) {
        if (!ts->send_busy[i]) continue;
        if (ts->send_pb[i].ioResult == inProgress) {
            /* mull-ignore-next: cxx_post_inc_to_post_dec, only told from 0 and full */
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

    if (ts->link.state == PT_LINK_LISTENING) {
        g_mactcp.listener_count--;
    }
    memset(&pb, 0, sizeof(pb));
    pb.ioCRefNum = g_mactcp.driver_ref;
    pb.tcpStream = ts->stream;
    pb.csCode = TCPAbort;
    PBControlSync((ParmBlkPtr)&pb);
    /* It ends a pending open too.  Should one still be pending, MacTCP
       may yet write into its block: stream_link holds the stream back. */
    if (ts->open_pb.ioResult == inProgress) {
        CLOG_WARN("TCPAbort left an open pending, stream %d held back", idx);
    }

    /* TCPAbort terminates outstanding sends, so their blocks are ours. */
    reset_send_state(ts);
    pt_link_to(&ts->link, PT_LINK_FREE);
}

static void closing_step(int idx);

static PT_Link *stream_link(int i)
{
    TCPStreamSlot *ts = &g_mactcp.tcp_streams[i];
    if (!ts->stream || (ts->link.state == PT_LINK_FREE &&
                        ts->open_pb.ioResult == inProgress)) return NULL;
    return &ts->link;
}

static const PT_LinkPool g_streams = {
    MAX_TCP_STREAMS, stream_link, abort_stream, closing_step
};

static void issue_passive_open(int idx, short driverRef,
                               tcp_port localPort)
{
    TCPStreamSlot *ts = &g_mactcp.tcp_streams[idx];

    memset(&ts->open_pb, 0, sizeof(ts->open_pb));
    ts->open_pb.ioCRefNum = driverRef;
    ts->open_pb.tcpStream = ts->stream;
    ts->open_pb.csCode = TCPPassiveOpen;
    ts->open_pb.csParam.open.localPort = localPort;
    ts->open_pb.ioCompletion = NULL;

    clear_events(ts);
    PBControlAsync((ParmBlkPtr)&ts->open_pb);
    pt_link_to(&ts->link, PT_LINK_LISTENING);
    g_mactcp.listener_count++;
}

/* Only the first listener cuts a close short for its stream. */
static void re_listen(void)
{
    int i;
    if (!g_mactcp.listen_active) return;

    if (g_mactcp.listener_count == 0) {
        i = pt_link_take(&g_streams);
        if (i < 0) return;
        issue_passive_open(i, g_mactcp.driver_ref, PT_TCP_PORT);
    }
    for (i = 0; i < MAX_TCP_STREAMS &&
         g_mactcp.listener_count < MAX_LISTENERS; i++) {
        const PT_Link *link = stream_link(i);
        if (link && link->state == PT_LINK_FREE) {
            issue_passive_open(i, g_mactcp.driver_ref, PT_TCP_PORT);
        }
    }
}

static void issue_udp_read(UDPStreamSlot *us, int which)
{
    UDPiopb *pb = &us->read_pb[which];

    /* what a read takes in, set again each time; the rest stands, and
       clearing the whole block is most of the reissue on a 68000.  No time
       limit: UDPRelease cancels it */
    pb->csParam.receive.timeOut = 0;
    pb->csParam.receive.secondTimeStamp = 0;
    pb->csParam.receive.userDataPtr = NULL;
    pb->ioCompletion = NULL;

    PBControlAsync((ParmBlkPtr)pb);
}

/* Only with none outstanding: a second read on a block still queued would
   corrupt MacTCP's queue. */
static void start_udp_reads(UDPStreamSlot *us)
{
    int i;

    us->next_read = 0;
    us->reading = 1;
    for (i = 0; i < UDP_READS; i++) {
        UDPiopb *pb = &us->read_pb[i];

        memset(pb, 0, sizeof(*pb));
        pb->ioCRefNum = g_mactcp.driver_ref;
        pb->udpStream = us->stream;
        pb->csCode = UDPRead;
        issue_udp_read(us, i);
    }
}

/* A UDPWrite still waiting on this stream? */
static int udp_writing(const UDPStreamSlot *us)
{
    int i;

    /* mull-ignore-next: cxx_lt_to_le, one past is the sanitizers' */
    for (i = 0; i < UDP_TX_BLOCKS; i++) {
        const UDPTxBlock *tx = &g_mactcp.udp_out->tx[i];
        if (tx->busy && tx->pb.udpStream == us->stream &&
            tx->pb.ioResult == inProgress) return 1;
    }
    return 0;
}

/* Only with no write pending.  Cancels the outstanding reads. */
static void udp_release(UDPStreamSlot *us)
{
    UDPiopb upb;

    memset(&upb, 0, sizeof(upb));
    upb.ioCRefNum = g_mactcp.driver_ref;
    upb.udpStream = us->stream;
    upb.csCode = UDPRelease;
    PBControlSync((ParmBlkPtr)&upb);
    us->stream = 0;
    us->reading = 0;
    us->released = 1;
}

/* Carry a restart as far as it can go without waiting. */
static void udp_step(PT_Context_Internal *ctx, UDPStreamSlot *us)
{
    if (!us->restart) return;
    if (us->stream) {
        if (udp_writing(us)) return;
        udp_release(us);
    /* mull-ignore-next: cxx_lt_to_le, one tick either way */
    } else if ((long)(TickCount() - us->retry_at) < 0) {
        return;
    }
    us->stream = create_udp_stream(g_mactcp.driver_ref, us->buffer,
                                   us->buffer_len, us->port);
    if (!us->stream) {
        if (pt_warn_due(ctx, &ctx->pool_warned)) {
            CLOG_WARN("Cannot open UDP port %u, error %d; will retry",
                      (unsigned)us->port, (int)g_mactcp.create_err);
        }
        us->retry_at = TickCount() + RETRY_TICKS;
        return;
    }
    us->restart = 0;
    if (us->listening) start_udp_reads(us);
}

/* ------------------------------------------------------------------ */
/* PT_PlatformOps implementation                                       */
/* ------------------------------------------------------------------ */

/* The stream pool: one per peer slot plus the listener.  Returns how many
   opened; *wanted says how many were asked for. */
static int open_tcp_pool(const PT_Context_Internal *ctx, int *wanted)
{
    int i;
    int count = ctx->max_links + 1;

    *wanted = count;
    g_mactcp.stream_buf = (unsigned short)
        PT_MACTCP_STREAM_BUF(ctx->peers[0].tcp_send_size);
    for (i = 0; i < count; i++) {
        TCPStreamSlot *ts = &g_mactcp.tcp_streams[i];

        ts->buffer = NewPtrClear(g_mactcp.stream_buf);
        if (!ts->buffer) break;
        ts->stream = create_tcp_stream(g_mactcp.driver_ref, ts->buffer,
                                       g_mactcp.stream_buf, g_mactcp.tcp_upp,
                                       (Ptr)&g_mactcp.asr[i]);
        if (!ts->stream) {
            DisposePtr(ts->buffer);
            ts->buffer = NULL;
            break;
        }
    }
    return i;
}

/* A block the driver will use, in the system heap if asked and it fits. */
static void *udp_block(size_t n, int in_sys, unsigned char *survives)
{
    Ptr p = in_sys ? NewPtrSysClear((Size)n) : NULL;

    *survives = p != NULL;
    return p ? p : NewPtrClear((Size)n);
}

/* What the writes touch must survive us; the receive buffer for messages does
   so too where the system heap has room to spare. */
static int alloc_udp_memory(void)
{
    UDPStreamSlot *out = &g_mactcp.discovery_udp;
    int spare;

    g_mactcp.udp_out = (UDPOutMemory *)udp_block(sizeof(UDPOutMemory), 1,
                                                 &out->survives);
    if (!g_mactcp.udp_out) return 0;
    if (!out->survives) {
        CLOG_WARN("No system heap; quitting may wait for the network");
        g_mactcp.warn_quit = 1;
    }
    spare = out->survives &&
            FreeMemSys() >= (long)sizeof(UDPInMemory) + SYS_HEAP_SPARE;
    g_mactcp.udp_in = (UDPInMemory *)udp_block(
        sizeof(UDPInMemory), spare, &g_mactcp.message_udp.survives);
    return g_mactcp.udp_in != NULL;
}

/* Why the last UDP port could not be had. */
static PT_Status udp_open_status(void)
{
    return g_mactcp.create_err == duplicateSocket ? PT_ERR_PORT_TAKEN
                                                  : PT_ERR_INIT;
}

/* One UDP stream: 1 if it opened. */
static int open_udp(UDPStreamSlot *us, int which, unsigned short port)
{
    us->buffer = which ? g_mactcp.udp_in->rcv : g_mactcp.udp_out->rcv;
    us->buffer_len = which ? UDP_MSG_BUF_SIZE : UDP_BUF_SIZE;
    us->read_pb = which ? g_mactcp.udp_in->read_pb : g_mactcp.udp_out->read_pb;
    us->port = port;
    us->stream = create_udp_stream(g_mactcp.driver_ref, us->buffer,
                                   us->buffer_len, port);
    if (!us->stream) {
        CLOG_ERR("Cannot open UDP port %u, error %d", (unsigned)port,
                 (int)g_mactcp.create_err);
    }
    return us->stream != 0;
}

/* Everything on every mounted volume to disk. */
static void flush_volumes(void)
{
    HParamBlockRec pb;
    short i;

    /* mull-ignore-next: cxx_lt_to_le, a bound no Mac reaches */
    for (i = 1; i < 32; i++) {
        memset(&pb, 0, sizeof(pb));
        pb.volumeParam.ioVolIndex = i;
        if (PBHGetVInfoSync(&pb) != noErr) return;
        FlushVol(NULL, pb.volumeParam.ioVRefNum);
    }
}

/* Waiting on the driver for memory that goes when we do: there is no safe way
   out.  Make switching off harmless, and say so. */
static void tell_user(void)
{
    static unsigned char text[] =
        "?The network has not finished and this program cannot quit safely. "
        "Save other work, then restart the Mac.";

    CLOG_ERR("The network driver is stuck; restart the Mac");
    flush_volumes();
    text[0] = (unsigned char)(sizeof(text) - 2);
    g_mactcp.notice.qType = nmType;
    g_mactcp.notice.nmSound = (Handle)-1L;      /* the Mac's own beep */
    g_mactcp.notice.nmStr = (StringPtr)text;
    NMInstall(&g_mactcp.notice);
    g_mactcp.notice_up = 1;
}

/* One turn of a wait at quit, begun at the tick given. */
static void quit_wait(unsigned long start)
{
    EventRecord ev;

    if (!g_mactcp.notice_up && TickCount() - start >= UDP_NOTICE_TICKS)
        tell_user();
    /* mull-ignore-next: cxx_remove_void_call, yields to the Mac */
    SystemTask();
    /* takes no event; the notice shows, and MultiFinder runs the others */
    if (g_mactcp.notice_up) (void)GetNextEvent(0, &ev);
}

/* Wait for every write to finish.  "Before UDPRelease is called, you must
   make sure that all pending UDPWrite commands have been completed.  There is
   no way to abort a UDPWrite command in progress" (MacTCP Programmer's
   Guide).  So memory that goes away with us is waited on for as long as it
   takes; only system heap memory can be walked away from. */
static void wait_for_writes(void)
{
    const UDPStreamSlot *us = &g_mactcp.discovery_udp;
    unsigned long start = TickCount();

    while (udp_writing(us) &&
           (TickCount() - start < UDP_QUIT_TICKS || !us->survives))
        quit_wait(start);
}

/* The release at quit, with the same rule: a driver that stopped sending may
   not answer this either.  1 if the stream is gone. */
static int udp_release_at_quit(UDPStreamSlot *us, UDPiopb *pb)
{
    unsigned long start = TickCount();

    memset(pb, 0, sizeof(*pb));
    pb->ioCRefNum = g_mactcp.driver_ref;
    pb->udpStream = us->stream;
    pb->csCode = UDPRelease;
    PBControlAsync((ParmBlkPtr)pb);
    while (pb->ioResult == inProgress) {
        if (us->survives && TickCount() - start >= UDP_QUIT_TICKS) return 0;
        quit_wait(start);
    }
    us->stream = 0;
    return 1;
}

/* Release both UDP streams.  One whose write or release is stuck stays open if
   its memory is in the system heap, and its port is then taken until restart;
   otherwise quitting waits for the driver. */
static void close_udp(void)
{
    UDPStreamSlot *both[2];
    int i;

    if (!g_mactcp.udp_out) return;
    /* the reader first: nothing is ever written on it */
    both[0] = &g_mactcp.message_udp;
    both[1] = &g_mactcp.discovery_udp;
    wait_for_writes();
    for (i = 0; i < 2; i++) {
        if (!both[i]->stream) continue;
        if (udp_writing(both[i])) {
            CLOG_WARN("UDPWrite stuck; port %u left open", both[i]->port);
        } else if (!udp_release_at_quit(both[i],
                                        &g_mactcp.udp_out->release_pb[i])) {
            CLOG_WARN("UDPRelease stuck; port %u left open", both[i]->port);
        }
    }
    if (g_mactcp.notice_up) NMRemove(&g_mactcp.notice);
    g_mactcp.notice_up = 0;
    if (!both[0]->stream && g_mactcp.udp_in)
        DisposePtr((Ptr)g_mactcp.udp_in);
    /* the release blocks are in here: only when nothing is left */
    if (!both[0]->stream && !both[1]->stream)
        DisposePtr((Ptr)g_mactcp.udp_out);
    g_mactcp.udp_out = NULL;
    g_mactcp.udp_in = NULL;
}

/* Release the TCP streams (an implicit abort) and their buffers. */
static void close_tcp_pool(void)
{
    int i;
    TCPiopb pb;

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
            ts->buffer = NULL;
        }
    }
}

/* Release everything, after PT_Shutdown or a failed init.  Ours is the
   order MacTCP asks for: streams, then memory, then the notify routine. */
static void release_all(void)
{
    close_tcp_pool();
    close_udp();
    if (g_mactcp.tcp_upp) {
        DisposeTCPNotifyUPP(g_mactcp.tcp_upp);
        g_mactcp.tcp_upp = NULL;
    }
}

/* Reusable param blocks for the poll loop: only stream, buffer and length
   change per call. */
static void init_param_blocks(void)
{
    g_mactcp.recv_pb.ioCRefNum = g_mactcp.driver_ref;
    g_mactcp.recv_pb.csCode = TCPRcv;
    g_mactcp.recv_pb.ioCompletion = NULL;
    g_mactcp.status_pb.ioCRefNum = g_mactcp.driver_ref;
    g_mactcp.status_pb.csCode = TCPStatus;
    g_mactcp.status_pb.ioCompletion = NULL;
    g_mactcp.bfr_ret_pb.ioCRefNum = g_mactcp.driver_ref;
    g_mactcp.bfr_ret_pb.csCode = UDPBfrReturn;
}

/* ------------------------------------------------------------------ */

static PT_Status mactcp_init(PT_Context_Internal *ctx)
{
    int i;
    int count;
    OSErr err;
    PT_Status status = PT_ERR_INIT;

    if (g_mactcp.open) {
        CLOG_ERR("%s", PT_RUNNING_TEXT);
        return PT_ERR_ALREADY_RUNNING;
    }
    memset(&g_mactcp, 0, sizeof(g_mactcp));

    /* Open MacTCP driver */
    err = open_mactcp_driver(&g_mactcp.driver_ref);
    if (err != noErr) {
        CLOG_ERR("Failed to open MacTCP driver: %d", (int)err);
        return PT_ERR_NO_NETWORK;
    }

    /* Get local IP */
    ctx->local_ip = get_my_ip(g_mactcp.driver_ref);
    if (ctx->local_ip == 0) {
        CLOG_ERR("Failed to get local IP");
        return PT_ERR_NO_NETWORK;
    }

    /* Create UPPs */
    pt_mac_wake_init(&g_mactcp.wake);
    for (i = 0; i < MAX_TCP_STREAMS; i++) {
        g_mactcp.asr[i].ts = &g_mactcp.tcp_streams[i];
        g_mactcp.asr[i].wake = &g_mactcp.wake;
    }
    g_mactcp.tcp_upp = NewTCPNotifyUPP(tcp_asr);
    if (!g_mactcp.tcp_upp || !alloc_udp_memory()) {
        CLOG_ERR("Out of memory");
        status = PT_ERR_NO_MEMORY;
        goto fail;
    }

    i = open_tcp_pool(ctx, &count);
    if (i == 0) {
        CLOG_ERR("No TCP streams on port %u, error %d",
                  (unsigned)PT_TCP_PORT, (int)g_mactcp.create_err);
        goto fail;
    }
    if (i < count) {
        CLOG_WARN("Only %d of %d TCP streams, port %u, error %d", i, count,
                  (unsigned)PT_TCP_PORT, (int)g_mactcp.create_err);
    }

    if (!open_udp(&g_mactcp.discovery_udp, 0, PT_DISCOVERY_PORT) ||
        !open_udp(&g_mactcp.message_udp, 1, PT_UDP_MSG_PORT)) {
        status = udp_open_status();
        goto fail;
    }


    CLOG_INFO("MacTCP initialized (IP: %lu.%lu.%lu.%lu)",
              (ctx->local_ip >> 24) & 0xFF,
              (ctx->local_ip >> 16) & 0xFF,
              (ctx->local_ip >> 8) & 0xFF,
              ctx->local_ip & 0xFF);

    init_param_blocks();
    pt_mac_leave_watch(ctx);
    g_mactcp.open = 1;
    return PT_OK;

fail:
    release_all();
    return status;
}

/* ------------------------------------------------------------------ */
/* Stream cleanup for rediscovery                                      */
/* ------------------------------------------------------------------ */

static void mactcp_cleanup_streams(PT_Context_Internal *ctx)
{
    int i;
    TCPiopb pb;

    CLOG_INFO("Cleaning up streams for rediscovery");

    /* TCP: TCPRelease each stream, then recreate fresh.
     * TCPRelease does implicit abort per MacTCP docs line 4012.
     * Buffer ownership returns to us (line 2440) -- reuse for
     * fresh TCPCreate (zero allocation per Principle V). */
    for (i = 0; i < MAX_TCP_STREAMS; i++) {
        TCPStreamSlot *ts = &g_mactcp.tcp_streams[i];
        /* a close under way finishes, or times out, by itself */
        if (ts->stream && ts->link.state != PT_LINK_PARTING) {
            memset(&pb, 0, sizeof(pb));
            pb.ioCRefNum = g_mactcp.driver_ref;
            pb.tcpStream = ts->stream;
            pb.csCode = TCPRelease;
            PBControlSync((ParmBlkPtr)&pb);
            /* Buffer returned -- reuse for fresh stream */
            ts->stream = create_tcp_stream(g_mactcp.driver_ref,
                                           ts->buffer, g_mactcp.stream_buf,
                                           g_mactcp.tcp_upp,
                                           (Ptr)&g_mactcp.asr[i]);
            if (!ts->stream) g_mactcp.pool_short = 1;
            /* a listener's; its sends and events are clear already */
            pt_link_to(&ts->link, PT_LINK_FREE);
        }
    }
    g_mactcp.listener_count = 0;

    /* UDP: now if no write is pending, else from a later poll. */
    g_mactcp.discovery_udp.restart = 1;
    /* mull-ignore-next: cxx_assign_const, cxx_replace_scalar_call, past */
    g_mactcp.discovery_udp.retry_at = TickCount();
    g_mactcp.message_udp.restart = 1;
    /* mull-ignore-next: cxx_assign_const, cxx_replace_scalar_call, past */
    g_mactcp.message_udp.retry_at = TickCount();
    CLOG_INFO("Stream cleanup complete");
}

/* A stream that could not be recreated is tried again. */
static void heal_tcp_pool(PT_Context_Internal *ctx)
{
    int i;

    if (!g_mactcp.pool_short ||
        (long)(TickCount() - g_mactcp.tcp_retry_at) < 0) return;
    for (i = 0; i < MAX_TCP_STREAMS; i++) {   /* mull-ignore: cxx_lt_to_le */
        TCPStreamSlot *ts = &g_mactcp.tcp_streams[i];
        if (ts->stream || !ts->buffer) continue;
        ts->stream = create_tcp_stream(g_mactcp.driver_ref, ts->buffer,
                                       g_mactcp.stream_buf, g_mactcp.tcp_upp,
                                       (Ptr)&g_mactcp.asr[i]);
        if (!ts->stream) {
            if (pt_warn_due(ctx, &ctx->pool_warned)) {
                CLOG_WARN("Cannot reopen a TCP stream, error %d; will retry",
                          (int)g_mactcp.create_err);
            }
            g_mactcp.tcp_retry_at = TickCount() + RETRY_TICKS;
            return;
        }
    }
    g_mactcp.pool_short = 0;
}

/* The leave is only queued when PT_Shutdown gets here.  A link reset before it
   is sent reads at the far end as an error, not a quit.  A few ticks only:
   close_udp has the patience for a driver that does not answer. */
static void send_leave_first(void)
{
    unsigned long start = TickCount();

    while (udp_writing(&g_mactcp.discovery_udp) &&
           TickCount() - start < LEAVE_TICKS)
        SystemTask();
}

static void mactcp_shutdown(PT_Context_Internal *ctx)
{
    pt_mac_leave_unwatch();
    send_leave_first();
    release_all();
    g_mactcp.open = 0;
}

/* Queue a datagram without waiting.  With every block still in flight it is
   dropped: UDP traffic is allowed to be lost. */
static PT_Status udp_write_async(ip_addr host, unsigned short port,
                                 const void *data, size_t len, int first)
{
    const UDPStreamSlot *us = &g_mactcp.discovery_udp;  /* see UDPOutMemory */
    UDPTxBlock *tx = NULL;
    int i;

    /* nothing new on a stream waiting to be released */
    if (!us->stream || us->restart || len >= sizeof(tx->data))
        return PT_ERR_SEND_FAILED;
    for (i = first; i < UDP_TX_BLOCKS; i++) {
        if (!g_mactcp.udp_out->tx[i].busy ||
            g_mactcp.udp_out->tx[i].pb.ioResult != inProgress) {
            tx = &g_mactcp.udp_out->tx[i];
            break;
        }
    }
    if (!tx) return PT_ERR_QUEUE_FULL;

    tx->wds[0].length = (unsigned short)len;
    tx->wds[0].ptr = (Ptr)pt_copy_alike(tx->data, data, len);
    tx->wds[1].length = 0;
    tx->wds[1].ptr = NULL;

    /* Every field the driver reads is set here, reserved ones too: clearing
       the whole block is 756 cycles of a fast send on a 68000. */
    tx->pb.ioCRefNum = g_mactcp.driver_ref;
    tx->pb.udpStream = us->stream;
    tx->pb.csCode = UDPWrite;
    tx->pb.csParam.send.remoteHost = host;
    tx->pb.csParam.send.remotePort = port;
    tx->pb.csParam.send.wdsPtr = (Ptr)tx->wds;
    tx->pb.csParam.send.checkSum = 1;
    tx->pb.csParam.send.reserved = 0;
    tx->pb.csParam.send.sendLength = 0;
    tx->pb.csParam.send.userDataPtr = NULL;
    tx->pb.csParam.send.localPort = 0;
    tx->pb.ioCompletion = NULL;

    tx->busy = 1;
    PBControlAsync((ParmBlkPtr)&tx->pb);
    if (tx->pb.ioResult == noErr || tx->pb.ioResult == inProgress)
        return PT_OK;
    return PT_ERR_SEND_FAILED;
}

static PT_Status mactcp_udp_broadcast(PT_Context_Internal *ctx,
                                      unsigned short port,
                                      const void *data, size_t len)
{
    (void)ctx;

    return udp_write_async(0xFFFFFFFF, port, data, len, 0);
}

static PT_Status mactcp_udp_send(PT_Context_Internal *ctx,
                                 const PT_Peer_Internal *peer,
                                 unsigned short port,
                                 const void *data, size_t len)
{
    (void)ctx;

    return udp_write_async(peer->ip_addr, port, data, len, 1);
}

static PT_Status mactcp_udp_listen(PT_Context_Internal *ctx,
                                   unsigned short port)
{
    UDPStreamSlot *us;

    /* mull-ignore-next: cxx_eq_to_ne, core asks for both together */
    us = (port == PT_DISCOVERY_PORT) ?
         &g_mactcp.discovery_udp : &g_mactcp.message_udp;

    us->listening = 1;
    udp_step(ctx, us);
    if (!us->stream) return udp_open_status();
    if (!us->reading) start_udp_reads(us);
    return PT_OK;
}

static PT_Status mactcp_tcp_listen(PT_Context_Internal *ctx)
{
    (void)ctx;

    g_mactcp.listen_active = 1;
    if (g_mactcp.listener_count > 0) return PT_OK;

    re_listen();
    if (g_mactcp.listener_count == 0) {
        CLOG_WARN("No free TCP streams for listener");
        return PT_ERR_NO_ROOM;
    }

    CLOG_INFO("Listening on TCP port %d (%d streams)", PT_TCP_PORT,
              g_mactcp.listener_count);
    return PT_OK;
}

/* The first stream that listens, or -1.  With waiting set, only one that no
   call has reached yet. */
static int a_listener(int waiting)
{
    int i;
    for (i = 0; i < MAX_TCP_STREAMS; i++) {   /* mull-ignore: cxx_lt_to_le */
        const TCPStreamSlot *ts = &g_mactcp.tcp_streams[i];
        if (ts->stream && ts->link.state == PT_LINK_LISTENING &&
            (!waiting || ts->open_pb.ioResult == inProgress)) return i;
    }
    return -1;
}

/* A stream for a dial: a free one, then a listener that can be spared,
   then one whose close is cut short, and last the only listener. */
static int stream_for_dial(void)
{
    int i = -1;

    if (g_mactcp.listener_count > 1) {
        for (i = 0; i < MAX_TCP_STREAMS; i++) {
            if (stream_link(i) &&
                stream_link(i)->state == PT_LINK_FREE) return i;
        }
        i = a_listener(1);
        if (i >= 0) abort_stream(i);
        if (i >= 0 && !stream_link(i)) i = -1;
    }
    if (i < 0) i = pt_link_take(&g_streams);
    if (i < 0) {
        i = a_listener(0);
        if (i >= 0) abort_stream(i);
        if (i >= 0 && !stream_link(i)) i = -1;
    }
    return i;
}

static PT_Status mactcp_tcp_connect(PT_Context_Internal *ctx,
                                    PT_Peer_Internal *peer)
{
    int idx;
    TCPStreamSlot *ts;

    (void)ctx;

    idx = stream_for_dial();
    if (idx < 0) return PT_ERR_NO_ROOM;

    ts = &g_mactcp.tcp_streams[idx];

    memset(&ts->open_pb, 0, sizeof(ts->open_pb));
    ts->open_pb.ioCRefNum = g_mactcp.driver_ref;
    ts->open_pb.tcpStream = ts->stream;
    ts->open_pb.csCode = TCPActiveOpen;
    ts->open_pb.csParam.open.remoteHost = peer->ip_addr;
    ts->open_pb.csParam.open.remotePort = PT_TCP_PORT;
    ts->open_pb.csParam.open.commandTimeoutValue = 15;
    ts->open_pb.csParam.open.ulpTimeoutValue = 60;
    ts->open_pb.csParam.open.ulpTimeoutAction = 1;
    ts->open_pb.csParam.open.validityFlags = 0xC0;
    ts->open_pb.ioCompletion = NULL;

    clear_events(ts);
    PBControlAsync((ParmBlkPtr)&ts->open_pb);
    pt_link_to(&ts->link, PT_LINK_DIALING);

    peer->platform_peer.tcp_stream = ts;
    ts->link.owner = peer;

    return PT_OK;
}

/* Start TCPSends for as much of src as the free send blocks can take, using
   the peer's send buffer; nothing is taken while both are in flight, and each
   block owns half of the buffer until it completes.  Returns the bytes taken,
   -1 if the link broke. */
static long queue_sends(TCPStreamSlot *ts, const PT_Peer_Internal *peer,
                        const unsigned char *src, size_t len)
{
    size_t half = peer->tcp_send_size / 2;
    size_t taken = 0;
    int i;

    reap_sends(ts);
    if (ts->send_failed) return -1;
    ts->send_buf = peer->tcp_send_buf;
    /* mull-ignore-next: cxx_lt_to_le, one past is the sanitizers' */
    for (i = 0; i < SEND_PBS && taken < len; i++) {
        TCPiopb *pb = &ts->send_pb[i];
        unsigned char *buf = peer->tcp_send_buf + (size_t)i * half;
        size_t n = len - taken;

        if (ts->send_busy[i]) continue;
        /* mull-ignore-next: cxx_gt_to_ge, equal is either */
        if (n > half) n = half;
        memcpy(buf, src + taken, n);

        ts->wds[i][0].length = (unsigned short)n;
        ts->wds[i][0].ptr = (Ptr)buf;
        ts->wds[i][1].length = 0;
        ts->wds[i][1].ptr = NULL;

        /* every field, not the whole block: see udp_write_async */
        pb->ioCRefNum = g_mactcp.driver_ref;
        pb->tcpStream = ts->stream;
        pb->csCode = TCPSend;
        pb->csParam.send.ulpTimeoutValue = SEND_ULP_SECONDS;
        pb->csParam.send.ulpTimeoutAction = 1;       /* abort */
        pb->csParam.send.validityFlags = 0xC0;
        pb->csParam.send.wdsPtr = (Ptr)ts->wds[i];
        pb->csParam.send.pushFlag = 1;
        pb->csParam.send.urgentFlag = 0;
        pb->csParam.send.sendFree = 0;
        pb->csParam.send.sendLength = 0;
        pb->csParam.send.userDataPtr = NULL;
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
    if (!ts || ts->link.state != PT_LINK_OPEN) return -1;

    /* A closed connection may still be sending out of this buffer: the
       same peer's, or one it was lent from.  Stop it before overwriting. */
    for (i = 0; i < MAX_TCP_STREAMS; i++) {   /* mull-ignore: cxx_lt_to_le */
        TCPStreamSlot *old = &g_mactcp.tcp_streams[i];
        if (old->link.state == PT_LINK_PARTING && !old->close_sent &&
            (old->link.parting.peer == peer ||
             (old->send_buf == peer->tcp_send_buf && reap_sends(old)))) {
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
    pb->csParam.close.ulpTimeoutValue = CLOSE_ULP_SECONDS;
    pb->csParam.close.ulpTimeoutAction = 1;          /* abort */
    pb->csParam.close.validityFlags = 0xC0;
    pb->ioCompletion = NULL;

    ts->send_busy[0] = 1;
    ts->close_sent = 1;
    PBControlAsync((ParmBlkPtr)pb);
}

static unsigned short unread_bytes(const TCPStreamSlot *ts)
{
    g_mactcp.status_pb.tcpStream = ts->stream;
    if (PBControlSync((ParmBlkPtr)&g_mactcp.status_pb) != noErr) return 0;
    return g_mactcp.status_pb.csParam.status.amtUnreadData;
}

/* TCPRcv for bytes TCPStatus has counted: it cannot wait. */
static OSErr receive(const TCPStreamSlot *ts, unsigned char *buf,
                     unsigned short len)
{
    g_mactcp.recv_pb.tcpStream = ts->stream;
    /* mull-ignore-next: cxx_assign_const, any: it cannot wait */
    g_mactcp.recv_pb.csParam.receive.commandTimeoutValue = 2;
    g_mactcp.recv_pb.csParam.receive.rcvBuff = (Ptr)buf;
    g_mactcp.recv_pb.csParam.receive.rcvBuffLen = len;
    return PBControlSync((ParmBlkPtr)&g_mactcp.recv_pb);
}

/* MacTCP reports the peer's close only once all its data has been received,
   so a closing stream still has to read, and drops what it reads. */
static void discard_unread(const TCPStreamSlot *ts)
{
    static unsigned char junk[256];
    unsigned short unread;
    int n;

    for (n = 0; n < CLOSING_DRAIN_MAX; n++) {
        unread = unread_bytes(ts);
        if (unread == 0) return;
        /* mull-ignore-next: cxx_gt_to_ge, equal is either */
        if (unread > sizeof(junk)) unread = (unsigned short)sizeof(junk);
        if (receive(ts, junk, unread) != noErr) return;
    }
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

    discard_unread(ts);
    if (ts->ev_closing) ts->peer_closed = 1;

    busy = reap_sends(ts);
    /* mull-ignore-next: cxx_lt_to_le, a busy pair takes nothing */
    if (!ts->send_failed && !ts->close_sent && busy < SEND_PBS) {
        run = pt_parting_next(&ts->link.parting, &buf);
        if (run > 0) {
            took = queue_sends(ts, ts->link.parting.peer, buf, run);
            /* mull-ignore-next: cxx_gt_to_ge, took 0 is nothing */
            if (took > 0) pt_parting_took(&ts->link.parting, (size_t)took);
        } else if (busy == 0) {
            pt_parting_release(&ts->link.parting);   /* the buffer is done with */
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
    const TCPStreamSlot *ts;

    (void)ctx;

    ts = (const TCPStreamSlot *)peer->platform_peer.tcp_stream;
    if (!ts) return;
    peer->platform_peer.tcp_stream = NULL;

    pt_link_close(&g_streams, (int)(ts - g_mactcp.tcp_streams), peer,
                  !ts->send_failed && !ts->ev_terminated);
}

/* Append what MacTCP holds to the peer's receive buffer.  TCPRcv is only
   issued for data TCPStatus has counted, so a stale ASR flag cannot make it
   wait.  Returns the number of bytes read; *left is set when more is still
   waiting in MacTCP.  Parsing and state changes are core's job. */
static size_t mactcp_recv_into_peer(const TCPStreamSlot *ts,
                                    PT_Peer_Internal *peer, int *left)
{
    size_t space = peer->tcp_recv_size - peer->tcp_recv_len;
    size_t got = 0;
    unsigned short unread;
    OSErr err;

    *left = 0;   /* mull-ignore: cxx_assign_const, only of use with bytes read */
    unread = unread_bytes(ts);
    if (unread == 0) return 0;
    if (space > 0) {
        err = receive(ts, peer->tcp_recv_buf + peer->tcp_recv_len,
                      /* mull-ignore-next: cxx_lt_to_le, equal is either */
                      (unsigned short)(space < unread ? space : unread));
        if (err != noErr) {
            CLOG_INFO("TCPRcv err %d peer=%s", (int)err, pt_who(peer));
            return 0;
        }
        got = g_mactcp.recv_pb.csParam.receive.rcvBuffLen;
        peer->tcp_recv_len += got;
    }
    *left = got < unread;
    return got;
}

static long mactcp_tcp_read(PT_Context_Internal *ctx, PT_Peer_Internal *peer)
{
    TCPStreamSlot *ts = (TCPStreamSlot *)peer->platform_peer.tcp_stream;
    size_t got;
    int left;

    (void)ctx;
    if (!ts) return 0;
    /* mull-ignore-next: cxx_assign_const, only compared with 0 */
    got = mactcp_recv_into_peer(ts, peer, &left);
    /* an end is reported by an event of its own too */
    if (got > 0) return (long)got;   /* mull-ignore: cxx_gt_to_ge */
    /* mull-ignore-next: cxx_assign_const, as stream_event */
    if (ts->ev_closing) ts->peer_closed = 1;
    return ts->ev_closing || ts->ev_terminated ? -1 : 0;
}

/* Once-per-round work that is not a per-peer lifecycle transition:
   drain the two UDP sockets, handing datagrams straight to core. */
static void mactcp_drain_udp(PT_Context_Internal *ctx, UDPStreamSlot *us,
                             int discovery)
{
    int n;

    /* mull-ignore-next: cxx_assign_const, a bound on one poll */
    for (n = 0; n < UDP_DRAIN_MAX; n++) {
        int which = us->next_read;
        UDPiopb *pb = &us->read_pb[which];

        if (!us->reading || pb->ioResult == inProgress) return;

        if (pb->ioResult == noErr) {
            Ptr data_ptr = pb->csParam.receive.rcvBuff;
            unsigned short data_len = pb->csParam.receive.rcvBuffLen;
            ip_addr src_addr = pb->csParam.receive.remoteHost;

            us->released = 0;
            if (discovery) {
                pt_discovery_receive(ctx, data_ptr, data_len, src_addr);
            } else {
                pt_messaging_process_udp_data(ctx, data_ptr, data_len,
                                              src_addr);
            }

            /* The callback restarted discovery: the old buffer went with
               the old stream, and any new reads are already out. */
            if (us->released) return;

            g_mactcp.bfr_ret_pb.udpStream = us->stream;
            g_mactcp.bfr_ret_pb.csParam.receive.rcvBuff = data_ptr;
            PBControlSync((ParmBlkPtr)&g_mactcp.bfr_ret_pb);
        }

        us->next_read = (which + 1) % UDP_READS;
        issue_udp_read(us, which);
    }
}

static void mactcp_poll_udp(PT_Context_Internal *ctx)
{
    mactcp_drain_udp(ctx, &g_mactcp.discovery_udp, 1);
    mactcp_drain_udp(ctx, &g_mactcp.message_udp, 0);
}

/* An inbound connection has arrived on stream i (or its listen failed). */
static void finish_listen(PT_Context_Internal *ctx, int i)
{
    TCPStreamSlot *ts = &g_mactcp.tcp_streams[i];

    if (ts->open_pb.ioResult == noErr) {
        ip_addr remote_ip;
        PT_PlatformPeer ppeer;
        PT_Peer_Internal *adopted;

        g_mactcp.listener_count--;
        pt_link_to(&ts->link, PT_LINK_OPEN); /* tentative */
        remote_ip = ts->open_pb.csParam.open.remoteHost;

        memset(&ppeer, 0, sizeof(ppeer));
        ppeer.tcp_stream = ts;
        ts->link.owner = NULL;
        adopted = pt_handle_incoming_connection(ctx, remote_ip,
                                                &ppeer);

        /* Every stream-freeing path clears owner, so a non-NULL
           owner here can only be a re-entrant on_connected that
           released this stream and dialled another peer onto the
           same slot (mactcp_tcp_connect set owner): keep it. */
        if (adopted && adopted->platform_peer.tcp_stream == ts) {
            ts->link.owner = adopted;
        }
        /* Not taken by any peer.  A stream on_connected has already
           disconnected is closing by itself, goodbye and all. */
        if (!ts->link.owner && ts->link.state == PT_LINK_OPEN) {
            abort_stream(i);
        }
    } else {
        g_mactcp.listener_count--;
        pt_link_to(&ts->link, PT_LINK_FREE);
    }
}

static int dial_why(OSErr err)
{
    CLOG_DEBUG("Dial failed, error %d", (int)err);
    if (err == openFailed || err == connectionTerminated) {
        return PT_WHY_REFUSED;
    }
    return err == commandTimeout ? PT_WHY_TIMEOUT : PT_WHY_UNKNOWN;
}

/* A dial has completed, well or not. */
static void open_event(int i, PT_Event *out)
{
    TCPStreamSlot *ts = &g_mactcp.tcp_streams[i];
    PT_Peer_Internal *peer = ts->link.owner;

    out->type = PT_EVT_CONNECTED;
    out->peer = peer;
    out->ok = ts->open_pb.ioResult == noErr;
    if (out->ok) {
        pt_link_to(&ts->link, PT_LINK_OPEN);
    } else {
        /* pt_complete_connect(ok=0) calls tcp_disconnect, which aborts
           this stream: single abort, owned by core. */
        PT_DIAL_FAILED(peer, dial_why(ts->open_pb.ioResult));
    }
}

/* A connected stream is ending: fill in the DATA or CLOSED event. */
static void close_event(int i, int closing, int terminated, PT_Event *out)
{
    TCPStreamSlot *ts = &g_mactcp.tcp_streams[i];
    int left;
    size_t got;

    /* Drain the final bytes (incl. a buffered goodbye) so
       core's pt_drain_disconnect can choose QUIT vs ERROR.
       If they do not all fit, deliver DATA first and close on
       a later round. */
    /* mull-ignore-next: cxx_assign_const, only compared with 0 */
    got = mactcp_recv_into_peer(ts, ts->link.owner, &left);
    out->peer = ts->link.owner;
    /* mull-ignore-next: cxx_gt_to_ge, full with nothing read is core's to drop */
    if (left && got > 0) {
        /* mull-ignore-next: cxx_assign_const, a close comes after all data */
        if (closing) ts->ev_closing = 1;
        else ts->ev_terminated = 1;
        out->type = PT_EVT_DATA;
        return;
    }
    CLOG_INFO("TCP close stream=%d flags=%s peer=%s", i,
              (terminated || ts->send_failed) ? "TERMINATED"
                                              : "REMOTE_CLOSE",
              ts->link.owner ? pt_who(ts->link.owner) : "none");
    out->type = PT_EVT_CLOSED;
}

/* What an open connection has to report: 1 with *out filled, else 0. */
static int stream_event(int i, PT_Event *out)
{
    TCPStreamSlot *ts = &g_mactcp.tcp_streams[i];
    /* mull-ignore-next: cxx_init_const, a stale flag costs a TCPStatus */
    int data = ts->ev_data;
    int closing = ts->ev_closing && (ts->ending & END_CLOSING);
    int terminated = ts->ev_terminated && (ts->ending & END_TERMINATED);
    int failed = ts->ending & END_FAILED;
    int left;
    size_t got;

    /* An ASR may run at any point here.  A byte is cleared only if it
       was seen set, and always before the work it asks for, so an
       event arriving later is either covered by that work or still
       set next round. */
    PT_ASR_WINDOW();
    if (data) ts->ev_data = 0;   /* mull-ignore: cxx_assign_const, as above */
    if (closing) {
        /* mull-ignore-next: cxx_assign_const, the link leaves OPEN */
        ts->ev_closing = 0;
        ts->peer_closed = 1;    /* a parting close must not wait again */
    }

    if (closing || terminated || failed) {
        close_event(i, closing, terminated, out);
        return 1;
    }

    if (data) {
        /* mull-ignore-next: cxx_assign_const, only compared with 0 */
        got = mactcp_recv_into_peer(ts, ts->link.owner, &left);
        if (left) ts->ev_data = 1;
        if (got > 0) {   /* mull-ignore: cxx_gt_to_ge, an empty DATA reads nothing */
            out->type = PT_EVT_DATA;
            out->peer = ts->link.owner;
            return 1;
        }
    }

    return 0;
}

/* A link is only treated as ended if it had ended before this round read
   UDP: a peer's leave is sent ahead of its close, so it is then heard first
   and the peer reported as having quit. */
static void note_endings(void)
{
    int i;

    for (i = 0; i < MAX_TCP_STREAMS; i++) {   /* mull-ignore: cxx_lt_to_le */
        TCPStreamSlot *ts = &g_mactcp.tcp_streams[i];
        unsigned char ending = 0;

        if (ts->link.state == PT_LINK_OPEN) {
            reap_sends(ts);
            if (ts->ev_closing) ending |= END_CLOSING;
            if (ts->ev_terminated) ending |= END_TERMINATED;
            if (ts->send_failed) ending |= END_FAILED;
        }
        ts->ending = ending;
    }
}

/* What a poll does once, before the streams are looked at.  Kept out of line:
   folded into mactcp_next_event it costs every empty poll 80 us on a Mac SE
   (tools/sebench), the compiler then keeping the loop's pointer in memory. */
#ifdef __GNUC__
__attribute__((noinline))
#endif
static void begin_round(PT_Context_Internal *ctx)
{
    /* (asked here: a call is dear on a 68000) */
    if (g_mactcp.warn_quit) {
        g_mactcp.warn_quit = 0;
        pt_fire_error(ctx, NULL, PT_ERR_SLOW_QUIT,
                      "No system heap: quitting may wait for the network");
    }
    if (g_mactcp.discovery_udp.restart) {
        udp_step(ctx, &g_mactcp.discovery_udp);
    }
    if (g_mactcp.message_udp.restart) {
        udp_step(ctx, &g_mactcp.message_udp);
    }
    heal_tcp_pool(ctx);
    note_endings();
    mactcp_poll_udp(ctx);
    PT_ROUND_WINDOW();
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

    if (g_mactcp.ev_cursor == 0) begin_round(ctx);

    for (i = g_mactcp.ev_cursor; i < MAX_TCP_STREAMS; i++) {
        const TCPStreamSlot *ts = &g_mactcp.tcp_streams[i];
        if (ts->link.state == PT_LINK_FREE || !ts->stream) continue;

        if (ts->link.state == PT_LINK_LISTENING) {
            /* a call is taken inline; keep scanning */
            if (ts->open_pb.ioResult != inProgress) finish_listen(ctx, i);
            continue;
        }

        if (ts->link.state == PT_LINK_DIALING &&
            ts->open_pb.ioResult != inProgress) {
            open_event(i, out);
            g_mactcp.ev_cursor = i + 1;
            return 1;
        }

        /* ---- Closed by us, close under way ---- */
        if (ts->link.state == PT_LINK_PARTING) {
            pt_link_service(&g_streams, i, ctx);
            continue;
        }

        /* ---- Connected stream ---- */
        if (ts->link.state == PT_LINK_OPEN && stream_event(i, out)) {
            g_mactcp.ev_cursor = i + 1;
            return 1;
        }
        /* nothing for this stream this round: keep scanning */
    }

    /* Round drained: fill up the listeners, reset for next round. */
    if (g_mactcp.listen_active && g_mactcp.listener_count < MAX_LISTENERS) {
        re_listen();
    }
    g_mactcp.ev_cursor = 0;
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
    mactcp_tcp_read,
    mactcp_cleanup_streams,
    mactcp_next_event,
    &g_streams
};

PT_PlatformOps *mactcp_get_ops(void)
{
    return &mactcp_ops;
}

#endif /* PT_PLATFORM_MACTCP */
