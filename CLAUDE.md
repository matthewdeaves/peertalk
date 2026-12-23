# peertalk Development Guidelines

## Constitution (Binding)

These 11 principles govern ALL implementation decisions. Full text: `.specify/memory/constitution.md`

1. **Three Apps Are the Spec** — Every feature MUST serve Bomberman, Chess, or Chat. If none need it, don't build it.
2. **SDK Handles the Protocol** — Framing, chunking, transport selection, discovery, liveness are invisible to the app.
3. **Honest About Platform Limits** — Measure on real hardware, document honestly. Never assume.
4. **Simple Defaults, No Knobs** — One TCP + one UDP per peer. No config structs. Add a setter only if an app needs tuning.
5. **Pre-Allocate Everything** — Zero malloc after PT_Init. All buffers allocated at init.
6. **Adapt at Init, Not Runtime** — FreeMem() at startup sizes buffers. No runtime adaptation or capability negotiation. Fixed-interval protocol timers (discovery, keepalive) are not adaptation.
7. **Logging Is Separate** — clog is an external dependency, never exposed in peertalk.h.
8. **Test Apps and Demo Apps Prove the SDK** — The test apps exercise all three app patterns. Demo apps (csend-pt) prove the SDK with real applications.
9. **Keep It Small** — Target under 15,000 lines total across all platforms.
10. **C89 for Portability** — All SDK code MUST be C89/C90. Test apps (POSIX only) may use C11.
11. **Use Standard Tools, Don't Reinvent** — Dev/test tooling reuses standard programs (socat, jq, cmake). If a tool is missing, ask the user to install it — don't hand-roll a bespoke replacement. Tooling only; SDK stays dependency-light (VII, IX).

## Before Every Change

- [ ] Does this serve Bomberman, Chess, or Chat? (I) — if no, don't build it
- [ ] Am I adding config knobs or options? (IV) — if yes, stop
- [ ] Does this allocate after init? (V) — if yes, redesign
- [ ] Is this C89-clean in SDK code? (X) — if not, fix it

## Project Structure

```
include/peertalk.h          # Single public header (C89, 31 functions)
src/core/                   # Platform-independent core
src/platform/posix/         # BSD sockets + select()
src/platform/mactcp/        # MacTCP async parameter blocks (68k)
src/platform/opentransport/ # OT endpoints + notifiers (PPC)
tests/                      # Four test apps (C11 on POSIX)
specs/001-peertalk-sdk/     # Spec, plan, tasks, contracts, research
```

## Build Commands

clog dependency: `$CLOG_DIR` (defaults to `~/clog`) — built from source via `add_subdirectory` (no pre-built library needed).

```bash
# POSIX (build/)
mkdir -p build && cd build && cmake .. -DCLOG_DIR=$CLOG_DIR && make

# 68k MacTCP (build-68k/) — for Mac SE
mkdir -p build-68k && cd build-68k && \
cmake .. -DCMAKE_TOOLCHAIN_FILE=$RETRO68_TOOLCHAIN/m68k-apple-macos/cmake/retro68.toolchain.cmake \
  -DPT_PLATFORM=MACTCP -DCLOG_DIR=$CLOG_DIR && make

# PPC Open Transport (build-ppc-ot/) — for Performa 6400
mkdir -p build-ppc-ot && cd build-ppc-ot && \
cmake .. -DCMAKE_TOOLCHAIN_FILE=$RETRO68_TOOLCHAIN/powerpc-apple-macos/cmake/retroppc.toolchain.cmake \
  -DPT_PLATFORM=OT -DCLOG_DIR=$CLOG_DIR && make

# 68k Open Transport (build-68k-ot/) — for Performa 630
mkdir -p build-68k-ot && cd build-68k-ot && \
cmake .. -DCMAKE_TOOLCHAIN_FILE=$RETRO68_TOOLCHAIN/m68k-apple-macos/cmake/retro68.toolchain.cmake \
  -DPT_PLATFORM=OT -DCLOG_DIR=$CLOG_DIR && make

# PPC MacTCP (build-ppc-mactcp/) — for Performa 6200
mkdir -p build-ppc-mactcp && cd build-ppc-mactcp && \
cmake .. -DCMAKE_TOOLCHAIN_FILE=$RETRO68_TOOLCHAIN/powerpc-apple-macos/cmake/retroppc.toolchain.cmake \
  -DPT_PLATFORM=MACTCP -DCLOG_DIR=$CLOG_DIR && make

# Carbon (build-carbon/) — carbonised OT backend, RetroConsole GUI app.
# Runtime target is Classic Mac OS 8.6-9 (has OT + CarbonLib), NOT OS X:
# Open Transport is absent from every OS X version (CarbonLib is present but
# there's no OT CFM lib), so a Carbon-OT app dies with cfragNoLibraryErr on
# OS X — verified on the G3 (10.3.9) and G5 (10.5). On OS X PPC use the native
# fat POSIX build above (BSD sockets). No 8.6-9 machine is in the fleet, so
# this target currently builds-clean but has no local runtime.
mkdir -p build-carbon && cd build-carbon && \
cmake .. -DCMAKE_TOOLCHAIN_FILE=$RETRO68_TOOLCHAIN/powerpc-apple-macos/cmake/retrocarbon.toolchain.cmake \
  -DPT_PLATFORM=OT -DCLOG_DIR=$CLOG_DIR && make

# Fat Mac OS X (PPC + Intel, 10.4-10.7) -- NOT CMake. Reuses pt_posix.c on
# a vintage Intel Lion host (Xcode 3.2.6 / 10.4u SDK). Driven over ssh:
#   rsync repo + clog to the host, then:
CLOG_DIR=~/clog tools/build-macosx-fat.sh   # run on the OS X build host
# See tools/build-macosx-fat.md for the full workflow + known warnings.
```

## Architecture Notes

### Core-Logic Unit Tests (`tests/test_seam.c`)

The home for white-box unit tests of the platform-independent core. The
event-driven seam moved connection lifecycle, TCP framing/reassembly,
discovery v2 parsing, peer ranking, and timeout sweeps out of the backends
into core, so all of it is testable with a mock backend + synthetic events
— no sockets, no hardware. A PASS covers all three backends. Build with the
POSIX build (`cd build && make test_seam && ./test_seam`).

Conventions when adding tests here: include `pt_internal.h` for white-box
access; drive core entry points directly (`pt_messaging_process_tcp_data`,
`pt_discovery_receive`, `pt_handle_incoming_connection`, the `PT_Poll` drain
loop, etc.); set `ctx->current_time` by hand to test timeouts; and make each
test **fail on broken/pre-seam logic** (verify by mutation) so it catches
regressions rather than merely exercising code. Wire new tests into `main()`.

### Static Analysis

`CLOG_DIR=~/clog tools/static-analysis.sh` is the release gate for the POSIX
core + backend. It runs `tools/cppcheck.sh`, clang-tidy (bugprone/cert/
clang-analyzer/..., minus the known-noise checks listed in the script),
scan-build, `test_seam` under ASan+UBSan, the classic-backend tests and the
layering check; any finding fails it. Pass stage names (`layers cppcheck tidy
scan sanitize classic`) to run a subset. Needs LLVM's
clang-tidy/scan-build (`brew install llvm`; found at
`/opt/homebrew/opt/llvm/bin` automatically).

### TCP Keepalive

PeerTalk sends keepalive frames (type `PT_MSG_TYPE_KEEPALIVE` = 254) every `PT_KEEPALIVE_INTERVAL` (2 s) on an idle link, and drops a link with no incoming TCP data for `PT_TCP_TIMEOUT` (8 s). Apps that send only `PT_FAST` messages therefore keep their links, and a dead peer is noticed in about 8 s. An app must keep calling `PT_Poll` (also in menus and during loads longer than a few seconds).

- Zero-payload 4-byte TCP frame: `[0x00 0x00 0xFE 0x00]`
- `last_tcp_send` per peer tracks when TCP data was last sent; keepalive fires when idle
- Receiver silently consumes keepalive (no callback registered, `TCPRcv` updates `last_tcp_activity`)
- Type 254 is reserved — `PT_RegisterMessage` rejects it (like type 255/GOODBYE)

### Disconnect Semantics (QUIT vs ERROR)

`on_disconnected`'s reason reflects the *transport* event, and `PT_QUIT` requires a buffered **goodbye frame** (`PT_MSG_TYPE_GOODBYE` = 255) arriving before the close:

- **`PT_Disconnect` / `PT_DisconnectAll`** (mid-run) send a goodbye first → the partner buffers it → **`PT_QUIT`**.
- **`PT_Shutdown`** deliberately sends **no** goodbye (sends are queued and asynchronous, and shutdown does not wait: a goodbye to a dead peer would hold up quitting) and closes gracelessly on every backend (OT `OTSndDisconnect`/MacTCP `TCPAbort` → RST; POSIX `close()` → FIN). A peer still connected at our shutdown therefore sees **`PT_DISCONNECT_ERROR`**, *uniformly across all three platforms* — this is by design, not an OT wart.
- The **clean-quit signal at shutdown is the UDP leave broadcast** (`PT_DISCOVERY_FLAG_LEAVE`, v1.11.0), which fires the partner's **`on_peer_lost`**. On the partner, handling our RST marks its slot for us DISCONNECTED but leaves `in_use` set, so its leave handler still finds us whichever arrives first and `on_peer_lost` fires either way. The TCP side is not order-independent: if the leave beats the TCP close, the partner releases the connection itself (reason `ERROR`) and discards any TCP data it has not yet read, so it can lose in-flight messages and never sees `QUIT`. Documented behaviour, not a bug to redesign around. Apps that need "did the peer leave cleanly?" should watch `on_peer_lost`, not the `on_disconnected` reason. Hardware-confirmed on the OT Mac (test_chat, Mac quits mid-exchange): partner logs `ERROR`, both sides exit cleanly, `Integrity: ok`.

### Debug Broadcast Channel

PeerTalk provides a general-purpose UDP debug broadcast channel (no clog coupling — Principle VII). Apps wire clog or any other output into it if desired.

- `PT_EnableDebugBroadcast(ctx, 0)` — enables on default port `PT_DEBUG_PORT` (7356). Pass non-zero to override.
- `PT_DebugSend(ctx, msg, len)` — auto-prefixes `[name@ip] `, appends newline, broadcasts via UDP. No-op if disabled.
- `PT_DisableDebugBroadcast(ctx)` — tears down cleanly, idempotent.
- Uses a separate static buffer (not `udp_send_buf`) to avoid conflicts with `PT_Send` during callbacks.
- `PT_SetName()` rebuilds the debug prefix automatically if broadcast is active.
- Monitor with: `socat -u UDP-RECV:7356,reuseaddr -`

### Remote Test-Log Capture (no FTP)

The test harness (`tests/test_common.h`) mirrors every `TEST_LOG`/`TEST_WARN` line to the debug broadcast (each test app calls `test_remote_log_enable(ctx)` after `PT_Init`). So a full run log streams over UDP port 7356, tagged `[name@ip]` — the way to get logs off a machine with **no FTP** (the Mac SE), since a GUI APPL's stdout can't reach the LaunchAPPL out-file (see the Classic Mac test-apps gotcha).

Procedure (run the sink + a POSIX peer on the host, launch the Mac binary, then read the capture):

```bash
# 1. capture (truncates per run -> always a clean log)
timeout 55 socat -u UDP-RECV:7356,reuseaddr - > run.log &
# 2. a POSIX peer for the Mac to talk to (also broadcasts; interleaved, tagged by IP)
timeout 55 ./build/test_lifecycle --name POSIXHOST &
# 3. run on the Mac (MCP execute_binary), then:
grep '192.0.2.55' run.log    # SE's own lines; verdict line is "*** PASS ***"
```

Both sides' logs land in one file; filter by IP. Verified on the Mac SE (68k/MacTCP) and a PPC/OT Mac.

### Peer Ranking

`PT_GetPeerRank(ctx, peer)` returns the 0-based rank of a peer among all connected peers + self, sorted by IP address (lowest IP = rank 0). Pass `NULL` for `peer` to get the local machine's rank. Returns -1 on error. Uses internal `ip_addr` fields directly — no string parsing needed.

### MacTCP Poll Optimizations

- **Listener counter**: `g_mactcp.listener_count` tracks active listeners via increment/decrement instead of scanning every TCP stream at the end of each poll.
- **Pooled param blocks**: `g_mactcp.recv_pb` (TCPRcv) and `g_mactcp.bfr_ret_pb` (UDPBfrReturn) are pre-initialized at `mactcp_init()` with immutable fields (`ioCRefNum`, `csCode`, `ioCompletion`). Hot-path poll only sets per-call fields (`tcpStream`, `rcvBuff`, `rcvBuffLen`). Eliminates 4+ `memset()` calls per poll cycle.
- **Cached discovery packet**: `ctx->discovery_pkt[]` is pre-built by `pt_discovery_build_packet()` at init and on `PT_SetName()`. Broadcast sends the cached buffer directly — no `strlen()`, `memcpy()`, or stack allocation per broadcast.

## Code Style

- C89/C90: no `//` comments, no mixed declarations, no VLAs, no stdint.h in public header
- Zero malloc after PT_Init — all memory pre-allocated in single block
- ISR/ASR safety: set volatile flags only, process in main loop (see `.claude/rules/isr-safety.md`)
- Poll-based I/O on all platforms — no threads, no completion routines

## Known Platform Gotchas

**C89 + variadic macros**: clog uses variadic macros (C99). Do NOT use `-pedantic` — it warns at every call, and `-pedantic-errors` fails. Use `-Wall -Wextra` only.

**POSIX C89 code**: `vsnprintf` requires `#define _POSIX_C_SOURCE 200112L` before includes when compiling with `-std=c89`.

**Classic Mac test apps** (R11, R17, R18): Retro68/LaunchAPPL console apps have no Toolbox init. Use `Delay()` for sleep (no Toolbox needed). Use `TickCount()/60` for timing (safe at main loop time, NOT at interrupt time). No stdio on Classic Mac — use clog with `clog_set_file("PT_Log")`. Do NOT call WaitNextEvent without Toolbox init (bus error in `_PortToMap`). Do NOT do Toolbox init before Retro68 console init (kills printf window). **MaxApplZone()/MoreMasters()** MUST be called before ANY Memory Manager or File Manager call — in test_init_toolbox() before clog_set_file, AND in PT_Init() before NewPtrClear. **No malloc after PT_Init** on Classic Mac — test apps must use static buffers. **Use CLOG_INFO** for test progress. **stdout does NOT reach the LaunchAPPL out-file for our apps** (verified 2026-07-05): the out-file is populated only by MPW *tools* (ToolLauncher's `'dosc'` + `> "out"` redirect); GUI APPLs launched via `LaunchApplication` forward nothing, and RetroConsole's `_consolewrite` writes only to an on-screen window. So `execute_binary` returns "(no stdout — check PT_Log)" for our test apps. To get a full run log off a machine WITH NO FTP (the Mac SE), use the **UDP debug-broadcast log capture** — see the Remote Test-Log Capture section above.

**OT linker** (R12, R46): PPC builds link `OpenTransportAppPPC` + `OpenTransportLib` + `OpenTptInternetLib`. 68k OT builds link `OpenTransportApp` + `OpenTransport` + `OpenTptInet` + `ot_slm_stubs` (provides SLM dispatch symbols missing from Retro68 import libs). OT headers `#define` non-InContext names as InContext macros — add `#undef OTOpenEndpoint`, `#undef InitOpenTransport`, `#undef CloseOpenTransport` after OT includes.

**PPC toolchain**: File is `retroppc.toolchain.cmake`, NOT `retro68.toolchain.cmake`. `CMAKE_SYSTEM_NAME` is `RetroPPC` (not `Retro68`).

## Spec Artifacts

Design records, one folder per feature, `specs/001-peertalk-sdk/` to `specs/011-disconnect-poll-hardening/`. They
describe the design when each was written; the code and `ARCHITECTURE.md` are current. In 001, `research.md` holds the
platform decisions that this file cites as R1-R50.

<!-- MANUAL ADDITIONS START -->
<!-- MANUAL ADDITIONS END -->

## Compatibility and standing decisions

- Upgrade all nodes together across v1.14.0: keepalive went from 20 s to 2 s and a link silent for 8 s is dropped, so
  an older peer is timed out, and so is an app that stops calling `PT_Poll` for more than 8 s.
- `PT_OK` from a reliable send means the message is delivered or the peer is reported disconnected. The largest reliable
  message is bounded by the send queue (about 5.5 KB on a small Mac).
- One instance per network namespace: a second fails in `PT_Init` (ports 7353-7355 are taken).
- The Carbon build runs on Classic Mac OS 8.6-9 only. OS X uses the POSIX backend: Open Transport has no CFM library there.
- The platform seam stays a static vtable; non-lifecycle I/O calls shared core functions directly. Declined with reasons in
  `research.md` R50: accept and UDP as events, retiring `udp_listen`, a dynamic event-handler registry.

Release history is in the GitHub releases.
