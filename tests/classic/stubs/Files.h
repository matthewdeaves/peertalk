#ifndef STUB_FILES_H
#define STUB_FILES_H
#include "mac_types.h"
typedef union {
    struct { short ioVolIndex; short ioVRefNum; } volumeParam;
} HParamBlockRec;
OSErr PBHGetVInfoSync(HParamBlockRec *pb);
OSErr FlushVol(const unsigned char *name, short vRefNum);
#endif
