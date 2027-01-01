/* A 1.x message callback: it has no `type`. A compiler only warns about the
   wrong pointer, so the header must turn PT_OnMessage(ctx, t, old, ...) into
   an error. CMakeLists.txt runs this as a test that passes only if it does
   not compile. */

#include "peertalk.h"

static void old_callback(PT_Peer *peer, const void *data, size_t len,
                         void *user_data)
{
    (void)peer;
    (void)data;
    (void)len;
    (void)user_data;
}

void register_old(PT_Context *ctx);

void register_old(PT_Context *ctx)
{
    PT_OnMessage(ctx, 1, old_callback, NULL);
}
