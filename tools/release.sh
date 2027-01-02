#!/usr/bin/env bash
#
# Make every file of a release from its tag, in containers with no network:
# the Linux library and the SDK source, the classic Mac libraries, the release
# notes and the checksums.  Nothing is published, and nothing else builds what
# is released.
#
# Usage:  tools/release.sh TAG [OUTDIR]       (OUTDIR: release-TAG)
# Env:    LINUX_IMAGE    a Docker image with git, CMake, make and gcc
#         RETRO68_IMAGE  a Docker image with Retro68 and Apple's Universal
#                        Interfaces, in /Retro68-build/toolchain
#         CLOG_DIR       a clog git checkout that has the tag PeerTalk pins
#
# Needs git and Docker.  Upload the files yourself:
#   gh release create TAG OUTDIR/*.tar.gz OUTDIR/SHA256SUMS \
#       --notes-file OUTDIR/notes.md
set -euo pipefail

tag=${1:?usage: tools/release.sh TAG [OUTDIR]}
: "${LINUX_IMAGE:?}" "${RETRO68_IMAGE:?}" "${CLOG_DIR:?}"
repo=$(cd "$(dirname "$0")/.." && pwd)
mkdir -p "${2:-release-$tag}"
out=$(cd "${2:-release-$tag}" && pwd)
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT

# clean clones: only what the tags hold
git clone -q --depth 1 --branch "$tag" "file://$repo" "$work/src"
pin=$(sed -n 's/^ *GIT_TAG *\(v[0-9.]*\)$/\1/p' "$work/src/CMakeLists.txt")
git clone -q --depth 1 --branch "$pin" \
    "file://$(cd "$CLOG_DIR" && pwd)" "$work/clog"

inside() { # image; the commands come on stdin
    docker run --rm -i --network none --user "$(id -u):$(id -g)" -e HOME=/tmp \
        -v "$work/src:/src:ro" -v "$work/clog:/clog:ro" -v "$out:/out" \
        --entrypoint bash "$1" -euo pipefail -s
}

inside "$LINUX_IMAGE" <<'LINUX'
cd /src
cmake -S /src -B /tmp/build -DCLOG_DIR=/clog
cmake --build /tmp/build -j2
ctest --test-dir /tmp/build --output-on-failure
# the library the tests were linked with, not a second build
arch=$(uname -m)
mkdir -p /tmp/pkg/include /tmp/pkg/lib
cp include/peertalk.h /clog/include/clog.h /tmp/pkg/include/
cp /tmp/build/libpeertalk.a /tmp/build/clog/libclog.a /tmp/pkg/lib/
cp -r README.md LICENSE docs examples ARCHITECTURE.md /tmp/pkg/
tar czf "/out/libpeertalk-posix-linux-$arch.tar.gz" -C /tmp/pkg \
    include lib README.md LICENSE docs examples ARCHITECTURE.md

# the package must be enough for the example, with nothing beside it
gcc -I/tmp/pkg/include -o /tmp/chat /tmp/pkg/examples/chat.c \
    -L/tmp/pkg/lib -lpeertalk -lclog

tar czf /out/peertalk-sdk-source.tar.gz include/peertalk.h \
    include/peertalk_server.h src/core/ src/platform/ CMakeLists.txt \
    README.md docs/ examples/ ARCHITECTURE.md LICENSE
# the source package must build on its own
mkdir /tmp/sdk && tar xzf /out/peertalk-sdk-source.tar.gz -C /tmp/sdk
cmake -S /tmp/sdk -B /tmp/sdk-build -DCLOG_DIR=/clog
cmake --build /tmp/sdk-build -j2
cmake --build /tmp/sdk-build --target peertalk_server
LINUX

# Libraries only: no program for a 68000 is released.
inside "$RETRO68_IMAGE" <<'CLASSIC'
CLOG_DIR=/clog RETRO68_TOOLCHAIN=/Retro68-build/toolchain \
    /src/tools/build-classic.sh /tmp/classic
mkdir -p /tmp/pkg/include
cp /src/include/peertalk.h /clog/include/clog.h /tmp/pkg/include/
cp /src/LICENSE /tmp/pkg/
for name in 68k-mactcp 68k-ot ppc-mactcp ppc-ot carbon; do
    mkdir "/tmp/pkg/$name"
    cp "/tmp/classic/$name/libpeertalk.a" "/tmp/classic/$name/clog/libclog.a" \
        "/tmp/pkg/$name/"
done
# 68k Open Transport programs need these too.
cp /tmp/classic/68k-ot/libot_slm_stubs.a /tmp/pkg/68k-ot/
tar czf /out/libpeertalk-classic-mac.tar.gz -C /tmp/pkg .
CLASSIC

previous=$(git -C "$repo" describe --tags --abbrev=0 "$tag^" 2>/dev/null || true)
{
    sed -n '/^## Upgrading to /,$p' "$work/src/docs/details.md"
    cat <<NOTES

## What's in this release

- \`libpeertalk-posix-linux-*.tar.gz\`: the static libraries for Linux
  (PeerTalk and clog, which it logs through) and the headers
- \`libpeertalk-classic-mac.tar.gz\`: the same for classic Macs: 68k and
  PowerPC, MacTCP and Open Transport, and Carbon
  (for 68k Open Transport, link \`libot_slm_stubs.a\` after Apple's libraries)
- \`peertalk-sdk-source.tar.gz\`: everything needed for \`add_subdirectory()\`
  or FetchContent in CMake

## Changes since last release

NOTES
    if [ -n "$previous" ]; then
        git -C "$repo" log --oneline --first-parent -n 50 "$previous..$tag"
    else
        git -C "$repo" log --oneline --first-parent -n 20 "$tag"
    fi
} > "$out/notes.md"

{
    echo "# PeerTalk $tag, commit $(git -C "$work/src" rev-parse HEAD), clog $pin"
    for image in "$LINUX_IMAGE" "$RETRO68_IMAGE"; do
        echo "# built in $(docker image inspect --format '{{.Id}}' "$image")"
    done
    cd "$out" && sha256sum ./*.tar.gz
} > "$out/SHA256SUMS"

echo "release files for $tag in $out"
