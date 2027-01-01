# Testing PeerTalk

## Test Apps

| App | Pattern | What it tests |
|-----|---------|---------------|
| test_lifecycle | Connection | Discovery, connect, disconnect, reconnect, StopDiscovery, SetName, PeerLost |
| test_reliable | Turns (TCP) | Ordered reliable message exchange, chunking/reassembly |
| test_fast | Action (UDP) | High-frequency positional updates at 60 Hz |
| test_chat | Chat (TCP) | Variable-length bidirectional messages |
| test_multi | Multi-peer | N-way discovery, connect all, broadcast to all, verify receipt |
| test_mesh | Mesh stability | Lower address connects; heartbeats flag a link that carries nothing; reconnects after a drop |
| test_init_only | Init/shutdown | Memory allocation, error path validation |
| test_seam | Core logic (white-box) | Event-seam transitions, framing/reassembly, discovery v2 parse, ranking, timeout sweeps, send-error paths, POSIX close and accept over loopback |
| test_posix | POSIX backend (white-box) | One system call at a time: failures, full buffers, signals, interface lists |
| test_server | `peertalk_server.h` (Linux) | Several programs on one interface over the loopback: who hears what, muting, calls a second, the interface made anew |
| test_soak | Simulated time | Eight peers for hours on a pretend network: loss, delay, doubled and late datagrams, leavers, silent peers, the clock wrapping |
| test_fuzz | Bytes from outside | Announcements, datagrams and TCP frames, damaged and cut anywhere |
| net_node | LAN mesh | One node of `tools/mesh-test.sh`: ordered delivery, kill/restart, silent peer |

### Core-logic unit tests (no hardware)

`tests/test_seam.c` tests the platform-independent core with a mock backend and
made-up events, and the POSIX backend over
loopback sockets on ports the system picks, so it runs beside a real PeerTalk. Build and run it with the POSIX build:

```bash
cd build && make test_seam && ./test_seam
```

The MacTCP and Open Transport backends run on the build host too, against
fake transports (on Linux, part of `ctest`: `ctest --test-dir build -R classic_`). The stand-in headers in
`tests/classic/stubs/` are not Apple's, so a real cross build is still needed.

Check a new test by breaking the code it covers and seeing it fail.

`ctest` also holds the documents to the program (`tests/docs.cmake`): links and
anchors, the log lines the troubleshooting guide quotes, the status names, and
a list of figures. A figure worth quoting belongs on that list.

### Soak and fuzz

`tests/sim` runs the core over a network made of memory, in simulated time, so
hours take seconds. `ctest` runs both briefly. Run them with the address
and undefined-behaviour sanitizers too (`-DPT_SANITIZE=ON`). For longer runs:

```bash
./build/test_soak 240 7             # simulated minutes, seed
./build/test_fuzz -n 100000         # made-up cases
CC=clang cmake -S . -B fuzz -DPT_FUZZ=ON && cmake --build fuzz --target test_fuzz
./fuzz/test_fuzz tests/sim/corpus   # libFuzzer; make the directory first
```

A case that breaks something goes into `tests/sim/corpus/`; `ctest` then runs
it every time.

### Mutation testing

```bash
cmake --build build --target mutants   # needs Mull and clang; 45 minutes
```

It changes the core and the three backends one operator at a time and fails
if fewer than 80 % of the changes make a test fail. Every change that
survives in the core carries a `mull-ignore` comment with its reason, or has
a test. The backends keep survivors of these kinds, where no test could tell
the two apart or a stand-in would only repeat the code: a descriptor compared
with 0 as `<` or `<=` (0 is never one of ours), whether a `close` or a socket
option call is made, initial values the system overwrites, one slot more in a
loop over slots that are all free, a time limit off by a tick or only handed
to the driver, a `free` or `freeifaddrs` (a leak is the sanitizers' to find),
and calls the POSIX test replaces with a stand-in, which the mutation tool
cannot see into.
The server keeps some of its own: "no descriptor" written as another
negative number, what a socket call does not look at (an `errno` kept across
`close`, the length of a name or an address), a second or third socket
numbered 0, a round of more calls than the listener can queue, and which of
two callers silent equally long is forgotten.

### What PeerTalk's code costs on a 68000

The two tables in [details.md](details.md#what-peertalks-own-code-costs-on-a-68000)
are counted on a simulated 68000 (the manual's cycle counts, no wait states):
the core compiled with Retro68 and `-O2`, logging compiled out, over a platform
that does nothing. A Mac SE's screen steals up to a quarter more. To count
again after a change (it fails when a figure or the code's size passes its
limit, and rewrites the tables):

```sh
BUILD_IMAGE=... CLOG_DIR=/path/to/clog SIM68K_DIR=/path/to/gamekit/tools/sim68k \
  tools/cost68k/run.sh
```

`BUILD_IMAGE` is a Docker image of yours with Retro68. The simulator is in
[GameKit](https://github.com/matthewdeaves/gamekit/tree/main/tools/sim68k).

On the wire a 32-byte message is a 35-byte datagram or 36 bytes of the stream.
A keep-alive is 10 bytes each way (6 of them say the sender is 2.0, and an
older peer skips them). The first on a link, from the one who dialled, is
36 bytes and holds his name; the one called answers it at once. A keep-alive
goes every 2 s on a link with nothing else to send, and every 5 s while fast
messages go to a 2.0 peer: seven links of a game that sends fast messages all
the time cost 1.4 keep-alives a second each way. Each machine also sends one
announcement every 2 s.

### What a poll costs on a Mac SE

```bash
SE_ROM=... SE_SYSTEM=... CLOG_DIR=... MAC_IMAGE=... tools/sebench/run.sh
```

`MAC_IMAGE` is a Docker image of yours with maxivmac and hfsutils. The script
builds a 68k program that times an empty `PT_Poll` and the calls that open and
close PeerTalk, runs it on an emulated Mac SE and fails when a poll takes
more than 900 us, starting or stopping discovery more than 60 ms, or `PT_Init`
or `PT_Shutdown` more than 1.4 s. Measured on the emulated SE: an empty poll
0.69 ms with nobody there and 0.8 ms with discovery on (about 1.1 ms on a real
one), `PT_Init` 1.1 s (MacTCP's own loading, 0.25 s more, comes before it for
the first program to use it), `PT_StartDiscovery` 33 ms, `PT_Shutdown` 0.18 s.
The ROM and the system disk are Apple's and
are not in this repository.

## Several peers on one Linux host

PeerTalk needs ports 7353-7355 to itself, so run one instance per network
namespace: one container per peer on the same docker bridge network. Discovery
broadcasts reach every container on the bridge. A second instance in the same
namespace gets `PT_ERR_PORT_TAKEN` (see [troubleshooting](troubleshooting.md)). `tools/mesh-test.sh` (three peers, one killed
and restarted, one frozen) is a working example. It needs Docker and runs for
over a minute, so run it before a release.

It and `tools/two-peer-test.sh` need a local image with a compiler and CMake.
Make one from a pinned public base:

```bash
docker build -t pt-dev - <<'END'
FROM ubuntu:24.04@sha256:562111b88caa79c71391c0c4d3c2114a7d5c35915c20561fd893cb1e07929e6b
RUN apt-get update && apt-get install -y build-essential cmake
END
CLOG_DIR=/path/to/clog tools/mesh-test.sh pt-dev
```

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
still pull the clog file ("<appname> Log") directly.

## Hardware Verification

1.14.1 has carried whole network games between a real Mac SE (MacTCP), Performa
6200 (PPC MacTCP) and Power Macintosh 6400 (Open Transport), all three in one
match with the same result on each. The Open Transport build for 68k and a
failed Open Transport accept have only been tested against the fake transport.
The Carbon build has never run on a real Mac; its example has run on emulated
Mac OS 9.2.2.

2.0.0 has run its own tests on the same three Macs, but no whole game yet:

- `test_mesh` passed on all three at once. While all were connecting, the 6400
  met one refused connection and had that link half a second later.
- The SE heard 30 of 30 quits of the 6400 and 30 of 30 of the 6200 as "left".
- A program disconnected, shut down and quit; another was started 7 to 9 seconds
  later and had its port, 3 of 3 times on the 6400 and once on the 6200. With
  1.14.1 that failed on the 6400.
- One program shut PeerTalk down and started it again. That worked on the 6400
  3 of 3 times at once and 3 of 3 after a second, and on the 6200 3 of 3 after
  a second. Each time it waited for a link, the link came back.

### Mac OS X on real Macs

The Mac OS X builds passed `test_lifecycle` against a Linux peer on four Macs,
both sides connecting and disconnecting twice. Which version that was is not
known: it was not written down. The note is of 5 July 2026, between 1.11.2 and
1.12.0.

| Mac | OS / CPU | Build | Result |
|-----|----------|-------|--------|
| Intel Mac mini | 10.7.5 / i386 | fat (min 10.4) | PASS |
| iMac G5 | 10.5.8 / ppc970 | fat ppc slice | PASS |
| Power Mac G4 | 10.4.11 / ppc7450 | fat ppc slice | PASS |
| Power Mac G3 | 10.3.9 / ppc750 | **ppc-only, 10.3.9** | PASS |

### Emulated

Emulated Macs with 2.0, each talking to a Linux peer:

- **Mac SE** (System 6.0.8, MacTCP): test_lifecycle PASS. The example program,
  forced out with an `ExitToShell` trap written into its event loop with the
  emulator's debugger, was reported as `PT_QUIT` by the other side; started
  again, it connected again.
- **Power Macintosh** (Mac OS 9.2.2, Open Transport): test_lifecycle PASS.
- **Both and Linux at once**: each Mac found the two others, and quitting on the
  Macs was reported as `PT_QUIT`.

With 1.14, a killed peer was noticed within 5 s (Mac SE) and 6 s (Mac OS 9.2.2),
and a cut link within 8 s and 9 s, with a reconnection after both.

Emulators say nothing about speed on the real machines.

Not measured: the time from `PT_Send` on one Mac SE to the callback on
another.
