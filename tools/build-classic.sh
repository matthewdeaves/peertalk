#!/usr/bin/env bash
#
# Every classic Mac build, with Retro68: both 68k and both PowerPC networking
# stacks, Carbon, and the empty-poll bench.  Each also builds the test apps
# and the classic example.  Fat Mac OS X needs a vintage Mac instead
# (build-macosx-fat.md).
#
# Usage:  RETRO68_TOOLCHAIN=.../toolchain tools/build-classic.sh [OUTDIR]
# Env:    CLOG_DIR  a clog checkout, instead of fetching it
set -euo pipefail

repo=$(cd "$(dirname "$0")/.." && pwd)
out=${1:-$repo/build-classic}
t=${RETRO68_TOOLCHAIN:?set it to the toolchain folder of Retro68}

one() { # name, source, toolchain file, platform
    cmake -S "$2" -B "$out/$1" -DPT_PLATFORM="$4" \
        -DCMAKE_TOOLCHAIN_FILE="$t/$3.toolchain.cmake" \
        ${CLOG_DIR:+"-DCLOG_DIR=$CLOG_DIR"}
    cmake --build "$out/$1" -j2
}

m68k=m68k-apple-macos/cmake/retro68
ppc=powerpc-apple-macos/cmake/retroppc

one 68k-mactcp "$repo" $m68k MACTCP
one 68k-ot "$repo" $m68k OT
one ppc-mactcp "$repo" $ppc MACTCP
one ppc-ot "$repo" $ppc OT
one carbon "$repo" powerpc-apple-macos/cmake/retrocarbon OT
# the example a newcomer starts from, with its own build file
one 68k-hello "$repo/examples/hello" $m68k MACTCP
one ppc-hello "$repo/examples/hello" $ppc OT
one carbon-hello "$repo/examples/hello" powerpc-apple-macos/cmake/retrocarbon OT
# running it takes a Mac SE ROM (sebench/run.sh)
one sebench "$repo/tools/sebench" $m68k MACTCP
