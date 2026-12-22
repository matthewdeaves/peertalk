#include "mac_types.h"
#include "fake.h"

#include <stdlib.h>

unsigned long fake_ticks = 6000;
long          fake_free_mem = 2500000L;
int           fake_blocked = 0;
long          fake_allocated = 0;

unsigned long TickCount(void) { return fake_ticks; }
long FreeMem(void) { return fake_free_mem; }
void MaxApplZone(void) {}
void MoreMasters(void) {}

Ptr NewPtrClear(Size n)
{
    long *p = (long *)calloc(1, (size_t)n + sizeof(long) * 2);
    if (!p) return NULL;
    p[0] = n;
    fake_allocated += n;
    return (Ptr)(p + 2);
}

void DisposePtr(Ptr p)
{
    long *h = (long *)(void *)p - 2;
    fake_allocated -= h[0];
    free(h);
}

OSErr Gestalt(unsigned long selector, long *response)
{
    (void)selector;
    *response = 0;
    return noErr;
}
