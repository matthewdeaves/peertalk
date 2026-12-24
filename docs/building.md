# Building PeerTalk

## Prerequisites

- CMake, make and a C compiler. That is all for Mac OS X and Linux.
- For classic Mac, [Retro68](https://github.com/autc04/Retro68) set up with
  **Apple's Universal Interfaces**. The free "multiversal" headers it can be
  built with have no `MacTCP.h` or `OpenTransport.h`. [`docker/Dockerfile`](https://github.com/matthewdeaves/peertalk/blob/main/docker/Dockerfile) gives
  you an image that has them. `$RETRO68_TOOLCHAIN` below is Retro68's
  `toolchain` folder; in that image it is `/Retro68-build/toolchain`.
- [clog](https://github.com/matthewdeaves/clog) is fetched automatically, or
  pass `-DCLOG_DIR=path` for a local checkout.

## Building

```bash
# Mac OS X or Linux, with the example program build/peertalk_chat.
# The cross builds below also make the classic example, peertalk_classic.
cmake -B build && cmake --build build

T=$RETRO68_TOOLCHAIN

# 68k, MacTCP
cmake -B build-68k -DPT_PLATFORM=MACTCP \
  -DCMAKE_TOOLCHAIN_FILE=$T/m68k-apple-macos/cmake/retro68.toolchain.cmake
# 68k, Open Transport
cmake -B build-68k-ot -DPT_PLATFORM=OT \
  -DCMAKE_TOOLCHAIN_FILE=$T/m68k-apple-macos/cmake/retro68.toolchain.cmake
# PPC, MacTCP or Open Transport (-DPT_PLATFORM=MACTCP or OT)
cmake -B build-ppc -DPT_PLATFORM=OT \
  -DCMAKE_TOOLCHAIN_FILE=$T/powerpc-apple-macos/cmake/retroppc.toolchain.cmake
# Carbon: Mac OS 8.6 to 9 with CarbonLib, Open Transport. Not Mac OS X,
# which has no Open Transport: build natively there.
cmake -B build-carbon -DPT_PLATFORM=OT \
  -DCMAKE_TOOLCHAIN_FILE=$T/powerpc-apple-macos/cmake/retrocarbon.toolchain.cmake

# then, for any of them
cmake --build build-68k
```

## Running it on a classic Mac

- **Memory.** Give your application a `SIZE` resource of its own. Retro68's
  default of 1 MB is too small once PeerTalk and the network drivers are in;
  the examples ask for 2.5 MB, and 1.5 MB at least
  ([`examples/classic/size.r`](../examples/classic/size.r), or
  [`size-carbon.r`](../examples/classic/size-carbon.r) for Carbon, passed to
  `add_application` with the sources).
- **Getting it there.** `add_application(name ...)` makes `name.bin`
  (MacBinary) and `name.dsk` (a disk image). A Mac application has a resource
  fork, which an ordinary file copy loses, so move the `.bin`, which holds
  both forks. Fetch it over FTP in binary mode (the Mac program Fetch unpacks
  it as it arrives), or get it across any other way that keeps the bytes and
  drop it on StuffIt Expander. Emulators can mount the `.dsk`.

### Fat Mac OS X binary (PPC + Intel, 10.4–10.7)

The POSIX backend also builds as a single universal Mach-O that runs on any
Mac OS X 10.4–10.7 machine, PowerPC or Intel. It needs a vintage build host
(Intel Lion with Xcode 3.2.6 / the 10.4u SDK), not CMake — see
[tools/build-macosx-fat.md](https://github.com/matthewdeaves/peertalk/blob/main/tools/build-macosx-fat.md). CI cannot build it:
there is no hosted machine with that compiler.

```bash
CLOG_DIR=~/clog tools/build-macosx-fat.sh   # run on the OS X build host
```

## Project Structure

```
include/peertalk.h          # Single public header (C89)
src/core/                   # Platform-independent core
src/platform/posix/         # BSD sockets + select()
src/platform/mactcp/        # MacTCP async parameter blocks
src/platform/opentransport/ # OT endpoints + notifiers
examples/chat.c             # a complete program (Mac OS X and Linux)
examples/classic/           # a complete classic Mac application
tests/                      # test apps + test_seam core-logic unit tests
```
