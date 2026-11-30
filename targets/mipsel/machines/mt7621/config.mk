# SPDX-License-Identifier: GPL-2.0-or-later
# Machine: -M mt7621 (MediaTek MT7621A, MIPS 1004Kc).
# Board presets are runtime options: -M mt7621,board=<preset>

# --- how these sources reach the build tree --------------------------------
#
# mt7621_MACHINE_SRCS is the only list of what this machine is made of.
# Every entry is a file relative to this directory -- there is no destination
# to write, because where a file lands is derived from its own path and the
# machine's name (tools/machine-dest.sh):
#
#   mt7621.c            the machine file      -> hw/mips/mt7621.c
#   everything else     one controller/header -> hw/mips/mt7621/<file>
#
# Two machines therefore cannot collide, and neither can this machine's files:
# the machine file is the only top-level .c, and every module lands inside a
# directory named after the machine.
#
#   make prep            recreate build/<target>/src from the pinned tag and
#                        copy every source in
#   make build           copy only the sources whose content changed, then ninja
#   make sync            build's copy step without configure/prep: the fast
#                        edit loop for one module
#   make export-patches  regenerate the target series from the dev checkout
#                        (DEV=...); these sources are excluded from it.  This
#                        directory is their only source of truth -- nothing is
#                        copied back.
#
# The copy is a real copy, not a symlink: the build tree is disposable and
# prep makes it a git repository, so the machine sources appear there as
# ordinary files.  Nothing in this directory is patched -- the target series
# carries core changes only, and this machine's series carries the base hook
# (Kconfig, the machine file, subdir); the module list is generated.
#
# When adding a file, add it here only: the module list in
# hw/mips/mt7621/meson.build is generated from this list by prep/build/sync,
# and the machine hook patch is static (it only does subdir('mt7621')).
#
# One machine, many files: the machine itself plus one module per controller.
# The layout conventions (and the copy rules above) are in docs/machines.md.
mt7621_MACHINE_SRCS := \
    mt7621.c \
    mt7621.h \
    ../../../common/spi-nor.c \
    ../../../common/spi-nor.h \
    modules/uart.c \
    modules/regfile.c \
    modules/wdt.c \
    modules/systick.c \
    modules/board.c \
    modules/flash.c \
    modules/nand.c \
    modules/eth.c \
    modules/eth.h \
    modules/msdc.c \
    modules/cm.c \
    modules/crypto.c \
    modules/usb.c \
    modules/dump.c \
    modules/loader.c \
    modules/dcache.c
# hw/mips/mt7621/meson.build is generated from mt7621_MACHINE_SRCS by
# prep/build/sync; these are the two things the generator needs.  The machine's
# hook patch is static and only does subdir('mt7621').
mt7621_MACHINE_SS     := mips_ss
mt7621_MACHINE_SUBDIR := hw/mips/mt7621

mt7621_BOARDS      := lg-gapm7200 rb750gr3
mt7621_DEV_BRANCH  := mt7621-model
