#!/usr/bin/env bash
#
# Static-analysis gate for the PeerTalk SDK (POSIX build of core + backend).
# Extends tools/cppcheck.sh with clang-tidy, scan-build, an ASan/UBSan run
# of tests/test_seam.c, the classic-backend tests and the health target of
# CMakeLists.txt (lizard 1.24.3, cppcheck, jscpd 5.4.4).  Standard tools only
# (Constitution XI); every stage exits non-zero on a finding so it can gate a release.
#
# Usage:  CLOG_DIR=~/clog tools/static-analysis.sh [stage...]
#         stages: layers c89 health cppcheck tidy scan sanitize classic (default: all)
# Env:    CLOG_DIR  clog checkout (default ~/clog)
#         LLVM_BIN  dir with clang-tidy/scan-build (default: PATH, then
#                   /opt/homebrew/opt/llvm/bin)
#         CC        compiler for the sanitizer stage (default clang)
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
stages=("$@"); [ ${#stages[@]} -eq 0 ] && stages=(layers c89 health cppcheck tidy scan sanitize classic)
rc=0
fail() { echo "FAIL: $1" >&2; rc=1; }

SDK=(src/core/pt_core.c src/core/pt_memory.c src/core/pt_discovery.c
     src/core/pt_messaging.c src/platform/posix/pt_posix.c)
INC=(-DPT_PLATFORM_POSIX -I include -I src/core -I "$clog/include")
cd "$repo" || exit 1

for stage in "${stages[@]}"; do
case "$stage" in
layers)
    echo "== include and call layering =="
    sh "$repo/tools/check-layers.sh" && echo "ok" || fail layers ;;

c89)
    echo "== C89 declarations, SDK sources =="
    for f in "${SDK[@]}"; do
        "${CC:-cc}" -std=gnu89 -Wall -Wdeclaration-after-statement -Werror \
            -fsyntax-only "${INC[@]}" "$f" || fail "c89 $f"
    done ;;

health)
    echo "== complexity, length, duplication and dead code =="
    cmake -S "$repo" -B "$out/health" -DCLOG_DIR="$clog" > "$out/health.txt" 2>&1 \
        && cmake --build "$out/health" --target health >> "$out/health.txt" 2>&1 \
        && echo "ok" || { tail -40 "$out/health.txt"; fail health; } ;;

classic)
    echo "== MacTCP and OT backends against fake transports, ASan+UBSan =="
    san='-fsanitize=address,undefined -fno-sanitize-recover=undefined'
    cmake -S "$repo" -B "$out/classic" -DCLOG_DIR="$clog" -DCMAKE_C_FLAGS="$san" \
        > "$out/classic.txt" 2>&1 \
        && cmake --build "$out/classic" --target test_mactcp test_ot >> "$out/classic.txt" 2>&1 \
        && ctest --test-dir "$out/classic" -R '^classic_' --output-on-failure >> "$out/classic.txt" 2>&1 \
        && echo "ok" || { grep -E 'Failed|error|runtime' "$out/classic.txt" | head -30; fail classic; } ;;

cppcheck)
    echo "== cppcheck (existing project script) =="
    CLOG_DIR="$clog" "$repo/tools/cppcheck.sh" > "$out/cppcheck.txt" 2>&1 \
        && echo "ok" || { cat "$out/cppcheck.txt"; fail cppcheck; } ;;

tidy)
    echo "== clang-tidy =="
    ct="$(tool clang-tidy)" || { echo "clang-tidy missing" >&2; fail tidy; continue; }
    # bugprone-signed-bitwise / narrowing-conversions fire on every uchar|short
    # expression (C integer promotion), mt-unsafe on single-threaded logging
    # calls, branch-clone on deliberate parallel branches: noise, see report.
    checks='-*,bugprone-*,clang-analyzer-*,cert-*,concurrency-*,performance-*,portability-*'
    checks+=',-bugprone-easily-swappable-parameters,-bugprone-signed-bitwise'
    checks+=',-bugprone-narrowing-conversions,-bugprone-branch-clone,-concurrency-mt-unsafe'
    sysroot=(); [ "$(uname)" = Darwin ] && sysroot=(-isysroot "$(xcrun --show-sdk-path)")
    "$ct" -checks="$checks" -warnings-as-errors='*' \
        -header-filter='.*/src/(core|platform)/.*' "${SDK[@]}" \
        -- -std=c89 "${INC[@]}" "${sysroot[@]}" > "$out/clang-tidy.txt" 2>&1 \
        && echo "ok" || { grep -E 'warning:|error:' "$out/clang-tidy.txt" | head -50; fail clang-tidy; } ;;

scan)
    echo "== scan-build =="
    sb="$(tool scan-build)" || { echo "scan-build missing" >&2; fail scan; continue; }
    cat > "$out/sb_inner.sh" <<INNER
#!/usr/bin/env bash
set -e
cd "$repo" || exit 1
for f in ${SDK[*]}; do \$CC -std=c89 ${INC[*]} -c \$f -o "$out/sb_\$(basename \$f).o"; done
INNER
    rm -rf "$out/scan-build"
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
    "$sb" ${llvm:+--use-analyzer="$llvm/clang"} "${en[@]}" --status-bugs \
        -o "$out/scan-build" bash "$out/sb_inner.sh" > "$out/scan-build.log" 2>&1 \
        && ! grep -qE '^error:|encountered problems' "$out/scan-build.log" \
        && echo "ok" || { grep -E 'warning:|^error:' "$out/scan-build.log" | sort | uniq -c | head -40; fail scan-build; } ;;

sanitize)
    echo "== test_seam under ASan+UBSan =="
    cc="${CC:-clang}"
    clog_src="$(ls "$clog"/src/clog_posix.c "$clog"/src/clog.c 2>/dev/null | head -1)"
    [ -n "$clog_src" ] || { echo "no clog source under $clog/src" >&2; fail sanitize; continue; }
    "$cc" -std=c11 -g -O1 -fno-omit-frame-pointer \
        -fsanitize=address,undefined -fno-sanitize-recover=undefined \
        -include tests/seam_ports.h \
        "${INC[@]}" -I tests "${SDK[@]}" "$clog_src" tests/test_seam.c \
        -o "$out/test_seam_san" > "$out/sanitize-build.txt" 2>&1 \
        || { cat "$out/sanitize-build.txt"; fail "sanitize build"; continue; }
    "$out/test_seam_san" > "$out/test_seam_san.txt" 2>&1 \
        && tail -3 "$out/test_seam_san.txt" || { tail -40 "$out/test_seam_san.txt"; fail sanitize; } ;;

*) echo "unknown stage $stage" >&2; rc=2 ;;
esac
done
[ $rc -eq 0 ] && echo "static-analysis: clean" || echo "static-analysis: FAILED" >&2
exit $rc
