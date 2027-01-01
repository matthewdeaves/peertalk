#!/usr/bin/env bash
#
# Static-analysis gate for the PeerTalk SDK (POSIX build of core + backend).
# Extends tools/cppcheck.sh with clang-tidy, scan-build, every test under
# ASan/UBSan and the health target of CMakeLists.txt (lizard 1.24.3, cppcheck,
# jscpd 5.4.4).  What is compiled is compiled by CMake.  Standard tools only
# (Constitution XI); every stage exits non-zero on a finding so it can gate a release.
#
# Usage:  CLOG_DIR=~/clog tools/static-analysis.sh [stage...]
#         stages: layers c89 health cppcheck tidy scan sanitize (default: all)
# Env:    CLOG_DIR  clog checkout (default ~/clog)
#         LLVM_BIN  dir with clang-tidy/scan-build (default: PATH, then
#                   /opt/homebrew/opt/llvm/bin)
#         CC        compiler for the CMake builds (default: cc)
#         OUT       output dir (default: <repo>/build-static, git-ignored)
set -uo pipefail

here="$(cd "$(dirname "$0")" && pwd)"
repo="${PT_REPO:-$(dirname "$here")}"
clog="${CLOG_DIR:-$HOME/clog}"
out="${OUT:-$repo/build-static}"
llvm="${LLVM_BIN:-}"
[ -z "$llvm" ] && ! command -v clang-tidy >/dev/null 2>&1 && llvm=/opt/homebrew/opt/llvm/bin
tool() { if [ -n "$llvm" ] && [ -x "$llvm/$1" ]; then echo "$llvm/$1"; else command -v "$1"; fi; }

[ -d "$clog/include" ] || { echo "clog headers not found at $clog (set CLOG_DIR)" >&2; exit 1; }
mkdir -p "$out"
stages=("$@"); [ ${#stages[@]} -eq 0 ] && stages=(layers c89 health cppcheck tidy scan sanitize)
rc=0
fail() { echo "FAIL: $1" >&2; rc=1; }

SDK=(src/core/pt_core.c src/core/pt_memory.c src/core/pt_discovery.c
     src/core/pt_messaging.c src/core/pt_link.c src/core/pt_error.c
     src/platform/posix/pt_posix.c)
# peertalk_server (peertalk_server.h) is a second library, on Linux only
TARGETS=(peertalk)
if [ "$(uname)" = Linux ]; then
    SDK+=(src/platform/posix/pt_server.c)
    TARGETS+=(peertalk_server)
fi
INC=(-DPT_PLATFORM_POSIX -I include -I src/core -I "$clog/include")
cd "$repo" || exit 1

for stage in "${stages[@]}"; do
case "$stage" in
layers)
    echo "== include and call layering =="
    if sh "$repo/tools/check-layers.sh"; then echo "ok"; else fail layers; fi ;;

c89)
    echo "== C89 declarations, SDK sources =="
    if cmake -S "$repo" -B "$out/c89" -DCLOG_DIR="$clog" -DCMAKE_C_FLAGS=-Werror \
        > "$out/c89.txt" 2>&1 \
        && cmake --build "$out/c89" --clean-first --target "${TARGETS[@]}" >> "$out/c89.txt" 2>&1; then
        echo "ok"
    else
        grep -E 'error' "$out/c89.txt" | head -20
        fail c89
    fi ;;

health)
    echo "== complexity, length, duplication and dead code =="
    if cmake -S "$repo" -B "$out/health" -DCLOG_DIR="$clog" > "$out/health.txt" 2>&1 \
        && cmake --build "$out/health" --target health >> "$out/health.txt" 2>&1; then
        echo "ok"
    else
        tail -40 "$out/health.txt"
        fail health
    fi ;;

cppcheck)
    echo "== cppcheck (existing project script) =="
    if CLOG_DIR="$clog" "$repo/tools/cppcheck.sh" > "$out/cppcheck.txt" 2>&1; then
        echo "ok"
    else
        cat "$out/cppcheck.txt"
        fail cppcheck
    fi ;;

tidy)
    # examples/chat.c stands for a program of a user: the macros of peertalk.h
    # must draw no finding in it either.
    echo "== clang-tidy =="
    ct="$(tool clang-tidy)" || { echo "clang-tidy missing" >&2; fail tidy; continue; }
    # bugprone-signed-bitwise / narrowing-conversions fire on every uchar|short
    # expression (C integer promotion), mt-unsafe on single-threaded logging
    # calls, branch-clone on deliberate parallel branches: noise, see report.
    checks='-*,bugprone-*,clang-analyzer-*,cert-*,concurrency-*,performance-*,portability-*'
    checks+=',-bugprone-easily-swappable-parameters,-bugprone-signed-bitwise'
    checks+=',-bugprone-narrowing-conversions,-bugprone-branch-clone,-concurrency-mt-unsafe'
    sysroot=(); [ "$(uname)" = Darwin ] && sysroot=(-isysroot "$(xcrun --show-sdk-path)")
    if "$ct" -checks="$checks" -warnings-as-errors='*' \
        -header-filter='.*/src/(core|platform)/.*' "${SDK[@]}" examples/chat.c \
        -- -std=c89 "${INC[@]}" "${sysroot[@]}" > "$out/clang-tidy.txt" 2>&1; then
        echo "ok"
    else
        grep -E 'warning:|error:' "$out/clang-tidy.txt" | head -50
        fail clang-tidy
    fi ;;

scan)
    echo "== scan-build =="
    sb="$(tool scan-build)" || { echo "scan-build missing" >&2; fail scan; continue; }
    # An analyzer that lacks one of these checks analyses nothing and still
    # reports no bugs: ask only for those it knows, and fail on its own errors.
    cl="$(tool clang)" || { echo "clang missing" >&2; fail scan; continue; }
    known="$("$cl" -cc1 -analyzer-checker-help -analyzer-checker-help-alpha 2>/dev/null)
$("$cl" -cc1 -analyzer-checker-help-developer 2>/dev/null)"
    en=(); for c in alpha.unix.cstring.OutOfBounds alpha.unix.cstring.BufferOverlap \
        alpha.core.TestAfterDivZero optin.taint.GenericTaint optin.taint.TaintedAlloc \
        optin.taint.TaintedDiv \
        alpha.security.taint.GenericTaint alpha.security.taint.TaintPropagation \
        security.insecureAPI.strcpy \
        security.insecureAPI.DeprecatedOrUnsafeBufferHandling \
        security.insecureAPI.UncheckedReturn; do
        case "$known" in *" $c "*|*" $c"$'\n'*) en+=(-enable-checker "$c");; *) echo "   (no $c here)";; esac
    done
    # NOT enabled on purpose: alpha.core.PointerArithm / CastToStruct fire on the
    # intentional single-arena carve in pt_memory.c (false positive).
    analyze=("$sb" ${llvm:+--use-analyzer="$llvm/clang"} "${en[@]}" --status-bugs
        -o "$out/scan-build")
    rm -rf "$out/scan-tree"
    if "${analyze[@]}" cmake -S "$repo" -B "$out/scan-tree" -DCLOG_DIR="$clog" \
        > "$out/scan-build.log" 2>&1 \
        && "${analyze[@]}" cmake --build "$out/scan-tree" --target "${TARGETS[@]}" \
            >> "$out/scan-build.log" 2>&1 \
        && ! grep -qE '^error:|encountered problems' "$out/scan-build.log"; then
        echo "ok"
    else
        grep -E 'warning:|^error:' "$out/scan-build.log" | sort | uniq -c | head -40
        fail scan-build
    fi ;;

sanitize)
    echo "== every test (classic backends too) under ASan+UBSan =="
    if cmake -S "$repo" -B "$out/sanitize" -DCLOG_DIR="$clog" -DPT_SANITIZE=ON \
        > "$out/sanitize.txt" 2>&1 \
        && cmake --build "$out/sanitize" >> "$out/sanitize.txt" 2>&1 \
        && ctest --test-dir "$out/sanitize" --output-on-failure >> "$out/sanitize.txt" 2>&1; then
        echo "ok"
    else
        grep -E 'Failed|error|runtime|FAIL:' "$out/sanitize.txt" | head -30
        fail sanitize
    fi ;;

*) echo "unknown stage $stage" >&2; rc=2 ;;
esac
done
if [ $rc -eq 0 ]; then
    echo "static-analysis: clean"
else
    echo "static-analysis: FAILED" >&2
fi
exit $rc
