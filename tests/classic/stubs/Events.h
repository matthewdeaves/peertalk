#include "mac_types.h"
unsigned long TickCount(void);
void SystemTask(void);
typedef struct { short what; } EventRecord;
unsigned char GetNextEvent(short mask, EventRecord *event);
