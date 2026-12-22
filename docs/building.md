# Building PeerTalk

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
[tools/build-macosx-fat.md](../tools/build-macosx-fat.md):

```bash
CLOG_DIR=~/clog tools/build-macosx-fat.sh   # run on the OS X build host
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
