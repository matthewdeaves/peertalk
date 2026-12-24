#include "mac_types.h"
/* The system's tick count, read in place: the fake clock. */
#define LMGetTicks() TickCount()
unsigned long TickCount(void);
