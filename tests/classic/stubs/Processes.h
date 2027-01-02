#ifndef PT_STUB_PROCESSES_H
#define PT_STUB_PROCESSES_H

#include "Traps.h"

typedef struct {
    unsigned long highLongOfPSN;
    unsigned long lowLongOfPSN;
} ProcessSerialNumber;
OSErr GetCurrentProcess(ProcessSerialNumber *psn);
OSErr WakeUpProcess(const ProcessSerialNumber *psn);

#endif
