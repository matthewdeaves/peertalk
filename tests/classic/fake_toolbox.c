/* The Toolbox calls a stuck quit makes: events, volumes and the
   Notification Manager. */
#include "mac_types.h"
#include "fake.h"
#include <Events.h>
#include <Files.h>
#include <Notification.h>
#include <Sound.h>

#include <string.h>

int fake_flushed, fake_notices, fake_notice_up;

unsigned char GetNextEvent(short mask, EventRecord *event)
{
    (void)mask;
    (void)event;
    (void)TickCount();          /* time passes while events are asked for */
    return 0;
}

/* two volumes */
OSErr PBHGetVInfoSync(HParamBlockRec *pb)
{
    if (pb->volumeParam.ioVolIndex > 2) return -35;    /* nsvErr */
    pb->volumeParam.ioVRefNum = (short)-pb->volumeParam.ioVolIndex;
    return noErr;
}

OSErr FlushVol(const unsigned char *name, short vRefNum)
{
    (void)name;
    if (vRefNum < 0) fake_flushed |= 1 << -vRefNum;
    return noErr;
}

void SysBeep(short duration) { (void)duration; }

OSErr NMInstall(NMRec *rec)
{
    /* a notice the Mac could not show does not count */
    if (rec->qType == nmType &&
        rec->nmStr[0] == strlen((const char *)rec->nmStr + 1))
        fake_notices++;
    fake_notice_up = 1;
    return noErr;
}

OSErr NMRemove(NMRec *rec)
{
    (void)rec;
    fake_notice_up = 0;
    return noErr;
}
