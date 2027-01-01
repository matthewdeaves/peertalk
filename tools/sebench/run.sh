#!/bin/sh
# What an empty PT_Poll costs on an emulated Mac SE at its own speed, and how
# long the calls that open and close hold it. Fails when a poll costs more than
# LIMIT_US (900; a real SE is about 1.45 times slower) or a call a game makes
# while it runs holds longer than HOLD_MS (60). PT_Init and PT_Shutdown are
# held to HOLD_INIT_MS (1400): PT_Init happens once, before a game.
#   SE_ROM=... SE_SYSTEM=... CLOG_DIR=... tools/sebench/run.sh [OUT]
# SE_ROM, SE_SYSTEM: a Mac SE ROM and a system disk, which are Apple's and are
# not here (the disk is copied, not touched). BUILD_IMAGE: Retro68
# (docker/Dockerfile's image unless set). MAC_IMAGE: a Docker image of yours
# with maxivmac and hfsutils. A profile of the run: give maxivmac's commands in
# OUT/extra.dbg.
set -eu
tree=$(cd "$(dirname "$0")/../.." && pwd)
image=${BUILD_IMAGE:-$(sed -n 's/^FROM //p' "$tree/docker/Dockerfile")}
mac=${MAC_IMAGE:?set MAC_IMAGE to a Docker image with maxivmac and hfsutils}
rom=${SE_ROM:?a Mac SE ROM}
system=${SE_SYSTEM:?a system disk}
clog=$(cd "${CLOG_DIR:?the clog sources}" && pwd)
out=${1:-$tree/out/sebench}
limit=${LIMIT_US:-900}
mkdir -p "$out"
out=$(cd "$out" && pwd)

# shellcheck disable=SC2016 # $M is the container's, not this shell's
docker run --rm --network none --cpus 2 --cpu-shares 64 --user "$(id -u):$(id -g)" \
    -e HOME=/tmp -v "$tree:/peertalk:ro" -v "$clog:/clog:ro" -v "$out:/out" \
    --entrypoint sh "$image" -euc '
        M=/Retro68-build/toolchain/m68k-apple-macos/cmake/retro68.toolchain.cmake
        { cmake -S /peertalk/tools/sebench -B /tmp/b -DCMAKE_TOOLCHAIN_FILE=$M \
              -DPT_PLATFORM=MACTCP -DCLOG_DIR=/clog -DCMAKE_BUILD_TYPE=Release \
              -DCLOG_STRIP=ON && cmake --build /tmp/b -j2; } >/out/build.log 2>&1 ||
            { tail /out/build.log; exit 1; }
        cp /tmp/b/sebench.bin /tmp/b/sebench.code.bin.gdb /out/'

rm -f "$out/report.txt"
docker run --rm --network none --cpus 1 --cpu-shares 64 --user "$(id -u):$(id -g)" \
    -e HOME=/tmp -v "$(realpath "$rom"):/rom:ro" -v "$(realpath "$system"):/system:ro" \
    -v "$out:/out" -w /out --entrypoint sh "$mac" -euc '
        cp /system /tmp/system.hfs
        truncate -s 4M /tmp/bench.hfs
        hformat -l Bench /tmp/bench.hfs >/dev/null
        hmount /tmp/bench.hfs >/dev/null
        hcopy -m sebench.bin ":PT Bench"
        humount
        {
            echo "wait for 40s"
            # open the disk, then the program
            for p in "471 105" "109 108"; do
                printf "click %s hold 80ms\nwait for 100ms\nclick %s hold 80ms\nwait for 6s\n" "$p" "$p"
            done
            if [ -f extra.dbg ]; then cat extra.dbg; fi
            echo "wait for 40s"
            echo "screenshot \"/out/end.png\""
            echo "exit 0"
        } >bench.dbg
        maxivmac --headless --silent --model=MacSE --rom=/rom --ram=4M --speed=0 --eth=none \
            --dbg-script=bench.dbg /tmp/system.hfs /tmp/bench.hfs >emulator.log 2>&1
        hmount /tmp/bench.hfs >/dev/null
        hcopy -t ":PeerTalk Bench Report" report.txt
        humount'

tr '\r' '\n' <"$out/report.txt" | tee "$out/report"
worst=$(sed -n 's/.*: \([0-9]*\) us a poll/\1/p' "$out/report" | sort -n | tail -1)
if [ -z "$worst" ] || [ "$worst" -gt "$limit" ]; then
    echo "sebench: FAILED, over $limit us a poll" >&2
    exit 1
fi
# over NAME_PATTERN MS: a call of that name held longer
over() {
    sed -n "s/^\($1\) held \([0-9]*\) ms\$/\2 \1/p" "$out/report" |
        awk -v most="$2" '$1 > most { print "sebench: FAILED, " $2 " holds " $1 " ms"; bad = 1 }
                          END { exit bad || !NR }'
}
over 'PT_St[a-zA-Z]*' "${HOLD_MS:-60}"
over 'PT_Init\|PT_Shutdown' "${HOLD_INIT_MS:-1400}"
echo "sebench: ok, under $limit us a poll, no call over its limit"
