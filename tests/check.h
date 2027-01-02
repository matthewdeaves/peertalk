/*
 * check.h -- what test_posix.c and test_server.c share: a check that counts,
 * and ports that were free.  Each is one program, so it may define things.
 */

#ifndef PT_TEST_CHECK_H
#define PT_TEST_CHECK_H

#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "seam_ports.h"

unsigned short seam_port[3];

static int g_checks, g_failures;

#define CHECK(cond, msg) do {                                       \
        g_checks++;                                                 \
        if (!(cond)) {                                              \
            g_failures++;                                           \
            printf("  FAIL: %s  (%s:%d)\n", (msg), __FILE__, __LINE__); \
        }                                                           \
    } while (0)

/* A call that must succeed; a check is counted only when it does not. */
#define TAKEN(call) do {                                            \
        PT_Status taken_ = (call);                                  \
        if (taken_ != PT_OK) {                                      \
            g_failures++;                                           \
            printf("  FAIL: %s answered %d  (%s:%d)\n", #call,     \
                   (int)taken_, __FILE__, __LINE__);                \
        }                                                           \
    } while (0)

/* Discovery, TCP and message ports the system had free. */
static void free_ports(void)
{
    int i, fd[3];
    do {
        for (i = 0; i < 3; i++) {
            struct sockaddr_in a;
            socklen_t len = sizeof(a);
            fd[i] = socket(AF_INET, i == 1 ? SOCK_STREAM : SOCK_DGRAM, 0);
            memset(&a, 0, sizeof(a));
            a.sin_family = AF_INET;
            if (bind(fd[i], (struct sockaddr *)&a, sizeof(a)) != 0 ||
                getsockname(fd[i], (struct sockaddr *)&a, &len) != 0) exit(2);
            seam_port[i] = ntohs(a.sin_port);
        }
        for (i = 0; i < 3; i++) close(fd[i]);
    } while (seam_port[0] == seam_port[1] || seam_port[1] == seam_port[2]);
}

#endif
