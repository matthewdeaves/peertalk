/*
 * A pretend network for the core: a platform backend with no sockets, a
 * clock the test moves, and up to SIM_NODES machines in one program. The
 * soak test runs machines against each other; the fuzz test plays a
 * stranger who sends whatever bytes it likes.
 */

#ifndef PT_SIM_H
#define PT_SIM_H

#include "pt_internal.h"

#define SIM_NODES 8

/* What the network does to traffic. */
typedef struct {
    unsigned loss;          /* datagrams dropped, per thousand */
    unsigned twice;         /* datagrams delivered twice, per thousand */
    unsigned delay_ms;      /* longest one-way delay */
    unsigned slow;          /* TCP writes held up 1-6 s, per thousand */
} SimFaults;

extern SimFaults sim_faults;

/* Forget everything.  The clock starts `before_wrap` seconds short of the
   point where a classic Mac's clock wraps. */
void sim_reset(unsigned long seed, unsigned long before_wrap);
unsigned sim_rand(unsigned n);          /* 0 .. n-1 */
void sim_advance(unsigned long ms);
unsigned long sim_ip(int i);            /* network byte order */

/* PT_Init and PT_Shutdown for machine i; small: sized like a 4 MB Mac. */
PT_Context_Internal *sim_join(int i, int small_mac);
void sim_leave(int i);
PT_Context_Internal *sim_node(int i);   /* NULL while it is away */
/* A frozen machine does not poll, and datagrams for it are lost. */
void sim_freeze(int i, int frozen);
void sim_poll(int i);                   /* PT_Poll, unless frozen or away */

/* Connections that no peer of its machine knows of: 0 unless one leaked. */
int sim_stray_links(void);
/* pt_sys_alloc calls not yet matched by pt_sys_free. */
long sim_allocations(void);

/* A datagram from anyone, delivered at the next poll. */
void sim_datagram(int to, unsigned short port, unsigned long from,
                  const void *data, size_t len);
/* A TCP stranger: call machine `to`, or answer a machine that dials the
   stranger's address; send it bytes in any cutting; hang up.  sim_call and
   sim_answer return a handle, or -1. */
int  sim_call(unsigned long from, int to);
int  sim_answer(unsigned long at);
void sim_feed(int call, const void *data, size_t len);
void sim_hang_up(int call);

#endif
