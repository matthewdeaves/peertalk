# PeerTalk

Networking for games and apps that lets a 1987 Mac SE, a Power Mac and a new
computer find each other and play together on the same network.

There is no server and no host. Every machine runs the same small C library,
finds the others by itself, and talks to them as an equal.

- **Finds other players** on the local network and tells you when they leave.
- **Keeps everyone connected**, and reconnects after a dropped link.
- **Two ways to send**: reliable for things that must arrive, fast for things
  like positions.
- **No threads**: you call `PT_Poll` in your main loop, and it calls you back.
- **Kind to old Macs**: plain C89, with all memory taken at startup.

See it at work in [FuseBots](https://github.com/matthewdeaves/FuseBots), a game
for up to four players across four decades of Macs.

## Works on

| Computer | Networking |
|---|---|
| Mac SE and other 68k Macs | MacTCP |
| Power Macs with classic Mac OS | MacTCP or Open Transport |
| Mac OS X 10.4 and later, PowerPC, Intel and Apple Silicon | Built in |
| Linux | Built in |

## A quick look

```c
#include "peertalk.h"

PT_Context *ctx;
PT_Init(&ctx, "MyApp");

PT_OnPeerDiscovered(ctx, on_discovered, NULL);
PT_OnConnected(ctx, on_connected, NULL);
PT_OnMessage(ctx, MSG_CHAT, on_chat, NULL);

PT_RegisterMessage(ctx, MSG_CHAT, PT_RELIABLE);
PT_StartDiscovery(ctx);
PT_EnableAutoMesh(ctx, 1);   /* stay connected to everyone we discover */

while (running) {
    PT_Poll(ctx);            /* everything happens in here */
}

PT_Shutdown(ctx);
```

A complete program, a small chat, is in
[`examples/chat.c`](examples/chat.c). On Mac OS X or Linux:

```sh
cmake -B build && cmake --build build
./build/peertalk_chat alice      # and on another machine: bob
```

Every function is explained in one header,
[`include/peertalk.h`](include/peertalk.h).

## How it works

- **Finding peers.** Each machine announces itself with a UDP broadcast. You get
  one callback when a peer appears and another when it goes.
- **Connecting.** Call `PT_EnableAutoMesh(ctx, 1)` and PeerTalk connects to
  everyone it finds. Prefer to choose? Call `PT_Connect` yourself.
- **Sending.** Register each message type as `PT_RELIABLE` (TCP, in order, up to
  4096 bytes) or `PT_FAST` (UDP, may be lost, up to 1400 bytes). Then `PT_Send`
  to one peer or `PT_Broadcast` to all.
- **Who is player one?** Peers are ranked by IP address, so every machine works
  out the same order without asking.

## What it does not do

- **No internet play.** It finds machines on the same subnet only. Nothing
  crosses a router, and there is no matchmaking or NAT traversal. No IPv6.
- **No security.** Nothing is encrypted or checked for who sent it. Use it on
  a network you trust, and treat what arrives as untrusted input.
- **No conversion of your data.** Byte order is yours to handle between
  68k/PPC (big-endian) and Intel/ARM.
- **No big transfers.** A message is at most 4096 bytes; split anything longer.
- **No large crowds.** A classic Mac knows at most 7 other machines.
- **One program per machine** can use it at a time.

## Add it to your project

```cmake
include(FetchContent)
FetchContent_Declare(clog
    GIT_REPOSITORY https://github.com/matthewdeaves/clog.git
    GIT_TAG        v1.5.1
    GIT_SHALLOW    TRUE
)
set(CLOG_BUILD_TESTS OFF CACHE BOOL "" FORCE)
FetchContent_MakeAvailable(clog)

FetchContent_Declare(peertalk
    GIT_REPOSITORY https://github.com/matthewdeaves/peertalk.git
    GIT_TAG        v1.14.1
    GIT_SHALLOW    TRUE
)
set(PEERTALK_BUILD_TESTS OFF CACHE BOOL "" FORCE)
FetchContent_MakeAvailable(peertalk)
target_link_libraries(myapp PRIVATE peertalk clog)
```

## Three rules

1. Call `PT_Poll` often. If your app goes quiet for 8 seconds, the others drop it.
2. Don't call `PT_Poll` from inside a callback.
3. On a Classic Mac, allocate the memory your app must have before `PT_Init`.
   PeerTalk sizes itself from what is left.

## Read more

- [PeerTalk in detail](docs/details.md): lost connections, memory use, how much
  an old Mac can take, and moving up from 1.13
- [When machines do not see each other](docs/troubleshooting.md)
- [Building it yourself](docs/building.md) and [testing](docs/testing.md)
- [How it is designed](ARCHITECTURE.md)

## Related

[clog](https://github.com/matthewdeaves/clog) does the logging and is fetched for
you. [csend](https://github.com/matthewdeaves/csend) is a chat app built on
PeerTalk. Classic Mac builds use
[Retro68](https://github.com/autc04/Retro68).

[0BSD](LICENSE): use it for anything, no credit needed.
