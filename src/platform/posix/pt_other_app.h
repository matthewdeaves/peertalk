/*
 * pt_other_app.h -- not part of PeerTalk's interface: for a program that
 * serves several identities on one machine, a context for each, over this
 * backend (a game hub).
 */
#ifndef PT_OTHER_APP_H
#define PT_OTHER_APP_H

#include "peertalk.h"

/* Called as PeerTalk notes a machine running another program than this
   context's: nonzero says "that one is served", and no "Ignoring" line is
   logged.  It must not call PeerTalk.  cb NULL ends it. */
typedef int (*PT_OtherAppCallback)(const char *app_id, void *user_data);
void PT_OnOtherApp(PT_Context *ctx, PT_OtherAppCallback cb, void *user_data);

#endif /* PT_OTHER_APP_H */
