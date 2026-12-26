#!/bin/bash
# mesh-test.sh -- several POSIX peers on one Linux host, one container each.
#
# Each container has its own network namespace and address on a private
# docker bridge, which is how several PeerTalk instances run on one host:
# every instance needs ports 7353-7355 to itself. Broadcast floods the bridge,
# so discovery works as on a LAN.
#
# Scenario: 3 nodes form a mesh and exchange reliable and fast messages; one
# is killed with SIGKILL and restarted; another is frozen (a silent death, as
# a pulled cable) and resumed.
#
# Usage:  tools/mesh-test.sh <image>
#   image  any local Docker image with bash, cmake and gcc; docs/testing.md,
#          "Several peers on one Linux host", shows how to make one
# CLOG_DIR names the clog checkout (default $HOME/clog). Exit 0 on pass.
set -u

REPO="$(cd "$(dirname "$0")/.." && pwd)"
CLOG="${CLOG_DIR:-$HOME/clog}"
IMG="${1:-}"
if [ -z "$IMG" ]; then
    echo "usage: tools/mesh-test.sh <image with bash, cmake and gcc> (see docs/testing.md)" >&2
    exit 2
fi
ID="ptmesh$$"
OUT="$REPO/build-docker/mesh"
mounts=(-v "$REPO":/pt -v "$CLOG":/clog:ro)
run=(docker run --cpus 0.66 --user "$(id -u)" "${mounts[@]}" -w /pt)

# shellcheck disable=SC2317  # the trap below calls it
cleanup() {
    docker rm -f "$ID-a" "$ID-b" "$ID-c" >/dev/null 2>&1
    docker network rm "$ID" >/dev/null 2>&1
}
trap cleanup EXIT

mkdir -p "$OUT"
"${run[@]}" --rm "$IMG" bash -c \
    'cmake -S . -B build-docker/mesh -DCLOG_DIR=/clog >/dev/null &&
     cmake --build build-docker/mesh -j2 --target net_node >/dev/null' \
    || { echo "BUILD FAILED"; exit 2; }

docker network create "$ID" >/dev/null || exit 2
end=$(( $(date +%s) + 75 ))
for n in a b c; do
    "${run[@]}" -d --name "$ID-$n" --network "$ID" "$IMG" \
        ./build-docker/mesh/net_node "node-$n" "$end" >/dev/null || exit 2
done

sleep 12
echo "== SIGKILL node-c"
docker kill -s KILL "$ID-c" >/dev/null
docker logs "$ID-c" >"$OUT/c-first.log" 2>&1
sleep 12
echo "== restart node-c"
docker start "$ID-c" >/dev/null
sleep 12
echo "== freeze node-b for 14 s"
docker pause "$ID-b" >/dev/null
sleep 14
docker unpause "$ID-b" >/dev/null

status=0
for n in a b c; do
    rc=$(docker wait "$ID-$n")
    docker logs "$ID-$n" >"$OUT/$n.log" 2>&1
    [ "$rc" = 0 ] || { echo "node-$n exit $rc"; status=1; }
    echo "== node-$n"
    grep -v " status" "$OUT/$n.log"
    # Both other nodes connected, and traffic flowing, at the end
    grep " final" "$OUT/$n.log" | tail -1 | grep -q "connected=2 gaps=0 corrupt=0" \
        || { echo "node-$n: mesh not whole at the end"; status=1; }
done
[ $status = 0 ] && echo "PASS" || echo "FAIL"
exit $status
