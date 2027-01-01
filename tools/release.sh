#!/usr/bin/env bash
#
# Build the files of a release from its tag: the POSIX library, the SDK source
# and the release notes.  Nothing is published.
#
# Usage:  tools/release.sh TAG [OUTDIR]       (OUTDIR: release-TAG)
# Env:    CLOG_DIR  a clog checkout, instead of fetching it
#
# Needs Linux, git, CMake, make and a C compiler.  The library is for the
# machine that builds it.  Afterwards:
#   gh release create TAG OUTDIR/*.tar.gz --notes-file OUTDIR/notes.md
set -euo pipefail

tag=${1:?usage: tools/release.sh TAG [OUTDIR]}
repo=$(cd "$(dirname "$0")/.." && pwd)
mkdir -p "${2:-release-$tag}"
out=$(cd "${2:-release-$tag}" && pwd)
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT

# only what the tag holds, whatever the checkout has in it now
mkdir "$work/src" "$work/pkg" "$work/pkg/include" "$work/pkg/lib" "$work/sdk"
git -C "$repo" archive "refs/tags/$tag" | tar x -C "$work/src"

build() { # source, build directory
    cmake -S "$1" -B "$2" ${CLOG_DIR:+"-DCLOG_DIR=$CLOG_DIR"}
    cmake --build "$2" -j2
}

build "$work/src" "$work/build"
ctest --test-dir "$work/build" --output-on-failure

cd "$work/src"
arch=$(uname -m)
cp include/peertalk.h "$work/pkg/include/"
cp "$work/build/libpeertalk.a" "$work/pkg/lib/"
find "$work/build" -name libclog.a -exec cp {} "$work/pkg/lib/" \;
cp -r README.md LICENSE docs examples ARCHITECTURE.md "$work/pkg/"
tar czf "$out/libpeertalk-posix-linux-$arch.tar.gz" -C "$work/pkg" \
    include lib README.md LICENSE docs examples ARCHITECTURE.md

tar czf "$out/peertalk-sdk-source.tar.gz" include/peertalk.h \
    include/peertalk_server.h src/core/ src/platform/ CMakeLists.txt \
    README.md docs/ examples/ ARCHITECTURE.md LICENSE

# the source package must build on its own
tar xzf "$out/peertalk-sdk-source.tar.gz" -C "$work/sdk"
build "$work/sdk" "$work/sdk-build"
cmake --build "$work/sdk-build" --target peertalk_server

previous=$(git -C "$repo" describe --tags --abbrev=0 "$tag^" 2>/dev/null || true)
{
    sed -n '/^## Upgrading to /,$p' docs/details.md
    cat <<NOTES

## What's in this release

**Pre-built POSIX library** (\`libpeertalk-posix-linux-$arch.tar.gz\`):
- \`lib/libpeertalk.a\`: static library for Linux $arch
- \`lib/libclog.a\`: the logging library it links against
- \`include/peertalk.h\`: public header

**SDK source** (\`peertalk-sdk-source.tar.gz\`):
- Everything needed for \`add_subdirectory()\` or FetchContent in CMake
- Build for any platform: POSIX, 68k MacTCP, PPC MacTCP, PPC OT

## Changes since last release

NOTES
    if [ -n "$previous" ]; then
        git -C "$repo" log --oneline -n 50 "$previous..$tag^"
    else
        git -C "$repo" log --oneline -n 20 "$tag^"
    fi
} > "$out/notes.md"

echo "release files for $tag in $out"
