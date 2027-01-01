#ifndef STUB_OPENTRANSPORT_H
#define STUB_OPENTRANSPORT_H
#include "mac_types.h"

/* The backend calls this between reading UDP and looking at connections. */
void fake_round_window(void);
#define PT_ROUND_WINDOW() fake_round_window()

typedef struct FakeEP  *EndpointRef;
typedef long            OTResult;
typedef UInt32          OTFlags;
typedef UInt32          OTByteCount;
typedef UInt32          OTEventCode;
typedef UInt16          InetPort;
typedef UInt32          InetHost;
typedef void           *OTConfigurationRef;
typedef void (*OTNotifyProcPtr)(void *, OTEventCode, OTResult, void *);
typedef OTNotifyProcPtr OTNotifyUPP;
extern int fake_upps;           /* made and not yet disposed of */
extern int fake_fail_upp;       /* the next UPP is not had */
#define NewOTNotifyUPP(f)     (fake_fail_upp ? (fake_fail_upp = 0, (OTNotifyUPP)0) \
                                             : (fake_upps++, (f)))
#define DisposeOTNotifyUPP(f) ((void)(f), fake_upps--)

#define kOTNoError             0L
#define kOTNoAddressErr        (-3154L)
#define kOTOutStateErr         (-3155L)
#define kOTLookErr             (-3158L)
#define kOTFlowErr             (-3161L)
#define kOTNoDataErr           (-3162L)
#define kOTAddressBusyErr      (-3172L)
#define kOTInvalidEndpointRef  ((EndpointRef)0)
#define kDefaultInetInterface  (-1L)

/* option management, as far as the backend asks */
#define INET_IP        0x00
#define IP_REUSEADDR   0x04
#define T_NEGOTIATE    0x0004
#define T_SUCCESS      0x0020
#define T_FAILURE      0x0040
#define T_YES          1

#define T_MORE        0x0001     /* an OTFlags bit, not an event */
#define T_LISTEN      0x0001
#define T_CONNECT     0x0002
#define T_DATA        0x0004
#define T_EXDATA      0x0008
#define T_DISCONNECT  0x0010
#define T_UDERR       0x0040
#define T_ORDREL      0x0080
#define T_GODATA      0x0100
#define T_PASSCON     0x1000

typedef struct { OTByteCount maxlen, len; UInt8 *buf; } TNetbuf;
typedef UInt32 OTQLen;
typedef struct { TNetbuf addr; OTQLen qlen; } TBind;
typedef struct { TNetbuf addr, opt, udata; long sequence; } TCall;
typedef struct { TNetbuf addr, opt, udata; } TUnitData;
typedef struct { TNetbuf addr, opt; long error; } TUDErr;
typedef struct TDiscon { TNetbuf udata; long reason; long sequence; } TDiscon;

typedef struct { UInt32 len, level, name, status; UInt32 value[1]; } TOption;
#define kOTFourByteOptionSize  (sizeof(TOption))
typedef struct { TNetbuf opt; OTFlags flags; } TOptMgmt;

typedef struct { UInt16 fAddressType; InetPort fPort; InetHost fHost; } InetAddress;
typedef struct { InetHost fAddress, fNetmask, fBroadcastAddr; } InetInterfaceInfo;

OSStatus InitOpenTransport(void);
void     CloseOpenTransport(void);
OTConfigurationRef OTCreateConfiguration(const char *path);
EndpointRef OTOpenEndpoint(OTConfigurationRef cfg, UInt32 flags, void *info,
                           OSStatus *err);
OSStatus OTCloseProvider(EndpointRef ep);
OSStatus OTBind(EndpointRef ep, TBind *req, TBind *ret);
OSStatus OTUnbind(EndpointRef ep);
OSStatus OTOptionManagement(EndpointRef ep, TOptMgmt *req, TOptMgmt *ret);
OSStatus OTInstallNotifier(EndpointRef ep, OTNotifyUPP proc, void *context);
OSStatus OTSetSynchronous(EndpointRef ep);
OSStatus OTSetAsynchronous(EndpointRef ep);
OSStatus OTSetBlocking(EndpointRef ep);
OSStatus OTSetNonBlocking(EndpointRef ep);
void     OTInitInetAddress(InetAddress *addr, InetPort port, InetHost host);
OSStatus OTInetGetInterfaceInfo(InetInterfaceInfo *info, long index);
OTResult OTLook(EndpointRef ep);
OSStatus OTConnect(EndpointRef ep, TCall *snd, TCall *rcv);
OSStatus OTRcvConnect(EndpointRef ep, TCall *call);
OSStatus OTListen(EndpointRef ep, TCall *call);
OSStatus OTAccept(EndpointRef listener, EndpointRef data, TCall *call);
OTResult OTSnd(EndpointRef ep, void *buf, OTByteCount n, OTFlags flags);
OTResult OTRcv(EndpointRef ep, void *buf, OTByteCount n, OTFlags *flags);
OSStatus OTSndDisconnect(EndpointRef ep, TCall *call);
OSStatus OTRcvDisconnect(EndpointRef ep, TDiscon *discon);
#define T_ACCEPTCOMPLETE 0x20000003
#define T_IDLE           2
#define T_DATAXFER       5
OTResult OTGetEndpointState(EndpointRef ep);
OSStatus OTSndOrderlyDisconnect(EndpointRef ep);
OSStatus OTRcvOrderlyDisconnect(EndpointRef ep);
OSStatus OTSndUData(EndpointRef ep, TUnitData *udata);
OSStatus OTRcvUData(EndpointRef ep, TUnitData *udata, OTFlags *flags);
OSStatus OTRcvUDErr(EndpointRef ep, TUDErr *uderr);

SInt8 OTAtomicAdd8(SInt32 toAdd, SInt8 *dest);
void OTAtomicSetBit(UInt8 *byte, unsigned long bit);
int  OTAtomicTestBit(UInt8 *byte, unsigned long bit);
int  OTAtomicClearBit(UInt8 *byte, unsigned long bit);

#endif
