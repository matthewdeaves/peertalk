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
| 68030 and 68040 | 7.6.1 to 8.1 with Open Transport | 68k, Open Transport (it builds; never run on a real Mac) |
| Power Mac | with MacTCP | PPC, MacTCP |
| Power Mac | 7.6.1 to 9 with Open Transport | PPC, Open Transport |
| Power Mac | 8.6 to 9 with CarbonLib | Carbon (the example has run on emulated Mac OS 9.2.2; never on a real Mac) |
| Mac OS X 10.4 and later (PowerPC, Intel, Apple Silicon) | | native |
| Linux | | native |

For a classic Mac you need Retro68 and Apple's Universal Interfaces, which you
must find yourself: see [Building](docs/building.md#retro68-and-apples-interfaces).

A 64-bit big-endian host (ppc64, s390x) is not supported.

## A quick look

A whole program, in order. The top of the file:

```c
#include <stdio.h>     /* printf */
#include <unistd.h>    /* usleep */
#include <clog.h>
#include <peertalk.h>

#define MSG_CHAT 1     /* your own message types: 0 to 253 */
static PT_Context *ctx;
```

What PeerTalk calls back:

```c
static void on_connected(PT_Peer *peer, void *user_data)
{
    if (PT_Send(ctx, peer, MSG_CHAT, "hello", 5) != PT_OK)
        printf("hello not sent\n");
}

static void on_chat(PT_Peer *peer, unsigned char type, const void *data,
                    size_t len, void *user_data)
{
    printf("%s: %.*s\n", PT_GetPeerName(peer), (int)len, (const char *)data);
}
```

Starting up:

```c
static int start(const char *name)
{
    clog_init("MyApp", CLOG_LVL_WARN);   /* first, so a failure says why */
    if (PT_Init(&ctx, name) != PT_OK)    /* the name the others see */
        return 0;
    if (PT_SetAppID(ctx, "my game 1") != PT_OK)  /* meet only others */
        return 0;                                /* running this */
    PT_RegisterMessage(ctx, MSG_CHAT, PT_RELIABLE);
    PT_OnConnected(ctx, on_connected, NULL);
    PT_OnMessage(ctx, MSG_CHAT, on_chat, NULL);
    PT_EnableAutoMesh(ctx, 1);           /* stay connected to everyone */
    return PT_StartDiscovery(ctx) == PT_OK;
}
```

And the main loop:

```c
int main(void)
{
    int frames = 3000;         /* half a minute; yours ends on quit */

    if (!start("Alice"))
        return 1;
    while (frames-- > 0) {
        PT_Poll(ctx);          /* everything happens in here */
        usleep(10000);         /* your game's frame, or a pause */
    }
    PT_Shutdown(ctx);
    clog_shutdown();
    return 0;
}
```

`PT_Poll` never waits, so a loop with nothing else to do needs a pause, or it
takes a whole processor. On a classic Mac `WaitNextEvent` is the pause.

On a classic Mac (not Carbon) call `InitGraf(&qd.thePort)` before `PT_Init`, as
any program with a window does. PeerTalk gives the system time, and the system
needs QuickDraw set up for that; without it a 68000 can bomb on quitting. A
Retro68 `CONSOLE` program has done it once it has printed something.

On Linux and Mac OS X, `PT_Wait` pauses until the network wants a `PT_Poll`.

**How long may the pause be?** At most 5 s, also while a menu is held down or a
file loads: a machine silent for 8 s is dropped. A message that arrives during
a pause waits for its end, so a game wants a few
milliseconds and a chat window is fine with a tenth of a second.

Three complete programs. [`examples/hello/`](examples/hello) is two machines
saying hello, with a whole `CMakeLists.txt` to copy, for a classic Mac or any
other. [`examples/classic/`](examples/classic) is a classic Mac application with
its event loop, and [`examples/chat.c`](examples/chat.c) is a
small chat for Mac OS X and Linux:

```sh
cmake -B build && cmake --build build
./build/peertalk_chat alice      # and on another machine: bob
```

Every function and every rule for calling it is in one header,
[`include/peertalk.h`](include/peertalk.h).

## How it works

- **Finding peers.** Each machine announces itself with a UDP broadcast. You get
  one callback when a peer appears and one when it goes, and none in between:
  a link that ends does not report the peer again.
- **Connecting.** Call `PT_EnableAutoMesh(ctx, 1)` and PeerTalk connects to
  everyone it finds, and brings back a link that was cut. Prefer to choose?
  Call `PT_Connect`, and call it again after a pause if the link ends.
- **Sending.** Register each message type as `PT_RELIABLE` (TCP, in order, up to
  4096 bytes) or `PT_FAST` (UDP, may be lost, up to 1400 bytes). Then `PT_Send`
  to one peer; to everybody, to each in turn.
- **Who is player one?** Peers are ranked by IP address, so every machine works
  out the same order without asking.

## Add it to your project

These pages and the examples describe 3.0.0. Coming from 2.0.0, see
[upgrading](docs/details.md#upgrading-to-300).

```cmake
include(FetchContent)
set(CLOG_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(PEERTALK_BUILD_TESTS OFF CACHE BOOL "" FORCE)
FetchContent_Declare(clog GIT_TAG v1.7.4 GIT_SHALLOW TRUE
    GIT_REPOSITORY https://github.com/matthewdeaves/clog.git)
FetchContent_Declare(peertalk GIT_TAG v3.0.0 GIT_SHALLOW TRUE
    GIT_REPOSITORY https://github.com/matthewdeaves/peertalk.git)
FetchContent_MakeAvailable(clog peertalk)
target_link_libraries(myapp PRIVATE peertalk clog)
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
