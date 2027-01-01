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

## What it does not do

- **No internet play.** It finds machines on the same subnet only. Nothing
  crosses a router, and there is no matchmaking or NAT traversal. No IPv6.
- **No security.** Nothing is encrypted or checked for who sent it. Use it on
  a network you trust, and treat what arrives as untrusted input.
- **No conversion of your data.** Byte order is yours to handle between
  68k/PPC (big-endian) and Intel/ARM. So are character sets: a classic Mac
  types names in MacRoman, a modern machine usually in UTF-8.
- **No big transfers.** A message is at most 4096 bytes; split anything longer.
- **No large crowds.** A classic Mac links to at most 8 other machines.
- **One program per machine** can use it at a time.
- **No matching of programs unless you ask.** Name yours with `PT_SetAppID`, as
  below, or every PeerTalk program on the network joins every other.

## Works on

| Mac | System | Build for |
|---|---|---|
| Mac SE and other 68000 Macs | 6 or 7 | 68k, MacTCP |
| 68030 and 68040 | with MacTCP | 68k, MacTCP |
| 68030 and 68040 | 7.6.1 to 8.1 with Open Transport | 68k, Open Transport (built by CI, not run on a real Mac) |
| Power Mac | with MacTCP | PPC, MacTCP |
| Power Mac | 7.6.1 to 9 with Open Transport | PPC, Open Transport |
| Power Mac | 8.6 to 9 with CarbonLib | Carbon (the example has run on emulated Mac OS 9.2.2; never on a real Mac) |
| Mac OS X 10.4 and later (PowerPC, Intel, Apple Silicon) | | native |
| Linux | | native |

A 64-bit big-endian host (ppc64, s390x) is not supported.

## A quick look

```c
#include <unistd.h>    /* usleep */
#include <clog.h>
#include <peertalk.h>

PT_Context *ctx;

clog_init("MyApp", CLOG_LVL_WARN);   /* first, so that a failure says why */
if (PT_Init(&ctx, "Alice") != PT_OK) /* the name the others see */
    return 1;
if (PT_SetAppID(ctx, "my game 1") != PT_OK)   /* meet only others running */
    return 1;                                 /* this: 15 bytes at most */

PT_OnPeerDiscovered(ctx, on_discovered, NULL);
PT_OnConnected(ctx, on_connected, NULL);
PT_OnMessage(ctx, MSG_CHAT, on_chat, NULL);

PT_RegisterMessage(ctx, MSG_CHAT, PT_RELIABLE);
PT_StartDiscovery(ctx);
PT_EnableAutoMesh(ctx, 1);   /* stay connected to everyone we discover */

while (running) {
    PT_Poll(ctx);            /* everything happens in here */
    usleep(10000);           /* your game's frame, or a pause */
}

PT_Shutdown(ctx);
clog_shutdown();
```

`PT_Poll` never waits, so a loop with nothing else to do needs a pause, or it
takes a whole processor. On a classic Mac `WaitNextEvent` is the pause.

Two complete programs: [`examples/classic/`](examples/classic) is a classic Mac
application with its event loop, and [`examples/chat.c`](examples/chat.c) is a
small chat for Mac OS X and Linux:

```sh
cmake -B build && cmake --build build
./build/peertalk_chat alice      # and on another machine: bob
```

Every function and every rule for calling it is in one header,
[`include/peertalk.h`](include/peertalk.h).

## How it works

- **Finding peers.** Each machine announces itself with a UDP broadcast. You get
  one callback when a peer appears and another when it goes. The first one comes
  again when a connection ends and the peer is still there, with no loss in
  between, so do not count players by it.
- **Connecting.** Call `PT_EnableAutoMesh(ctx, 1)` and PeerTalk connects to
  everyone it finds. Prefer to choose? Call `PT_Connect`.
- **Sending.** Register each message type as `PT_RELIABLE` (TCP, in order, up to
  4096 bytes) or `PT_FAST` (UDP, may be lost, up to 1400 bytes). Then `PT_Send`
  to one peer or `PT_Broadcast` to all.
- **Who is player one?** Peers are ranked by IP address, so every machine works
  out the same order without asking.

## Add it to your project

v1.14.1 is the latest release. These pages and the examples describe the source
on `main`, which has later changes: see
[upgrading](docs/details.md#upgrading-to-200). To build what
is described here, put a commit from `main` in `GIT_TAG` and drop
`GIT_SHALLOW`.

```cmake
include(FetchContent)
FetchContent_Declare(clog
    GIT_REPOSITORY https://github.com/matthewdeaves/clog.git
    GIT_TAG        v1.7.3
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
# v1.14.1 needs this, later sources hand it on: see docs/building.md
if(CMAKE_SYSTEM_NAME STREQUAL "Retro68")
    target_compile_options(myapp PRIVATE -fno-fold-mem-offsets)
endif()
```

## Read more

- [PeerTalk in detail](docs/details.md): memory use, how much an old Mac can
  take, and what changes when you upgrade
- [When machines do not see each other](docs/troubleshooting.md)
- [Building it yourself](docs/building.md) and [testing](docs/testing.md)
- [How it is designed](ARCHITECTURE.md)

## Related

[clog](https://github.com/matthewdeaves/clog) does the logging and is fetched for
you. [csend](https://github.com/matthewdeaves/csend) is a chat app built on
PeerTalk. Classic Mac builds use
[Retro68](https://github.com/autc04/Retro68).

[0BSD](LICENSE): use it for anything, no credit needed.
