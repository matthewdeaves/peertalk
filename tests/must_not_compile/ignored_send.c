/* A send whose answer is dropped: the message may never leave. GCC and clang
   must name the call. CMakeLists.txt makes that warning an error and runs this
   as a test that passes only if it does not compile. */

#include "peertalk.h"

void send_and_forget(PT_Context *ctx, PT_Peer *peer);

void send_and_forget(PT_Context *ctx, PT_Peer *peer)
{
    PT_Send(ctx, peer, 1, "hi", 2);
}
