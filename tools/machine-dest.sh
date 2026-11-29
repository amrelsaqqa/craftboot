#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Print where one machine source lands in the QEMU tree.
#
#   tools/machine-dest.sh <machine> <subdir> <src>
#
# <subdir> is the machine's module directory (hw/mips/mt7621) and <src> is a
# path relative to the machine's own directory.  The rule is derived from the
# source, never written down per file, so two machines can never be given the
# same destination:
#
#   <machine>.c at the top of the machine directory  -> hw/mips/<machine>.c
#   every other source                               -> hw/mips/<machine>/<file>
#
# The machine file sits next to the directory because QEMU's hook patch adds
# it there (`files('<machine>.c')` + `subdir('<machine>')`); the blocks live
# inside the directory with their private headers, flattened: two modules in
# different subdirectories may not share a basename, and machine-copy.sh
# refuses that rather than let one overwrite the other.
set -eu

m=$1
sub=$2
src=$3

src=${src#./}
base=${src##*/}
case $src in
    */*) dir=${src%/*} ;;
    *)   dir=. ;;
esac

if [ "$dir" = . ] && [ "$base" = "$m.c" ]; then
    printf '%s/%s\n' "$(dirname "$sub")" "$base"
else
    printf '%s/%s\n' "$sub" "$base"
fi
