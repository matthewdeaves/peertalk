#!/bin/sh
# check-layers.sh -- enforce who may include and call what.
#  - the public header exposes no clog type or macro and needs only <stddef.h>
#  - the core knows nothing of MacTCP, Open Transport or sockets
#  - heap, sizing, clock and system calls differ by platform, so they are
#    the platform layer's: the core has no platform branches
#  - a backend moves bytes: no discovery or message policy
#  - the OS X build, which has its own list, compiles what CMake does
set -u
cd "$(dirname "$0")/.." || exit 2
status=0

bad() {
    echo "layering: $1"
    echo "$2"
    status=1
}

hits=$(grep -n -i 'clog' include/peertalk.h)
[ -z "$hits" ] || bad "clog in the public header" "$hits"

hits=$(grep -n '^[[:space:]]*#[[:space:]]*include' include/peertalk.h |
       grep -v '<stddef.h>')
[ -z "$hits" ] || bad "unexpected include in the public header" "$hits"

hits=$(grep -n -E '#[[:space:]]*include[[:space:]]*[<"](MacTCP|OpenTransport|OpenTptInternet|sys/socket|sys/select|netinet/|arpa/|net/if|ifaddrs|netdb)' \
       src/core/*.[ch])
[ -z "$hits" ] || bad "network header in the core" "$hits"

hits=$(grep -n -E '^[[:space:]]*#.*(PT_PLATFORM_[A-Z]+\b|TARGET_|__APPLE__|__linux__)' \
       src/core/*.c)
[ -z "$hits" ] || bad "platform branch in the core" "$hits"

hits=$(grep -n -E '#[[:space:]]*include[[:space:]]*[<"](stdlib|time|unistd|Memory|Events|Gestalt|OSUtils|mach/|sys/)' \
       src/core/*.[ch])
[ -z "$hits" ] || bad "system header in the core" "$hits"

hits=$(grep -n -E '\b(PT_Send|PT_Broadcast|PT_Connect|PT_Disconnect|PT_MSG_TYPE_[A-Z]+|PT_DISCOVERY_FLAG_[A-Z]+|pt_discovery_build_packet)\b' \
       src/platform/*/*.c)
[ -z "$hits" ] || bad "discovery or message policy in a backend" "$hits"

lib=$({ sed -n "/^set(CORE_SOURCES/,/)/p" CMakeLists.txt
        grep "PLATFORM_SOURCES src/platform/posix" CMakeLists.txt; } |
      grep -o "src/[a-z_/]*\.c" | sort)
fat=$(sed -n "/^SDK_SOURCES=/,/^\"/p" tools/build-macosx-fat.sh |
      grep -o "^  src/[a-z_/]*\.c" | tr -d " " | sort)
[ "$lib" = "$fat" ] || bad "tools/build-macosx-fat.sh has another source list" "$fat"

exit $status
