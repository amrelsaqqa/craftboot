#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# tests/arm/ipq4019/scenarios/netdev-boot.sh -- a netdev must not slow the boot.
#
# RouterBOOT self-tests the switch before it prints its menu, and it waits for
# an autonegotiated link on each port it tests (PHY register 0x11 bit 10, a
# hundred polls at ~71 ms).  A port the model reports as link-down therefore
# costs the boot ~7 s, and when attaching a -netdev used to mark every port
# except the bridged one as an empty socket, the menu appeared ~30 s late.
#
# This scenario boots the same dump twice -- once with no backend, once with a
# netdev attached -- and compares the time to "Press Ctrl+E".  The comparison,
# not the absolute time, is the assertion, so a loaded host does not fail it.
#
#   NOR_DUMP=/path/dump.bin ./netdev-boot.sh
#   ./netdev-boot.sh /path/dump.bin [max-extra-seconds]
#
# A `hubport` backend is used because it needs no host privileges and no peer:
# it is "a cable is plugged in" without any traffic.
set -u
cd "$(dirname "$0")/../../../.." || exit 1

QEMU=./build/arm/qemu-system-arm
NOR=${NOR_DUMP:-${1:-}}
MAXEXTRA=${2:-10}

[ -n "$NOR" ] || { echo "netdev-boot: set NOR_DUMP or pass a dump" >&2; exit 2; }
[ -r "$NOR" ] || { echo "netdev-boot: no dump at $NOR" >&2; exit 2; }
[ -x "$QEMU" ] || { echo "netdev-boot: $QEMU is not built" >&2; exit 1; }

SCRATCH=$(mktemp -d "${TMPDIR:-/tmp}/netdev-boot.XXXXXX") || exit 1
PID=
cleanup() { [ -n "$PID" ] && kill -9 "$PID" 2>/dev/null; rm -rf "$SCRATCH"; }
trap cleanup EXIT INT TERM

MARKER='Press Ctrl+E'

# boot_seconds <tag> [qemu args...] -- boot to the marker, print the time
boot_seconds() {
    local tag=$1 log=$SCRATCH/$1.log t0 t1
    shift
    t0=$(date +%s.%N)
    "$QEMU" -M ipq4019 -kernel "$NOR" -display none -monitor none \
        -serial file:"$log" "$@" >"$SCRATCH/$tag.host" 2>&1 &
    PID=$!
    for _ in $(seq 1 180); do          # 90 s ceiling, polled twice a second
        if grep -aq "$MARKER" "$log" 2>/dev/null; then
            t1=$(date +%s.%N)
            kill -9 "$PID" 2>/dev/null
            wait "$PID" 2>/dev/null
            PID=
            echo "$(awk -v a="$t0" -v b="$t1" 'BEGIN { printf "%.2f", b - a }')"
            return 0
        fi
        kill -0 "$PID" 2>/dev/null || break
        sleep 0.5
    done
    kill -9 "$PID" 2>/dev/null
    wait "$PID" 2>/dev/null
    PID=
    echo "netdev-boot: $tag: '$MARKER' never appeared (see $log)" >&2
    return 1
}

none=$(boot_seconds no-netdev) || exit 1
with=$(boot_seconds netdev -netdev hubport,id=net0,hubid=0) || exit 1
extra=$(awk -v a="$none" -v b="$with" 'BEGIN { printf "%.2f", b - a }')

echo "no netdev : ${none}s"
echo "with netdev: ${with}s  (+${extra}s)"

if awk -v d="$extra" -v m="$MAXEXTRA" 'BEGIN { exit !(d > m) }'; then
    echo "FAIL : attaching a netdev delayed the boot by ${extra}s (limit ${MAXEXTRA}s)"
    exit 1
fi
echo "ok   : the netdev does not delay the boot"
