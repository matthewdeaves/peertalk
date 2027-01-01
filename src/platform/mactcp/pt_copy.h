/* How the MacTCP backend copies a datagram it is to write; tools/cost68k
   copies one the same way, to count it. */
#ifndef PT_COPY_H
#define PT_COPY_H

#include <string.h>

/* Copy len bytes, at least one, to to, or to to + 1 where from is odd, and
   say where they are: memcpy moves a byte at a time on a 68000 unless both
   ends are even.  to is even, with room for len + 1. */
static unsigned char *pt_copy_alike(unsigned char *to, const void *from,
                                    size_t len)
{
    const unsigned char *src = (const unsigned char *)from;
    size_t odd = (size_t)src & 1;

    to += odd;
    if (odd) *to = *src;            /* both ends even from here */
    memcpy(to + odd, src + odd, len - odd);
    return to;
}

#endif
