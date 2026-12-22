#ifndef STUB_DEVICES_H
#define STUB_DEVICES_H
#include "mac_types.h"
#define fsCurPerm 0
typedef struct {
    struct {
        StringPtr ioNamePtr;
        char      ioPermssn;
        short     ioRefNum;
    } ioParam;
} ParamBlockRec;
typedef void *ParmBlkPtr;
OSErr PBOpenSync(ParamBlockRec *pb);
OSErr PBControlSync(ParmBlkPtr pb);
OSErr PBControlAsync(ParmBlkPtr pb);
#endif
