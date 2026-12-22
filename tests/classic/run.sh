#!/bin/sh
# Build and run the classic-backend tests on the build host.
#   CLOG_DIR=/path/to/clog tests/classic/run.sh [extra CFLAGS...]
here=$(cd "$(dirname "$0")" && pwd)
root=$here/../..
out=${OUT:-$root/build-classic-host}
: "${CLOG_DIR:?set CLOG_DIR}"
mkdir -p "$out"
rc=0
for b in mactcp ot; do
    if [ $b = mactcp ]; then def=PT_PLATFORM_MACTCP; src=mactcp/pt_mactcp.c
    else def=PT_PLATFORM_OT; src=opentransport/pt_ot.c; fi
    ${CC:-cc} -std=gnu89 -g -Wall -Wextra -Wno-unused-parameter -Werror \
        -Wdeclaration-after-statement \
        -D$def -I"$here/stubs" -I"$root/include" \
        -I"$root/src/core" -I"$CLOG_DIR/include" "$@" \
        -c "$root/src/platform/$src" -o "$out/backend_$b.o" || exit 1
    ${CC:-cc} -std=gnu89 -g -Wall -Wextra -Wno-unused-parameter -Werror \
        -Wdeclaration-after-statement \
        -D$def -I"$here/stubs" -I"$root/include" \
        -I"$root/src/core" -I"$CLOG_DIR/include" "$@" \
        -c "$root/src/platform/mac/pt_mac_system.c" -o "$out/system_$b.o" || exit 1
    ${CC:-cc} -std=gnu89 -g -Wall -Wextra -Wno-unused-parameter \
        -Wno-overlength-strings -D$def -DCLOG_STRIP \
        -I"$here/stubs" -I"$here" -I"$root/include" -I"$root/src/core" \
        -I"$CLOG_DIR/include" "$@" \
        "$out/backend_$b.o" "$out/system_$b.o" "$root"/src/core/pt_*.c "$here/fake_$b.c" \
        "$here/fake_common.c" "$here/test_backend.c" \
        "$CLOG_DIR/src/clog_posix.c" -o "$out/test_$b" || exit 1
    echo "== $b"
    for t in $("$out/test_$b"); do
        timeout 20 "$out/test_$b" "$t" || { echo "  FAILED: $b $t"; rc=1; }
    done
done
exit $rc
