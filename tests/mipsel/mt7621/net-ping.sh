#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Boot a flash image with a tap backend and ping the guest from the host.
#
#   tests/mipsel/mt7621/net-ping.sh <image> <guest-ip> [ready-regex] [seconds]
#
# The default ready-regex matches the standard bridge-up message; override it
# when testing firmware with a different console.  TAP (default tap0) must
# exist and carry an address in the guest's subnet.
#
# READY_BUDGET (default 40) is the boot-to-bridge time budget in seconds: the
# guest fails the test if the bridge is not up within it, even when the
# overall SECS timeout is longer.  Set it to 0 to disable the budget.
set -u
cd "$(dirname "$0")/../../.." || exit 1
IMG=${1:?usage: net-ping.sh <image> <guest-ip> [ready-regex] [seconds]}
IP=${2:?}
READY=${3:-'br-lan.*\(link becomes ready\|entered forwarding state\)'}
SECS=${4:-120}
READY_BUDGET=${READY_BUDGET:-40}
TAP=${TAP:-tap0}
BIN=build/mipsel/qemu-system-mipsel
OUT=$(mktemp -d)
qpid=
cleanup() {
    # Only the QEMU this script started; never pkill by binary name, the
    # user may have their own instance running.
    [ -n "$qpid" ] && kill "$qpid" 2>/dev/null
    rm -rf "$OUT"
}
trap cleanup EXIT

[ -x "$BIN" ] || { echo "missing $BIN (make TARGET=mipsel build)"; exit 1; }
ip link show "$TAP" >/dev/null 2>&1 || {
    echo "FAIL: tap '$TAP' does not exist; create it or set TAP=<interface>"
    exit 1
}
net=${IP%.*}
if ! ip -4 -o addr show dev "$TAP" | awk '{print $4}' | grep -q "^${net}\."; then
    echo "FAIL: '$TAP' has no address in ${net}.0/24 (guest is $IP);"
    echo "      add one, e.g. sudo ip addr add ${net}.2/24 dev $TAP"
    exit 1
fi

"$BIN" -M mt7621,board=lg-gapm7200 -m 256M -kernel "$IMG" \
    -display none -serial file:"$OUT/serial.log" \
    -netdev tap,id=net0,ifname="$TAP",script=no,downscript=no \
    >"$OUT/qemu.out" 2>"$OUT/qemu.err" &
qpid=$!

ready_at=0
for i in $(seq 1 "$SECS"); do
    if ! kill -0 "$qpid" 2>/dev/null; then
        echo "FAIL: QEMU exited before the guest came up"
        tail -5 "$OUT/qemu.err"
        exit 1
    fi
    if grep -aq "$READY" "$OUT/serial.log" 2>/dev/null; then
        ready_at=$i
        break
    fi
    sleep 1
done

if [ "$ready_at" = 0 ]; then
    echo "FAIL: guest network never came up ($READY)"
    sed 's/\r$//' "$OUT/serial.log" | tail -10
    exit 1
fi
echo "bridge up after ${ready_at}s"
if [ "$READY_BUDGET" != 0 ] && [ "$ready_at" -gt "$READY_BUDGET" ]; then
    echo "FAIL: bridge took ${ready_at}s, budget is ${READY_BUDGET}s"
    exit 1
fi

sleep 3
ping -c 5 -W 2 -I "$TAP" "$IP" > "$OUT/ping.txt" 2>&1
rc=$?
tail -2 "$OUT/ping.txt"
[ "$rc" = 0 ] || { echo "FAIL: ping $IP"; exit 1; }
echo "ok: $IP reachable"
