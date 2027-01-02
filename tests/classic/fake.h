/* Script controls for the fake MacTCP driver and fake Open Transport. */
#ifndef PT_FAKE_H
#define PT_FAKE_H

#include <stddef.h>

extern unsigned long fake_ticks;   /* TickCount() */
extern long          fake_system;  /* the system version Gestalt gives */
extern int           fake_wakes;   /* WakeUpProcess calls for this program */
extern long          fake_free_mem;
extern unsigned long fake_tcp_rcv_len;       /* MacTCP: the last stream's */
extern int           fake_blocked; /* calls that would have hung the Mac */
extern long          fake_allocated; /* bytes outstanding from NewPtrClear */
extern long          fake_sys_allocated; /* ... from NewPtrSysClear */
extern int           fake_no_sys_heap;   /* NewPtrSysClear fails */
extern long          fake_sys_free;      /* the system heap has this much */
extern int           fake_flushed;       /* a bit for each volume */
extern int           fake_notices;       /* shown by the Notification Manager */
extern int           fake_notice_up;     /* ... and not yet taken back */
int    fake_udp_left_unsafe(void);  /* MacTCP: the driver holds our own heap */
/* ExitToShell() ends nothing here: it counts the times it reached the
   system's own, past any patches. */
extern int           fake_exits;
int    fake_exit_patched(void);          /* a patch is in the trap */
void   fake_patch_over(void);            /* someone else's patch on top */
int    fake_in_sys_heap(const void *p, size_t n); /* memory that survives us */

extern const unsigned char *fake_rcv_end;    /* the furthest a read wrote */
void   fake_note_rcv(const void *buf, size_t n);

/* A connection is named by the index fake_incoming()/fake_dialed() return. */
int    fake_incoming(unsigned long ip);      /* -1 if nobody is listening */
int    fake_dialed(unsigned long ip);        /* outgoing dial to ip, or -1 */
extern int fake_dial_error; /* why the next failure says it failed, 0 = plain */
void   fake_dial_result(int c, int ok);
void   fake_feed(int c, const void *data, size_t len); /* bytes arrive */
/* Every far end, caller or called, sends an empty keep-alive at once:
   the application hears of a link with its first frame. */
extern int fake_callers_speak;
void   fake_close(int c, int orderly);       /* remote closes */
size_t fake_sent(int c, unsigned char *out, size_t cap); /* wire bytes */
void   fake_set_window(int c, long bytes);   /* how much more it takes; -1 = any */
void   fake_set_peer_dead(int c);            /* sends never complete */
void   fake_advance(void);                   /* complete what can complete */
size_t fake_unread(int c);
/* Bytes reach the remote application at the next fake_advance(); an abort
   before that loses them, as a reset may.  These report how we closed. */
void   fake_fail_accept(void);               /* OT: T_ACCEPTCOMPLETE error */
/* A failed accept leaves the call outstanding on the listener, which holds
   back the later ones until it is rejected (OT). */
void   fake_fail_accept_sync(void);          /* OTAccept itself fails */
void   fake_accept_cookie_listener(void);    /* cookie = listener ("ref") */
void   fake_accept_cookie_opaque(void);      /* cookie = neither */
void   fake_udp_stall(int on);               /* MacTCP: UDPWrite hangs (ARP) */
void   fake_udp_stall_for(unsigned long ticks); /* ... then completes */
void   fake_udp_hang_release(void);         /* MacTCP: no release completes */
void   fake_udp_hang_release_for(unsigned long ticks); /* ... for so long */
void   fake_fail_write(void);                /* MacTCP: the next UDPWrite */
void   fake_udp_flow(void);                  /* OT: its next OTSndUData */
void   fake_lose_fin(int c);                 /* MacTCP: TCPClose unanswered */
int    fake_sends_pending(int c);            /* MacTCP: TCPSends under way */
int  fake_junk_send_blocks(void);      /* MacTCP: how many it wrote over */
size_t fake_send_len(int c);                 /* ... bytes in the oldest */
int    fake_udp_writes(int broadcast);       /* UDP writes done (OT: broadcasts) */
int    fake_closed_orderly(int c);           /* TCPClose / orderly release */
int    fake_aborted(int c);                  /* aborted while connected */
int    fake_abort_pending(int c);             /* OT only */
void   fake_no_orderly_release(void);        /* OT only */

/* Failures for PT_Init: the Nth call from now fails (0 = none). */
extern int fake_fail_alloc;   /* NewPtrClear */
extern int fake_fail_create;  /* TCPCreate/UDPCreate or OTOpenEndpoint */
extern int fake_fail_udp;     /* Nth UDPCreate from now fails */
extern int fake_fail_init;    /* 1 = driver / Open Transport, 2 = address */
extern int fake_fail_upp;     /* the next callback pointer is not had */
/* The next port asked for is another program's. */
void fake_port_taken(void);
extern int fake_dials; /* outgoing dials ever started */
/* OT: a listener that never goes quiet, and what was asked of it */
extern int fake_noisy, fake_noisy_looks, fake_noisy_listens;
int    fake_open_handles(void); /* streams or endpoints not yet released */
/* Requests a real driver would refuse or treat differently: a parameter
   block not filled in, or a stream used in the wrong state.  Every test
   requires none. */
extern int fake_bad_request;

/* Set around every ASR and notifier.  Such code may not allocate, free or
   log: each time it does is counted, and every test requires none. */
extern int fake_at_interrupt;
extern int fake_interrupt_calls;

extern unsigned long fake_local_ip; /* OT interface address, 0 = none yet */
extern unsigned long fake_netmask;  /* ... and its mask */
extern int    fake_udp_short_from;    /* OT: a sender cut short of its IP */
extern unsigned long fake_other_ip; /* a second OT interface, 0 = none */

void   fake_udp(int port, const void *data, size_t len, unsigned long ip);
int    fake_udp_pending(int port);

void   fake_fail_send(int c);                /* the next send fails */
extern int fake_releases_over_writes;        /* MacTCP: TCPRelease with a
                                                UDPWrite still pending */
extern unsigned long fake_released_at;       /* and the tick of the last */
size_t fake_udp_last(unsigned char *out, size_t cap); /* last datagram sent */

/* MacTCP only */
int    fake_listening(void);                 /* passive opens pending */
int    fake_udp_releases(void);
void   fake_stale_data_flag(int c);          /* ASR says data, none there */
void   fake_late_terminate(int c);           /* ... or the link ended, late */
void   fake_at_asr_window(void (*fn)(void)); /* run once inside the poll */
void   fake_fail_listen(void);
int    fake_tcp_aborts(void);                /* TCPAbort calls so far */
extern int fake_udp_late;    /* MacTCP: a UDPRead completes at interrupt time,
                                never within the call */
extern int fake_udp_misuse;  /* wrong buffer returned or read reissued */
/* Run once after a poll has read UDP, before it looks at the connections. */
void   fake_at_round_window(void (*fn)(void));
/* OT only */
int    fake_incoming_at_bind(unsigned long ip); /* calls as we bind */
void   fake_hang_accept(void);       /* the next accept never completes */
void   fake_late_accept_error(int hung); /* ... and may still fail, later */
void   fake_fail_bind(void);                 /* the next OTBind fails */
void   fake_fail_connect(void);              /* the next OTConnect fails */
void   fake_port_lingers(void);      /* the last program's links, on 7354 */
void   fake_port_held(int on);       /* another program has 7354 */
void   fake_bind_elsewhere(int on);  /* ... and OT binds some other port */
void   fake_refuse_option(int on);   /* no option is granted */
int    fake_opens(void);                     /* endpoints ever opened */
int    fake_unbound(void);                   /* open ones left unbound */
void   fake_udp_error(int port);             /* ICMP error: T_UDERR */
/* A queued caller gave up: T_DISCONNECT on the listener, which OTListen
   refuses until it is taken.  noticed: the notifier has run. */
void   fake_listener_abort(int noticed);
int    fake_listener_pending(void);
void   fake_abort_after_listen(void);        /* ... once OTListen has it */
int    fake_listener_queued(void);           /* calls not yet taken */
void   fake_slow_abort(void);    /* TCPAbort leaves the open pending */
void   fake_abort_done(void);    /* and now it ends */
int    fake_reused_pending(void);   /* opens on a block still pending */
int    fake_refusals(void);                  /* callers turned away */
void   fake_godata_during_flow_err(int c);   /* T_GODATA before OTSnd returns */
void   fake_set_chunk(int c, size_t most);   /* one OTSnd takes no more */
int    fake_bind_tries(void);                /* OTBind calls, failed or not */
int    fake_rebinds(void);                   /* pool endpoints bound again */
void   fake_bad_confirm(int c);              /* T_CONNECT with none to take */
int    fake_udp_error_pending(int port);

#endif
