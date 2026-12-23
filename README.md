# PeerTalk

A small C library for LAN peer-to-peer networking that spans eras: the same API
links into a 1987 Mac SE, a 1990s Power Mac, and a modern Linux or macOS
machine, and they all discover and message each other as equal peers. One
public header, zero heap allocation after startup, no threads.

## Features

- **31-function C89 API** with a single public header (`peertalk.h`)
- **3 platform backends**: POSIX (BSD sockets), MacTCP (68k/PPC), Open Transport (PPC)
- **Zero allocation after init** — all buffers pre-allocated in a single block
- **Automatic peer discovery** via UDP broadcast with instant leave notification
- **Automatic full-mesh topology** (`PT_EnableAutoMesh`) — opt-in, self-healing
- **Reliable (TCP) and fast (UDP)** message transports
- **~4,700 lines of SDK code** across all platforms

## Supported Platforms

| Platform | Backend | Build Target | Tested Hardware |
|----------|---------|-------------|-----------------|
| Linux / macOS | POSIX (BSD sockets) | `build/` | Any modern system |
| Mac OS X 10.4–10.7 (PPC + Intel) | POSIX, fat binary | `build-macosx-fat/` | Intel Mac mini (10.7.5) |
| Mac SE (68000) | MacTCP | `build-68k/` | Mac SE, 4 MB RAM |
| Performa 6200 (PPC 603) | MacTCP | `build-ppc-mactcp/` | Performa 6200, 40 MB RAM |
| Performa 6400 (PPC 603e) | Open Transport | `build-ppc-ot/` | Performa 6400, 48 MB RAM |
| Performa 630 (68LC040) | Open Transport | `build-68k-ot/` | Performa 630 (pending) |

## Quick Start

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

PeerTalk gives every peer the same three things — **discovery**,
**connections**, and **messages** — all driven from one `PT_Poll(ctx)` call in
your main loop. No threads: callbacks fire on your own thread, from inside
`PT_Poll`, or from a `PT_Disconnect` or `PT_DisconnectAll` call that itself
changes a link, so you never need locks. Do not call `PT_Poll` from a callback.
`PT_Shutdown` from a callback takes effect when the call that ran it returns.

`PT_Disconnect` returns at once; what was queued and the goodbye go out during
later `PT_Poll` calls (up to 8 s). `PT_Shutdown` is abortive, so keep polling
for a moment after a disconnect before shutting down.

- **Discovery** — each peer announces itself over UDP broadcast. You get an
  `on_discovered` callback when one appears and `on_peer_lost` when it leaves.
- **Connections** — call `PT_Connect` to open a TCP link to a peer, or call
  `PT_EnableAutoMesh(ctx, 1)` once and PeerTalk keeps every discovered peer
  connected for you: the lower IP of a pair dials (so there's no connect
  race), the higher one too if no link has come after 10 s, and a dropped
  link is re-dialed automatically.
- **Messages** — register a message type as `PT_RELIABLE` (TCP, ordered — game
  events, chat) or `PT_FAST` (UDP — positions, anything you'd rather drop than
  wait for), then `PT_Send` to one peer or `PT_Broadcast` to all.
  A reliable message may be up to `PT_MAX_MESSAGE_SIZE` (4096 bytes), a fast
  one up to 1400, between any two peers.

Peer identity is deterministic: peers are ranked by IP address, so every
machine independently agrees on who is "player 0" — no host, no negotiation.

## Prerequisites

- [Retro68](https://github.com/matthewdeaves/Retro68) fork for Classic Mac cross-compilation (`$RETRO68_TOOLCHAIN`)
- [clog](https://github.com/matthewdeaves/clog) — fetched automatically via FetchContent, or pass `-DCLOG_DIR=path` for a local checkout

## Building

```bash
# POSIX
mkdir -p build && cd build && cmake .. && make

# 68k MacTCP (Retro68 cross-compiler)
mkdir -p build-68k && cd build-68k
cmake .. -DCMAKE_TOOLCHAIN_FILE=$RETRO68_TOOLCHAIN/m68k-apple-macos/cmake/retro68.toolchain.cmake \
  -DPT_PLATFORM=MACTCP && make

# PPC Open Transport (Retro68 cross-compiler)
mkdir -p build-ppc-ot && cd build-ppc-ot
cmake .. -DCMAKE_TOOLCHAIN_FILE=$RETRO68_TOOLCHAIN/powerpc-apple-macos/cmake/retroppc.toolchain.cmake \
  -DPT_PLATFORM=OT && make
```

### Fat Mac OS X binary (PPC + Intel, 10.4–10.7)

The POSIX backend also builds as a single universal Mach-O that runs on any
Mac OS X 10.4–10.7 machine, PowerPC or Intel. It needs a vintage build host
(Intel Lion with Xcode 3.2.6 / the 10.4u SDK), not CMake — see
[tools/build-macosx-fat.md](tools/build-macosx-fat.md):

```bash
CLOG_DIR=~/clog tools/build-macosx-fat.sh   # run on the OS X build host
```

## Using as a Library

```cmake
# Option 1: FetchContent (automatic download of peertalk + clog)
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

# Option 2: Local checkout
set(PEERTALK_BUILD_TESTS OFF)
add_subdirectory(${PEERTALK_DIR} ${CMAKE_BINARY_DIR}/peertalk)
target_link_libraries(myapp PRIVATE peertalk)
```

## Project Structure

```
include/peertalk.h          # Single public header (C89, 31 functions)
src/core/                   # Platform-independent core
src/platform/posix/         # BSD sockets + select()
src/platform/mactcp/        # MacTCP async parameter blocks
src/platform/opentransport/ # OT endpoints + notifiers
tests/                      # test apps + test_seam core-logic unit tests
```

## Test Apps

| App | Pattern | What it tests |
|-----|---------|---------------|
| test_lifecycle | Connection | Discovery, connect, disconnect, reconnect, StopDiscovery, SetName, PeerLost |
| test_reliable | Chess (TCP) | Ordered reliable message exchange, chunking/reassembly |
| test_fast | Bomberman (UDP) | High-frequency positional updates at 60 Hz |
| test_chat | Chat (TCP) | Variable-length bidirectional messages |
| test_multi | Multi-peer | N-way discovery, connect all, broadcast to all, verify receipt |
| test_init_only | Init/shutdown | Memory allocation, error path validation (10 checks) |
| test_clog_minimal | Logging | clog library verification |
| test_seam | Core logic (white-box) | Event-seam transitions, framing/reassembly, discovery v2 parse, ranking, timeout sweeps, send-error paths, POSIX close and accept over loopback |
| net_node | LAN mesh | One node of `tools/mesh-test.sh`: ordered delivery, kill/restart, silent peer |

### Core-logic unit tests (no hardware)

`tests/test_seam.c` is the home for white-box unit tests of the
platform-independent core. Because the event-driven seam moved connection
lifecycle, framing/reassembly, discovery parsing, ranking, and timeout
logic out of the backends and into core, all of it is testable with a mock
backend and synthetic events, with no real hardware. The POSIX-only tests use
loopback sockets on ports the system picks, so it runs beside a real PeerTalk. Build and run it with the POSIX build:

```bash
cd build && make test_seam && ./test_seam
```

The MacTCP and Open Transport backends run on the build host too, against
fake transports (`CLOG_DIR=... tests/classic/run.sh`). The stand-in headers in
`tests/classic/stubs/` are not Apple's, so a real cross build is still needed.

Each test is written to **fail on pre-seam / broken logic** (verified by
mutation), so it catches regressions rather than merely exercising code.

## Several peers on one Linux host

PeerTalk needs ports 7353-7355 to itself, so run one instance per network
namespace: one container per peer on the same docker bridge network. Discovery
broadcasts reach every container on the bridge. A second instance in the same
namespace fails in `PT_Init`. `tools/mesh-test.sh` (three peers, one killed
and restarted, one frozen) is a working example. It needs Docker and runs for
over a minute, so it is a gate to run locally before a release, not part of CI.

It and `tools/two-peer-test.sh` need a local image with a compiler and CMake.
Make one from a pinned public base:

```bash
docker build -t pt-dev - <<'END'
FROM ubuntu:24.04@sha256:562111b88caa79c71391c0c4d3c2114a7d5c35915c20561fd893cb1e07929e6b
RUN apt-get update && apt-get install -y build-essential cmake
END
CLOG_DIR=/path/to/clog tools/mesh-test.sh pt-dev
```

## Link health and delivery

- `PT_Send` with `PT_RELIABLE` returning `PT_OK` means the message is delivered
  or the peer is reported disconnected. The application does not retry or
  acknowledge.
- A new connection from an already connected peer (crossed dials, or a restart)
  replaces the old one and is reported as `on_disconnected` (error) followed by
  `on_connected`, because messages queued on the old one are lost.
- `PT_Disconnect` returns at once. What was queued, then the goodbye, is sent
  in the background by later `PT_Poll` calls, for up to 8 s.
- On MacTCP the UDP buffers are in the system heap. If the app quits while
  the driver still holds a UDP write (a few seconds are allowed for it), that
  stream and up to 24 KB are left behind until restart, not freed under it.
  Should the system heap be full they come from the application heap, and
  quitting then waits for the write however long it takes.
- A peer that announced it was leaving (`PT_Shutdown` on its side) is reported
  as `PT_QUIT`. Data still unread from it is lost.
- A peer that goes silent is disconnected after 8 s, or 20 s if only its
  reliable link is silent and fast messages still arrive (a lossy Wi-Fi). Call `PT_Poll` at least
  every few seconds, or the other side drops you.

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

## Message rate on a slow Mac

Measured on a real Mac SE (8 MHz 68000, System 6, MacTCP): each UDP datagram
received takes about 15 ms of its time and each one sent about 10 ms, nearly all
of it inside MacTCP. The size (14 or 60 bytes) and the checksum make no
difference. At 20 datagrams a second that is a third of the machine, so put
several things in one datagram and send slow peers fewer of them. Up to 16 can
wait between two calls of `PT_Poll`; beyond that, or beyond 8 KB, they are lost.

## Hardware Testing

Deploy and run test binaries on real Classic Mac hardware using the [classic-mac-hardware-mcp](https://github.com/matthewdeaves/classic-mac-hardware-mcp) MCP server. See its README for setup.

### Getting a run log off a machine with no FTP

A Classic Mac GUI app's stdout does **not** reach the LaunchAPPL out-file, so
`execute_binary` can't return the log inline. Instead the test apps mirror
every log line to PeerTalk's UDP debug broadcast (port 7356); capture it on
the host with `socat` — works for any machine on the LAN, including the
FTP-less Mac SE:

```bash
timeout 55 socat -u UDP-RECV:7356,reuseaddr - > run.log &   # clean log each run
timeout 55 ./build/test_lifecycle --name POSIXHOST &        # a peer to talk to
# ...run the Mac binary via the MCP, then:
grep '<mac-ip>' run.log     # that machine's own lines; verdict = *** PASS ***
```

Both peers' logs land in one file, tagged `[name@ip]`. Machines with FTP can
still pull the `PT_<appname>` clog file directly.

## Hardware Verification

1.14.1 has carried whole network games between a real Mac SE (MacTCP), Performa
6200 (PPC MacTCP) and Power Macintosh 6400 (Open Transport), all three in one
match with the same result on each. The test apps were last run on real
hardware with 1.13.

Emulated Macs with 1.14, each talking to a Linux peer:

- **Mac SE** (System 6.0.8, MacTCP): connects, and quitting with a connection
  open is reported as `PT_QUIT` by the other side, 3 times out of 3. A killed
  peer was noticed within 5 s and a cut link within 8 s, with a reconnection
  after both.
- **Power Macintosh** (Mac OS 9.2.2, Open Transport): test_lifecycle PASS, 12 of
  12 quick connections right after launch accepted, and the same `PT_QUIT`. A
  killed peer was noticed within 6 s and a cut link within 9 s, with a
  reconnection after both.

Emulators say nothing about speed on the real machines.

Last results on real hardware (1.13 and earlier):

- **Mac SE** (68000, System 6.0.8, MacTCP): test_lifecycle, test_reliable, test_multi PASS
- **Performa 6200** (PPC 603, System 7.5.3, MacTCP): test_lifecycle, test_reliable, test_multi, test_init_only PASS
- **Performa 6400** (PPC 603e, System 7.6.1, Open Transport): test_lifecycle, test_reliable, test_multi, test_init_only PASS

4-peer multi-peer test verified (1.13 and earlier): all 4 machines (POSIX + Mac SE + 6200 + 6400) discovering, connecting, and exchanging broadcasts simultaneously.

## Design Principles

1. Every feature serves Bomberman, Chess, or Chat
2. Pre-allocate everything at init, zero malloc after
3. Poll-based I/O on all platforms (no threads)
4. C89 for maximum portability
5. Measure on real hardware, document honestly

## Documentation

- [Architecture Diagrams](ARCHITECTURE.md) — C4 Mermaid diagrams (Context, Container, Component, Deployment)
- [API Contract](specs/001-peertalk-sdk/contracts/peertalk-api.md)
- [Specification](specs/001-peertalk-sdk/spec.md)
- [Research Decisions](specs/001-peertalk-sdk/research.md)

## Dependencies

[Retro68](https://github.com/matthewdeaves/Retro68) (cross-compilation) + [clog](https://github.com/matthewdeaves/clog) (auto-fetched) -> peertalk -> [csend](https://github.com/matthewdeaves/csend), [BomberTalk](https://github.com/matthewdeaves/BomberTalk)
