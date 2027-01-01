#!/bin/sh
# Faults planted by hand where Mull cannot see: it does not mutate what a
# macro does (FD_SET, FD_CLR, PT_DIAL_FAILED...). Each is put into a copy of
# the tree and the tests must fail with it. Run it where the tests build:
#   CLOG_DIR=/path/to/clog tools/planted.sh
# Prints one line a fault; fails if one lives or no longer finds its place.
set -eu
tree=$(cd "$(dirname "$0")/.." && pwd)
clog=$(cd "${CLOG_DIR:?the clog sources}" && pwd)
jobs=${JOBS:-2}
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
cp -r "$tree/." "$work/"

# the faults: file;;what is there;;what is put instead;;which occurrence
faults() {
    cat <<'LIST'
src/platform/posix/pt_posix.c;;FD_CLR(fd, &g_posix.ev_readfds);;;;;1
src/platform/posix/pt_posix.c;;FD_CLR(fd, &g_posix.ev_writefds);;;;;1
src/platform/posix/pt_posix.c;;FD_SET(fd, set);;;(void)set;;;1
src/platform/posix/pt_posix.c;;!FD_ISSET(fd, &g_posix.ev_readfds);;0;;1
src/platform/posix/pt_posix.c;;!FD_ISSET(g_posix.tcp_listen_fd, &g_posix.ev_readfds);;0;;1
src/platform/posix/pt_posix.c;;FD_ZERO(&g_posix.ev_readfds);;;;;1
src/platform/posix/pt_posix.c;;FD_ZERO(&g_posix.ev_writefds);;;;;1
src/platform/posix/pt_posix.c;;FD_ZERO(&g_posix.ev_readfds);;;;;2
src/platform/posix/pt_posix.c;;FD_ZERO(&g_posix.ev_writefds);;;;;2
src/platform/posix/pt_posix.c;;FD_ISSET(fd, &g_posix.ev_writefds);;1;;1
src/platform/posix/pt_posix.c;;FD_ISSET(fd, &g_posix.ev_readfds)) {;;1) {;;1
src/platform/posix/pt_posix.c;;PT_DIAL_FAILED(&ctx->peers[i], dial_why(err));;;;;1
src/platform/posix/pt_server.c;;FD_CLR(peer->platform_peer.tcp_fd, &g_posix.ev_readfds);;;;;1
src/platform/posix/pt_server.c;;FD_CLR(peer->platform_peer.tcp_fd, &g_posix.ev_writefds);;;;;1
src/platform/posix/pt_server.c;;FD_CLR(fd, &g_posix.ev_readfds);;;;;1
src/platform/mactcp/pt_mactcp.c;;PT_DIAL_FAILED(peer, dial_why(ts->open_pb.ioResult));;;(void)dial_why(ts->open_pb.ioResult);;;1
src/platform/opentransport/pt_ot.c;;PT_DIAL_FAILED(slot->link.owner, dial_why((long)discon.reason));;;(void)dial_why((long)discon.reason);;;1
src/core/pt_internal.h;;(peer)->dial_why != PT_WHY_FULL;;1;;1
LIST
}

build() {
    cmake --build "$work/b" -j"$jobs" >"$work/build.log" 2>&1
}

cmake -S "$work" -B "$work/b" -DCLOG_DIR="$clog" >"$work/configure.log"
build || { tail -20 "$work/build.log"; exit 1; }
(cd "$work/b" && ctest -j"$jobs" >"$work/test.log" 2>&1) ||
    { tail -20 "$work/test.log"; echo "planted: fails with no fault" >&2; exit 1; }

faults >"$work/faults"
bad=0
while IFS= read -r line; do
    file=${line%%;;*}; rest=${line#*;;}
    which=${rest##*;;}; rest=${rest%;;*}
    to=${rest##*;;}; from=${rest%;;*}
    cp "$work/$file" "$work/kept"
    if ! FROM=$from TO=$to WHICH=$which perl -0pi -e '
            my $n = 0;
            s{\Q$ENV{FROM}\E}{++$n == $ENV{WHICH} ? $ENV{TO} : $&}ge;
            END { $? = 1 if $n < $ENV{WHICH} }' "$work/$file"; then
        verdict="GONE   "; bad=1
    elif ! build; then
        verdict="NOBUILD"; bad=1
    elif (cd "$work/b" && ctest -j"$jobs" --stop-on-failure \
              >"$work/test.log" 2>&1); then
        verdict="LIVES  "; bad=1
    else
        verdict="caught "
    fi
    cp "$work/kept" "$work/$file"
    echo "$verdict $file: $from -> $to ($which)"
done <"$work/faults"
exit "$bad"
