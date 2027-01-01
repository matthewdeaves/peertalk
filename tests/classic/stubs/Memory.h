#ifndef STUB_MEMORY_H
#define STUB_MEMORY_H
#include "mac_types.h"
Ptr  NewPtr(Size n);
Ptr  NewPtrClear(Size n);
Ptr  NewPtrSysClear(Size n);
void DisposePtr(Ptr p);
long FreeMem(void);
long FreeMemSys(void);
void MaxApplZone(void);
void MoreMasters(void);
#endif
