#!/bin/sh
# The figures of PeerTalk's own code on a 68000 (cost.c) and the size of that
# code, and writes the table of them in docs/details.md. Fails when one is
# over its limit. MacTCP's share is in none of them.
#   CLOG_DIR=... SIM68K_DIR=<gamekit>/tools/sim68k tools/cost68k/run.sh
# BUILD_IMAGE: Retro68. TEXT_LIMIT: bytes of the core's code (16500).
set -eu
tree=$(cd "$(dirname "$0")/../.." && pwd)
clog=$(cd "${CLOG_DIR:?the clog sources}" && pwd)
sim=$(cd "${SIM68K_DIR:?GameKit\'s tools/sim68k}" && pwd)

# shellcheck disable=SC2016 # $M and $total are the container's
report=$(docker run --rm --network none --cpus 2 --cpu-shares 64 --user "$(id -u):$(id -g)" \
    -e HOME=/tmp -e TEXT_LIMIT="${TEXT_LIMIT:-16500}" -v "$tree:/peertalk:ro" \
    -v "$clog:/clog:ro" -v "$sim:/sim:ro" \
    --entrypoint sh "${BUILD_IMAGE:-home-server/retro68:1}" -euc '
        T=/Retro68-build/toolchain
        M=$T/m68k-apple-macos/cmake/retro68.toolchain.cmake
        { cmake -S /peertalk/tools/cost68k -B /tmp/b -DCMAKE_TOOLCHAIN_FILE=$M \
              -DCLOG_DIR=/clog -DSIM68K_DIR=/sim &&
          cmake --build /tmp/b --target cost -j2; } >/tmp/log 2>&1 ||
            { tail -30 /tmp/log; exit 1; }
        sed -n "/^row|/,\$p" /tmp/log | grep -v "Built target" >/tmp/report
        cd /tmp
        total=$($T/bin/m68k-apple-macos-size $(find /tmp/b -name "pt_*.obj") |
            awk "NR > 1 { t += \$1 } END { print t }")
        if [ "$total" -gt "$TEXT_LIMIT" ]; then word=OVER; else word=limit; fi
        echo "bytes of the core code: $total  $word $TEXT_LIMIT" >>/tmp/report
        cat /tmp/report
        if grep -q OVER /tmp/report; then
            echo "cost68k: FAILED" >&2
            exit 1
        fi
        echo "cost68k: ok"') || { printf '%s\n' "${report-}"; exit 1; }
printf '%s\n' "$report"

# the rows, in cycles and in ms at 7.83 MHz, into the table
new=$(printf '%s\n' "$report" | awk -F'|' '
    FNR == NR && $1 == "row" {
        c = $3; t = sprintf("%d", c)
        while (t ~ /[0-9]{4}/) sub(/[0-9]{3}(,|$)/, ",&", t)
        ms = c / 7830
        rows = rows sprintf("| %s | %s | %s |\n", $2, t,
                            sprintf(ms < 1 ? "%.2f" : "%.1f", ms))
        next
    }
    FNR == NR { next }
    old && /^\|/ { next }
    { old = 0; print }
    /^\|---\|---:\|---:\|$/ { printf "%s", rows; old = 1 }
' - "$tree/docs/details.md")
printf '%s\n' "$new" >"$tree/docs/details.md"
