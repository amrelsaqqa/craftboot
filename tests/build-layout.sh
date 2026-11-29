#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# tests/build-layout.sh -- the machine source layout, checked without QEMU.
#
# The build derives every destination from the source path and the machine
# name (tools/machine-dest.sh), so two machines may have a module with the
# same basename, and one machine may not have two sources that would land on
# one file.  This test pins both properties and checks the destinations of the
# real machine trees:
#
#   ./tests/build-layout.sh
#
# It needs no image and no build tree; it runs in about a second.
set -u
cd "$(dirname "$0")/.." || exit 1

DEST=tools/machine-dest.sh
COPY=tools/machine-copy.sh
SCRATCH=$(mktemp -d)
trap 'rm -rf "$SCRATCH"' EXIT
FAILS=0

pass() { echo "ok   : $*"; }
fail() { echo "FAIL : $*"; FAILS=$((FAILS + 1)); }

same() {
    local what=$1 want=$2 got=$3
    if [ "$want" = "$got" ]; then pass "$what: $got"; else fail "$what: want '$want', got '$got'"; fi
}

# --- the rule itself -------------------------------------------------------
same "machine file"      hw/mips/mt7621.c        "$("$DEST" mt7621 hw/mips/mt7621 mt7621.c)"
same "machine header"    hw/mips/mt7621/mt7621.h "$("$DEST" mt7621 hw/mips/mt7621 mt7621.h)"
same "module"            hw/mips/mt7621/eth.c    "$("$DEST" mt7621 hw/mips/mt7621 modules/eth.c)"
same "private header"    hw/arm/ipq4019/qpic.h   "$("$DEST" ipq4019 hw/arm/ipq4019 modules/qpic.h)"
same "nested module"     hw/arm/ipq4019/uart.c   "$("$DEST" ipq4019 hw/arm/ipq4019 blsp/uart.c)"
same "another .c at top" hw/arm/ipq4019/board.c  "$("$DEST" ipq4019 hw/arm/ipq4019 board.c)"

# --- two machines, the same basenames, one destination root ---------------
for m in mt7621 mt7622; do
    mkdir -p "$SCRATCH/$m/modules"
    echo "$m machine" >"$SCRATCH/$m/$m.c"
    echo "$m header"  >"$SCRATCH/$m/$m.h"
    echo "$m eth"     >"$SCRATCH/$m/modules/eth.c"
done
if "$COPY" mt7621 hw/mips/mt7621 "$SCRATCH/mt7621" "$SCRATCH/tree" \
        mt7621.c mt7621.h modules/eth.c >/dev/null &&
   "$COPY" mt7622 hw/mips/mt7622 "$SCRATCH/mt7622" "$SCRATCH/tree" \
        mt7622.c mt7622.h modules/eth.c >/dev/null; then
    pass "two machines with modules/eth.c both copy"
else
    fail "two machines with modules/eth.c collide (they must not)"
fi
for f in hw/mips/mt7621.c hw/mips/mt7621/eth.c \
         hw/mips/mt7622.c hw/mips/mt7622/eth.c; do
    [ -f "$SCRATCH/tree/$f" ] && pass "landed: $f" || fail "missing: $f"
done
for m in mt7621 mt7622; do
    want=$(cat "$SCRATCH/$m/modules/eth.c")
    got=$(cat "$SCRATCH/tree/hw/mips/$m/eth.c" 2>/dev/null)
    same "$m kept its own eth.c" "$want" "$got"
done

# --- one machine, two sources, one file: refused, not overwritten ---------
mkdir -p "$SCRATCH/dup/modules" "$SCRATCH/dup/extra"
: >"$SCRATCH/dup/dup.c"
echo "one" >"$SCRATCH/dup/modules/eth.c"
echo "two" >"$SCRATCH/dup/extra/eth.c"
if "$COPY" dup hw/mips/dup "$SCRATCH/dup" "$SCRATCH/dup-tree" \
        dup.c modules/eth.c extra/eth.c >/dev/null 2>&1; then
    fail "two sources landing on one file were accepted"
else
    pass "two sources landing on one file are refused"
fi
[ -f "$SCRATCH/dup-tree/hw/mips/dup/eth.c" ] &&
    fail "the refused copy still wrote a file" ||
    pass "the refused copy wrote nothing"

# --- the real trees: every destination unique, per machine, in its arch ---
for t in targets/*/; do
    arch=$(basename "$t")
    for m in "$t"machines/*/; do
        [ -f "$m/config.mk" ] || continue
        # make is the only reader of config.mk; MACHINES pins the one we mean
        make --no-print-directory TARGET="$arch" MACHINES="$(basename "$m")" print-dests
    done
done >"$SCRATCH/dests" 2>"$SCRATCH/dests.err" || {
    fail "print-dests failed: $(head -1 "$SCRATCH/dests.err")"
}
if [ -s "$SCRATCH/dests" ]; then
    pass "print-dests resolved $(wc -l <"$SCRATCH/dests") sources"
else
    fail "print-dests produced nothing"
fi

bad=$(awk '
    {
        machine = $1; dst = $3; n = split(dst, p, "/")
        if (p[1] != "hw") { print dst " (not under hw/)"; next }
        if (n == 3) {
            if (p[3] != machine ".c") print dst " (not " machine ".c)"
            next
        }
        if (p[3] != machine) print dst " (not in " machine "/)"
    }' "$SCRATCH/dests")
[ -z "$bad" ] && pass "every destination is inside hw/<arch>/<machine>" ||
    fail "destination outside its machine: $bad"

dups=$(awk '{ print $3 }' "$SCRATCH/dests" | sort | uniq -d)
[ -z "$dups" ] && pass "no two machines claim one destination" ||
    fail "duplicate destinations: $dups"

echo
if [ "$FAILS" -eq 0 ]; then echo "build layout: all checks passed"; else echo "build layout: $FAILS failed"; fi
[ "$FAILS" -eq 0 ]
