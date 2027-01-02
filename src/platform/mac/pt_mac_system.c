/*
 * pt_mac_system.c -- the Classic Mac and Carbon platform layer: heap, buffer
 * sizing and clock, shared by the MacTCP and Open Transport backends.
 */

#include "pt_internal.h"
#include "pt_mac.h"

#include <Events.h>
#include <LowMem.h>
#include <Gestalt.h>
#include <Memory.h>
#if !TARGET_API_MAC_CARBON
#include <MixedMode.h>
#include <Patches.h>
#include <Processes.h>
#include <Traps.h>
#endif

/* Memory the network stack takes for each TCP stream or endpoint, and for
   the two UDP ones, out of what FreeMem() reported (R15).  MacTCP: 4 or 8 KB
   per stream; UDP memory goes in the system heap where it fits, but is all
   budgeted for here in case it does not.  OT: ~4 KB per endpoint. */
#if defined(PT_PLATFORM_MACTCP)
#define PT_STACK_PER_PEER(tcp_send) PT_MACTCP_STREAM_BUF(tcp_send)
#define PT_STACK_FIXED      PT_MACTCP_UDP_BYTES
#else
#define PT_STACK_PER_PEER(tcp_send) 4096
#define PT_STACK_FIXED      8192
#endif

/* Left free per peer when choosing how many fit. */
#define PT_MAC_PEER_HEADROOM 640

void pt_platform_prepare(void)
{
#if !TARGET_API_MAC_CARBON
    /* Extend the heap before any allocation (R17): without this it stays at
       the SIZE resource minimum.  Carbon has no MaxApplZone. */
    MaxApplZone();
    MoreMasters();
    MoreMasters();
    MoreMasters();
    MoreMasters();
#endif
}

void pt_platform_sizes(PT_Sizes *s)
{
    long free_mem = FreeMem();
    long avail = free_mem - free_mem / 4; /* 75%, without overflow */
    long budget;
    size_t per_peer;

    CLOG_INFO("FreeMem() = %ld; PeerTalk may take up to %ld", free_mem, avail);

    /* tcp_recv must hold a whole chunk frame from a POSIX sender (4096) and
       the next header (R21). */
    if (avail >= 8L * 1024L * 1024L) {
        s->tcp_recv = 8192;
        s->tcp_send = 4096;
        s->backlog = 65536;
    } else if (avail >= 2L * 1024L * 1024L) {
        s->tcp_recv = 4100;
        s->tcp_send = 2048;
        s->backlog = 16384;
    } else {
        s->tcp_recv = 4100;
        s->tcp_send = 1024;
        s->backlog = 4096;
    }
#if defined(PT_PLATFORM_MACTCP)
    /* MacTCP sends from our memory; OTSnd copies. */
    s->send_buf = s->tcp_send;
#endif

    s->max_known = PT_MAC_MAX_KNOWN;
    budget = avail - PT_STACK_FIXED -
             PT_MAC_MAX_KNOWN * (long)sizeof(PT_Peer_Internal);
    if (budget < 0) budget = 0;
    per_peer = pt_link_bytes(s) + PT_MAC_PEER_HEADROOM +
               (size_t)PT_STACK_PER_PEER(s->tcp_send);

    s->max_peers = (int)((size_t)budget / per_peer);
    if (s->max_peers < 2) s->max_peers = 2;
    if (s->max_peers > PT_MAC_MAX_PEERS) s->max_peers = PT_MAC_MAX_PEERS;

    CLOG_INFO("Mac sizing: %d links, %d known peers, about %lu bytes, "
              "tcp_recv=%lu, tcp_send=%lu, backlog=%lu", s->max_peers,
              s->max_known,
              (unsigned long)((size_t)s->max_peers *
                              (per_peer - PT_MAC_PEER_HEADROOM) +
                              PT_STACK_FIXED +
                              PT_MAC_MAX_KNOWN * sizeof(PT_Peer_Internal)),
              (unsigned long)s->tcp_recv,
              (unsigned long)s->tcp_send, (unsigned long)s->backlog);
}

void *pt_sys_alloc(size_t n)
{
    return NewPtr((Size)n);
}

void pt_sys_free(void *p)
{
    DisposePtr((Ptr)p);
}

/* The tick count, ~60 Hz since boot.  Read in place where that is allowed: a
   trap costs a 68000 more than the rest of pt_platform_time. */
#if TARGET_API_MAC_CARBON
#define PT_TICKS() ((unsigned long)TickCount())
#else
#define PT_TICKS() ((unsigned long)LMGetTicks())
#endif

/* TickCount() is ~60 Hz since boot.  Every PT_Poll asks, and a long divide
   is dear on a 68000: divide only when the second has changed. */
unsigned long pt_platform_time(void)
{
    static unsigned long from = 0, seconds = 1;
    unsigned long t = PT_TICKS();

    if (t - from >= 60) {
        seconds = t / 60 + 1;
        from = (seconds - 1) * 60;
    }
    return seconds;
}

void pt_platform_log_info(void)
{
    /* Gestalt with predefined selectors is Table B-3 safe */
    long machine_type = 0;
    long proc_type = 0;
    long sys_ver = 0;

    if (Gestalt(gestaltMachineType, &machine_type) != noErr)
        machine_type = -1;
    if (Gestalt(gestaltProcessorType, &proc_type) != noErr)
        proc_type = -1;
    if (Gestalt(gestaltSystemVersion, &sys_ver) != noErr)
        sys_ver = 0;

    CLOG_INFO("Platform: machine=%ld, cpu=%ld, system=%lx",
              machine_type, proc_type, sys_ver);
#if defined(PT_PLATFORM_MACTCP)
    CLOG_INFO("Backend: MacTCP");
#else
    CLOG_INFO("Backend: Open Transport");
#endif
}

void pt_mac_wake_init(PT_Wake *w)
{
    long system = 0;

    /* no Process Manager calls before System 7 */
    w->can = Gestalt(gestaltSystemVersion, &system) == noErr &&
             system >= 0x0700 && GetCurrentProcess(&w->psn) == noErr;
}

void pt_mac_wake(const PT_Wake *w)
{
    if (w->can) WakeUpProcess(&w->psn);
}

void pt_platform_peer_clear(PT_PlatformPeer *p)
{
#if defined(PT_PLATFORM_MACTCP)
    p->tcp_stream = NULL;
#else
    p->endpoint = NULL;
#endif
}

#if TARGET_API_MAC_CARBON
void pt_mac_leave_watch(PT_Context_Internal *ctx) { (void)ctx; }
void pt_mac_leave_unwatch(void) {}
#else
static PT_Context_Internal *s_open;     /* what a forced quit must close */
static UniversalProcPtr s_exit_was;     /* the ExitToShell before ours */
static UniversalProcPtr s_exit_ours;    /* NULL: not patched */

/* In place of ExitToShell.  The trap is put back before anything else, so a
   failure in here cannot come round again. */
static pascal void pt_leaving(void)
{
    PT_Context_Internal *ctx = s_open;

    SetToolTrapAddress(s_exit_was, _ExitToShell);
    s_exit_ours = NULL;
    if (ctx) {
        ctx->api_depth = 0;     /* we may have been called from a callback */
        PT_Shutdown((PT_Context *)ctx);
    }
    ExitToShell();
}

void pt_mac_leave_watch(PT_Context_Internal *ctx)
{
    s_open = ctx;
    if (s_exit_ours) return;    /* still in place under a later patch */
    s_exit_was = GetToolTrapAddress(_ExitToShell);
    s_exit_ours = NewRoutineDescriptor((ProcPtr)pt_leaving,
                                       kPascalStackBased, GetCurrentISA());
    if (s_exit_ours) SetToolTrapAddress(s_exit_ours, _ExitToShell);
}

/* The patch comes out only if it is still the outermost one. */
void pt_mac_leave_unwatch(void)
{
    s_open = NULL;
    if (!s_exit_ours || GetToolTrapAddress(_ExitToShell) != s_exit_ours)
        return;
    SetToolTrapAddress(s_exit_was, _ExitToShell);
    DisposeRoutineDescriptor(s_exit_ours);
    s_exit_ours = NULL;
}
#endif
