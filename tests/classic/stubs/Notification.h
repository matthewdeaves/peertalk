#ifndef STUB_NOTIFICATION_H
#define STUB_NOTIFICATION_H
#include "mac_types.h"
enum { nmType = 8 };
typedef struct {
    short qType;
    Handle nmSound;
    unsigned char *nmStr;
} NMRec;
OSErr NMInstall(NMRec *rec);
OSErr NMRemove(NMRec *rec);
#endif
