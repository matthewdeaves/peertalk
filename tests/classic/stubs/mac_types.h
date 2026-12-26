/*
 * Host stand-ins for the few Macintosh types the SDK uses, so the real
 * pt_mactcp.c and pt_ot.c compile and run on the build machine against
 * scripted fake transports.  Not a copy of Apple's headers: only the
 * names and fields the SDK touches.
 */
#ifndef STUB_MAC_TYPES_H
#define STUB_MAC_TYPES_H

#include <stddef.h>

#define pascal

typedef short           OSErr;
typedef long            OSStatus;
typedef char           *Ptr;
typedef long            Size;
typedef unsigned char  *StringPtr;
typedef char          **Handle;
typedef unsigned char   UInt8;
typedef signed char     SInt8;
typedef long            SInt32;
typedef unsigned short  UInt16;
typedef unsigned long   UInt32;

#define noErr   0

#endif
