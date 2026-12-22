#include "mac_types.h"
#define gestaltMachineType    1
#define gestaltProcessorType  2
#define gestaltSystemVersion  3
OSErr Gestalt(unsigned long selector, long *response);
