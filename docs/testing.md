# Testing PeerTalk

## Test Apps

| App | Pattern | What it tests |
|-----|---------|---------------|
| test_lifecycle | Connection | Discovery, connect, disconnect, reconnect, StopDiscovery, SetName, PeerLost |
| test_reliable | Turns (TCP) | Ordered reliable message exchange, chunking/reassembly |
| test_fast | Action (UDP) | High-frequency positional updates at 60 Hz |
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
namespace gets `PT_ERR_INIT` (see [troubleshooting](troubleshooting.md)). `tools/mesh-test.sh` (three peers, one killed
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
