#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Copy one machine's sources into the QEMU tree, destinations derived.
#
#   tools/machine-copy.sh <machine> <subdir> <srcdir> <destroot> [--changed] \
#                         <src>...
#
# <srcdir> is the machine's directory in targets/, <destroot> the root of the
# QEMU source tree, and <src>... the machine's source list (relative to
# <srcdir>) exactly as <machine>_MACHINE_SRCS gives it.  Where each source
# lands is decided by tools/machine-dest.sh and nowhere else.
#
# --changed copies only the sources whose content differs from the tree (the
# incremental `make build` / `make sync` path); without it everything is
# copied (the fresh `make prep` path).
#
# Two sources that would land on the same file are an error: the previous copy
# rule wrote them in list order, so the last one silently won and the build
# compiled a file nobody had named.
set -eu

m=$1
sub=$2
srcdir=$3
destroot=$4
shift 4

changed=0
if [ "${1:-}" = "--changed" ]; then
    changed=1
    shift
fi

here=$(dirname "$0")

# The module directory must be named after the machine, or two machines could
# be pointed at one directory.  machine-meson.sh checks this too; failing here
# names the machine whose config.mk is wrong.
if [ "$(basename "$sub")" != "$m" ]; then
    echo "machine-copy: $m: MACHINE_SUBDIR '$sub' must end in /$m" >&2
    exit 1
fi

dests=$(mktemp)
trap 'rm -f "$dests"' EXIT INT TERM

for src in "$@"; do
    "$here/machine-dest.sh" "$m" "$sub" "$src" >>"$dests"
done

dups=$(sort "$dests" | uniq -d)
if [ -n "$dups" ]; then
    echo "machine-copy: $m: two sources land on the same file:" >&2
    echo "$dups" | sed 's/^/  /' >&2
    exit 1
fi

for src in "$@"; do
    dst=$("$here/machine-dest.sh" "$m" "$sub" "$src")
    target="$destroot/$dst"

    if [ "$changed" = 1 ] && [ -f "$target" ] && cmp -s "$srcdir/$src" "$target"; then
        continue
    fi

    mkdir -p "$(dirname "$target")"
    cp "$srcdir/$src" "$target"
    if [ "$changed" = 1 ]; then
        echo "  sync $m/$src"
    else
        echo "  copy $m/$src"
    fi
done
