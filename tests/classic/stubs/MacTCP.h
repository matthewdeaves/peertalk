#ifndef STUB_MACTCP_H
#define STUB_MACTCP_H
#include "mac_types.h"
#include "Devices.h"

typedef unsigned long  ip_addr;
typedef unsigned short tcp_port;
typedef unsigned long  StreamPtr;
typedef struct ICMPReport ICMPReport;

#define inProgress         1
#define connectionClosing  (-23005)
#define openFailed         (-23015)
#define commandTimeout     (-23016)
#define connectionTerminated (-23012)

enum {  /* csCode */
    ipctlGetAddr = 15,
    UDPCreate = 20, UDPRead, UDPBfrReturn, UDPWrite, UDPRelease,
    TCPCreate = 30, TCPPassiveOpen, TCPActiveOpen, TCPSend, TCPRcv,
    TCPClose, TCPAbort, TCPStatus, TCPRelease
};
enum { TCPClosing = 1, TCPULPTimeout, TCPTerminate, TCPDataArrival, TCPUrgent };

/* The backend calls this where an ASR could interrupt its poll. */
void fake_asr_window(void);
#define PT_ASR_WINDOW() fake_asr_window()
void fake_round_window(void);
#define PT_ROUND_WINDOW() fake_round_window()

typedef struct { unsigned short length; Ptr ptr; } wdsEntry;

typedef pascal void (*TCPNotifyUPP)(StreamPtr, unsigned short, Ptr,
                                    unsigned short, ICMPReport *);
typedef pascal void (*UDPNotifyUPP)(StreamPtr, unsigned short, Ptr,
                                    ICMPReport *);
extern int fake_fail_upp;       /* the next TCP UPP is not had */
#define NewTCPNotifyUPP(f)      (fake_fail_upp ? (fake_fail_upp = 0, (TCPNotifyUPP)0) : (f))
#define NewUDPNotifyUPP(f)      (f)
#define DisposeTCPNotifyUPP(f)  ((void)(f))
#define DisposeUDPNotifyUPP(f)  ((void)(f))

typedef struct {
    void          *ioCompletion;
    volatile OSErr ioResult;
    short          ioCRefNum;
    short          csCode;
    StreamPtr      tcpStream;
    struct {
        struct {
            Ptr rcvBuff; unsigned long rcvBuffLen;
            TCPNotifyUPP notifyProc; Ptr userDataPtr;
        } create;
        struct {
            signed char ulpTimeoutValue, ulpTimeoutAction, validityFlags;
            signed char commandTimeoutValue;
            ip_addr remoteHost; tcp_port remotePort;
            ip_addr localHost;  tcp_port localPort;
        } open;
        struct {
            signed char ulpTimeoutValue, ulpTimeoutAction, validityFlags;
            unsigned char pushFlag, urgentFlag;
            Ptr wdsPtr; unsigned long sendFree;
            unsigned short sendLength; Ptr userDataPtr;
        } send;
        struct {
            signed char ulpTimeoutValue, ulpTimeoutAction, validityFlags;
        } close;
        struct {
            signed char commandTimeoutValue;
            unsigned char markFlag, urgentFlag;
            Ptr rcvBuff; unsigned short rcvBuffLen;
        } receive;
        struct {
            unsigned char connectionState;
            unsigned short amtUnackedData, amtUnreadData;
        } status;
    } csParam;
} TCPiopb;

typedef struct {
    void          *ioCompletion;
    volatile OSErr ioResult;
    short          ioCRefNum;
    short          csCode;
    StreamPtr      udpStream;
    struct {
        struct {
            Ptr rcvBuff; unsigned long rcvBuffLen;
            UDPNotifyUPP notifyProc; unsigned short localPort;
            Ptr userDataPtr;
        } create;
        struct {
            unsigned short reserved;
            ip_addr remoteHost; tcp_port remotePort;
            Ptr wdsPtr; unsigned char checkSum;
            unsigned short sendLength; Ptr userDataPtr;
            tcp_port localPort;
        } send;
        struct {
            unsigned short timeOut; ip_addr remoteHost;
            tcp_port remotePort; Ptr rcvBuff; unsigned short rcvBuffLen;
            unsigned short secondTimeStamp; Ptr userDataPtr;
        } receive;
    } csParam;
} UDPiopb;

typedef struct {
    void          *ioCompletion;
    volatile OSErr ioResult;
    short          ioCRefNum;
    short          csCode;
    ip_addr        ourAddress;
} GetAddrParamBlock;

#define duplicateSocket        (-23017)

#endif
