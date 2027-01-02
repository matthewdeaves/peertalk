# Building PeerTalk

## Prerequisites

- CMake 3.14 or later, make, git and a C compiler. That is all for Mac OS X and Linux.
- For classic Mac, Retro68 with **Apple's Universal Interfaces**: see below.
- [clog](https://github.com/matthewdeaves/clog) is fetched automatically, or
  pass `-DCLOG_DIR=path` for a local checkout.

## Retro68 and Apple's interfaces

Retro68 comes with free "multiversal" headers. They have no `MacTCP.h` or
`OpenTransport.h`, so PeerTalk does not build with them. You need Apple's
Universal Interfaces (3.4 is the most tested; any 3.x should do). Apple put them
in MPW, the Macintosh Programmer's Workshop: the file is the MPW 3.5 Golden
Master, `MPW-GM.img.bin`. You have to find a copy yourself, and you may not
pass it on.

Then take one of two ways.

**Build Retro68 yourself.** Follow [its own
instructions](https://github.com/autc04/Retro68#readme): clone it with
`--recursive`, put the interfaces in its `InterfacesAndLibraries` folder, and
run `build-toolchain.bash` from an empty folder beside it. `$RETRO68_TOOLCHAIN`
below is the `toolchain` folder it makes there.

**Or use its public Docker image,** `ghcr.io/autc04/retro68`. It starts with the
multiversal headers; give it your MPW file to get Apple's. Every classic target
of PeerTalk builds in it then. `$RETRO68_TOOLCHAIN` is `/Retro68-build/toolchain`.

```bash
docker run -it --rm -v "$PWD:/root" \
  -v /path/to/MPW-GM.img.bin:/mpw/MPW-GM.img.bin:ro \
  -e INTERFACES=universal -e INTERFACESFILE=/mpw/MPW-GM.img.bin \
  ghcr.io/autc04/retro68
```

## Building

```bash
# Mac OS X or Linux, with the example program build/peertalk_chat.
# The cross builds below also make the classic example, peertalk_classic.
# A program of yours links peertalk and clog: CMake brings the Open Transport
# libraries with them.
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

With no `CMAKE_BUILD_TYPE` and no `CFLAGS`, PeerTalk is compiled with `-O2`;
without optimising, a 68000 takes nearly twice as long. As part of your own
project it takes the build type and the flags you have set before you add it, and
`-O2` if those say nothing of optimising.

## Running it on a classic Mac

- **Your own 68000 code** must not be built with `-ffold-mem-offsets`, which
  `-O2` turns on from GCC 14: GCC 16.1 loses the offsets of some stores with it.
  Linking the `peertalk` target gives your program's files
  `-fno-fold-mem-offsets`, where the compiler takes it. A library of yours that
  does not link it needs the option itself.
- **Memory.** Give your application a `SIZE` resource of its own. Retro68's
  default of 1 MB is too small once PeerTalk and the network drivers are in;
  the examples ask for 2.5 MB, and 1.5 MB at least
  ([`examples/classic/size.r`](../examples/classic/size.r), or
  [`size-carbon.r`](../examples/classic/size-carbon.r) for Carbon, passed to
  `add_application` with the sources). `PT_Init`
  calls `MaxApplZone` itself, so that the memory you asked for is there; call
  it yourself first only if you take much before `PT_Init`.
- **QuickDraw.** On a classic Mac (not Carbon) call `InitGraf(&qd.thePort)`
  before `PT_Init`, as any program with a window does: PeerTalk gives the
  system time while it quits, and without it a 68000 can bomb there. A
  `CONSOLE` program has done it once it has printed something.
- **The build file.** [`examples/hello/CMakeLists.txt`](../examples/hello/CMakeLists.txt)
  is complete and small. It shows the three things that catch people out:
  `project(name C CXX)`, because a `CONSOLE` program (one whose `printf` opens a
  window) links C++; `target_link_libraries` without `PRIVATE`, the form
  `add_application` has then used already; and the `SIZE` resource.
- **Getting it there.** `add_application(name ...)` makes `name.bin`
  (MacBinary) and `name.dsk` (a disk image). A Mac application has a resource
  fork, which an ordinary file copy loses, so move the `.bin`, which holds
  both forks. Fetch it over FTP in binary mode (the Mac program Fetch unpacks
  it as it arrives), or get it across any other way that keeps the bytes and
  drop it on StuffIt Expander. Emulators can mount the `.dsk`.

### All classic targets at once

```bash
RETRO68_TOOLCHAIN=/path/to/toolchain tools/build-classic.sh [OUTDIR]
```

### A release

`tools/release.sh TAG` makes every file of a release from the tag: the Linux
and classic Mac libraries, the source, the notes and the checksums. It needs
git, Docker and two images of your own, named at the top of the script. It runs
the Linux tests on the way, and publishes nothing.

### Fat Mac OS X binary (PPC + Intel, 10.4–10.7)

The POSIX backend also builds as a single universal Mach-O that runs on any
Mac OS X 10.4–10.7 machine, PowerPC or Intel. It needs a vintage build host
(Intel Lion with Xcode 3.2.6 / the 10.4u SDK), not CMake — see
[tools/build-macosx-fat.md](https://github.com/matthewdeaves/peertalk/blob/main/tools/build-macosx-fat.md).

```bash
CLOG_DIR=~/clog tools/build-macosx-fat.sh   # run on the OS X build host
```
