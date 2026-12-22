/*
 * seam_ports.h -- forced into test_seam's build of the library, so that it
 * listens on whatever ports the system had free instead of fixed ones.
 */

#ifndef SEAM_PORTS_H
#define SEAM_PORTS_H

extern unsigned short seam_port[3];     /* set by the test before PT_Init */

#define PT_DISCOVERY_PORT   seam_port[0]
#define PT_TCP_PORT         seam_port[1]
#define PT_UDP_MSG_PORT     seam_port[2]

#endif
