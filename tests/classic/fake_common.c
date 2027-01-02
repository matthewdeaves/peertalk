#include "mac_types.h"
#include "fake.h"
#include <Gestalt.h>
#include <Processes.h>
#include <Events.h>
#include <Memory.h>
#include <Traps.h>
#include "clog.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

unsigned long fake_ticks = 6000;
long          fake_free_mem = 2500000L;
int           fake_blocked = 0;
long          fake_allocated = 0;
int           fake_fail_alloc = 0;
int           fake_fail_create = 0;
int           fake_fail_udp = 0;
int           fake_dial_error = 0;
long          fake_sys_allocated = 0;
int           fake_no_sys_heap = 0;
long          fake_sys_free = 1L << 30;
int           fake_fail_init = 0;
int           fake_fail_upp = 0;
int           fake_bad_request = 0;
unsigned long fake_local_ip = 0x0A000002UL;
unsigned long fake_netmask = 0xFFFFFF00UL;
unsigned long fake_other_ip = 0;

int fake_at_interrupt;
int fake_interrupt_calls;

static void not_at_interrupt(const char *what)
{
    if (!fake_at_interrupt) return;
    printf("  %s called at interrupt time\n", what);
    fake_interrupt_calls++;
}

/* What the backends' objects call in place of clog_write (CMakeLists.txt). */
void fake_clog_write(ClogLevel level, const char *fmt, ...)
{
    char line[1024];
    va_list ap;

    not_at_interrupt("clog_write");
    va_start(ap, fmt);
    vsprintf(line, fmt, ap);
    va_end(ap);
    clog_write(level, "%s", line);
}

void (*fake_tick_hook)(void);
unsigned long TickCount(void)
{
    if (fake_tick_hook) fake_tick_hook();
    return fake_ticks;
}
long FreeMem(void) { return fake_free_mem; }
int fake_dials;
void MaxApplZone(void) {}
void MoreMasters(void) {}

/* Filled with what nothing may count on. */
Ptr NewPtr(Size n)
{
    long *p;
    not_at_interrupt("NewPtr");
    if (fake_fail_alloc && !--fake_fail_alloc) return NULL;
    p = (long *)malloc((size_t)n + sizeof(long) * 2);
    if (!p) return NULL;
    memset(p, 0xA5, (size_t)n + sizeof(long) * 2);
    p[0] = n;
    fake_allocated += n;
    return (Ptr)(p + 2);
}

Ptr NewPtrClear(Size n)
{
    Ptr p = NewPtr(n);
    if (p) memset(p, 0, (size_t)n);
    return p;
}

#define NSYS 8
static struct { char *p; long n; } s_sys[NSYS];

Ptr NewPtrSysClear(Size n)
{
    int i;
    not_at_interrupt("NewPtrSys");
    if (fake_no_sys_heap || n > FreeMemSys()) return NULL;
    for (i = 0; i < NSYS && s_sys[i].p; i++) {}
    if (i == NSYS) return NULL;
    s_sys[i].p = (char *)calloc(1, (size_t)n);
    s_sys[i].n = n;
    fake_sys_allocated += n;
    return (Ptr)s_sys[i].p;
}

int fake_in_sys_heap(const void *p, size_t n)
{
    int i;
    const char *c = (const char *)p;
    for (i = 0; i < NSYS; i++) {
        if (s_sys[i].p && c >= s_sys[i].p && c + n <= s_sys[i].p + s_sys[i].n)
            return 1;
    }
    return 0;
}

void SystemTask(void) {}

long FreeMemSys(void) { return fake_sys_free - fake_sys_allocated; }

static void (*s_round_hook)(void);

void fake_round_window(void)
{
    void (*fn)(void) = s_round_hook;
    s_round_hook = NULL;
    if (fn) fn();
}

void fake_at_round_window(void (*fn)(void)) { s_round_hook = fn; }

void DisposePtr(Ptr p)
{
    long *h;
    int i;
    not_at_interrupt("DisposePtr");
    for (i = 0; i < NSYS; i++) {
        if (s_sys[i].p != (char *)p) continue;
        fake_sys_allocated -= s_sys[i].n;
        free(s_sys[i].p);
        s_sys[i].p = NULL;
        return;
    }
    h = (long *)(void *)p - 2;
    fake_allocated -= h[0];
    free(h);
}

long fake_system = 0x0753;
int fake_wakes;

OSErr Gestalt(unsigned long selector, long *response)
{
    *response = selector == gestaltSystemVersion ? fake_system : 0;
    return noErr;
}

OSErr GetCurrentProcess(ProcessSerialNumber *psn)
{
    psn->highLongOfPSN = 0;
    psn->lowLongOfPSN = 42;
    return noErr;
}

OSErr WakeUpProcess(const ProcessSerialNumber *psn)
{
    if (psn->lowLongOfPSN == 42) fake_wakes++;
    return noErr;
}

/* ---- the ExitToShell trap ---- */

int fake_exits;

static void system_exit(void) { fake_exits++; }

static UniversalProcPtr s_trap = system_exit;
static UniversalProcPtr s_under;    /* what the other patch chains to */

static void other_patch(void) { s_under(); }

UniversalProcPtr GetToolTrapAddress(UInt16 trap) { (void)trap; return s_trap; }

void SetToolTrapAddress(UniversalProcPtr to, UInt16 trap)
{
    (void)trap;
    s_trap = to;
}

void ExitToShell(void) { s_trap(); }

int fake_exit_patched(void) { return s_trap != system_exit; }

void fake_patch_over(void)
{
    s_under = s_trap;
    s_trap = other_patch;
}

const unsigned char *fake_rcv_end;

void fake_note_rcv(const void *buf, size_t n)
{
    const unsigned char *end = (const unsigned char *)buf + n;
    if (end > fake_rcv_end) fake_rcv_end = end;
}
