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
    PT_Poll(ctx);            /* discovery, connections, and messages all happen here */
}

PT_Shutdown(ctx);
```

Every function is documented inline in the single public header,
[`include/peertalk.h`](include/peertalk.h) — that's the API reference.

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

## Add it to your project

```cmake
include(FetchContent)
FetchContent_Declare(clog
    GIT_REPOSITORY https://github.com/matthewdeaves/clog.git
    GIT_TAG        v1.5.0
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

More: [building it yourself](docs/building.md), [testing](docs/testing.md),
[how it is designed](ARCHITECTURE.md).

## Rules to follow

- Call `PT_Poll` at least every few seconds. A peer that is silent for 8 s is
  disconnected.
- Don't call `PT_Poll` from inside a callback.
- `PT_Send` with `PT_RELIABLE` returning `PT_OK` means the message is delivered
  or the peer is reported disconnected. The application does not retry or
  acknowledge.
- A new connection from an already connected peer (crossed dials, or a restart)
  replaces the old one and is reported as `on_disconnected` (error) followed by
  `on_connected`, because messages queued on the old one are lost.
- `PT_Disconnect` returns at once. What was queued, then the goodbye, is sent
  by later `PT_Poll` calls, for up to 8 s, so keep polling for a moment before
  `PT_Shutdown`.
- A peer that announced it was leaving (`PT_Shutdown` on its side) is reported
  as `PT_QUIT`. Data still unread from it is lost.
- A peer that goes silent is disconnected after 8 s, or 20 s if only its
  reliable link is silent and fast messages still arrive (a lossy Wi-Fi). Call
  `PT_Poll` at least every few seconds, or the other side drops you.

## Upgrading to 1.14

- Upgrade every node together. A link is now kept alive every 2 s and dropped
  after 8 s of silence, so an older peer is timed out, and so is an app that
  stops calling `PT_Poll` for more than 8 s.
- The largest reliable message is `PT_MAX_MESSAGE_SIZE`, 4096 bytes, between
  any two peers. Up to 1.13 it was 64 KB where memory allowed; `PT_Send` and
  `PT_Broadcast` now refuse a longer one with `PT_ERR_NO_ROOM`. Split large
  data yourself.
- `PT_Disconnect` returns at once and sends what is queued in the background;
  keep calling `PT_Poll` for a moment before `PT_Shutdown`.
- If both ends call `PT_StopDiscovery` and the link is then cut for more than
  15 s, they do not find each other again until one calls `PT_StartDiscovery`.

## Memory on Classic Mac

PeerTalk allocates everything in `PT_Init` and nothing afterwards. It sizes
itself from `FreeMem()` at that moment: it may take up to 75% of it (the
`PeerTalk may take up to` log line, a ceiling), but takes far less on any but
the smallest heaps. The `Mac sizing` log line estimates what it took. For 7
peers, roughly:

| Free heap at `PT_Init` | MacTCP | Open Transport |
|---|---|---|
| under 2 MB | 190 KB | 110 KB |
| 2 to 8 MB (a 4 MB SE) | 300 KB | 210 KB |
| 8 MB or more | 730 KB | 620 KB |

With very little free memory it also lowers the number of peers. The stack
takes some memory of its own on top (Open Transport per endpoint).

Allocate the memory your app must have before calling `PT_Init`, so that
PeerTalk sizes itself from what is left.

On MacTCP the UDP buffers are in the system heap. If the app quits while
the driver still holds a UDP write (a few seconds are allowed for it), that
stream and up to 24 KB are left behind until restart, not freed under it.
Should the system heap be full they come from the application heap, and
quitting then waits for the write however long it takes.

## Message rate on a slow Mac

Measured on a real Mac SE (8 MHz 68000, System 6, MacTCP): each UDP datagram
received takes about 15 ms of its time and each one sent about 10 ms, nearly all
of it inside MacTCP. The size (14 or 60 bytes) and the checksum make no
difference. At 20 datagrams a second that is a third of the machine, so put
several things in one datagram and send slow peers fewer of them. Up to 16 can
wait between two calls of `PT_Poll`; beyond that, or beyond 8 KB, they are lost.

## Related

[clog](https://github.com/matthewdeaves/clog) does the logging and is fetched for
you. [csend](https://github.com/matthewdeaves/csend) is a chat app built on
PeerTalk. Classic Mac builds use
[Retro68](https://github.com/matthewdeaves/Retro68).

[0BSD](LICENSE): use it for anything, no credit needed.
