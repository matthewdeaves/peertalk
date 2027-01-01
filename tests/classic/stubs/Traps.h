/* Stand-in for the trap patching calls: one patchable trap, ExitToShell. */
#ifndef STUB_TRAPS_H
#define STUB_TRAPS_H

#include "mac_types.h"

typedef void (*ProcPtr)(void);
typedef ProcPtr UniversalProcPtr;

#define _ExitToShell        0xA9F4
#define kPascalStackBased   0
#define GetCurrentISA()     0
#define NewRoutineDescriptor(proc, info, isa) ((UniversalProcPtr)(proc))
#define DisposeRoutineDescriptor(proc)        ((void)(proc))

UniversalProcPtr GetToolTrapAddress(UInt16 trap);
void SetToolTrapAddress(UniversalProcPtr to, UInt16 trap);
void ExitToShell(void);

#endif
