# SPDX-License-Identifier: GPL-2.0-or-later
# Machine: -M ipq4019 (Qualcomm IPQ4019/IPQ4018, Cortex-A7).  Boards: default, hap-ac2, hap-ac3.
#
# --- how these sources reach the build tree --------------------------------
#
# ipq4019_MACHINE_SRCS is the only list of what this machine is made of.
# Every entry is a file relative to this directory -- there is no destination
# to write, because where a file lands is derived from its own path and the
# machine's name (tools/machine-dest.sh):
#
#   ipq4019.c           the machine file      -> hw/arm/ipq4019.c
#   everything else     one controller/header -> hw/arm/ipq4019/<file>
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
#   make export-patches  regenerate the series from the dev checkout (DEV=...);
#                        these sources are excluded from it.  This directory is
#                        their only source of truth -- nothing is copied back.
#
# The copy is a real copy, not a symlink: the build tree is disposable and
# prep makes it a git repository, so the machine sources appear there as
# ordinary files.  Nothing in this directory is patched -- the series only
# carries core changes plus the meson/Kconfig hunk that lists the .c files.
#
# When adding a file, add it here only: the module list is generated from this
# list.  An entry missing here means the build silently keeps the previous copy.
#
# The machine file stays in hw/arm; the blocks live under hw/arm/ipq4019/ so
# their includes are plain ("ipq4019.h") and the build tree groups them the way
# the repository does.  The conventions behind this layout are in
# docs/machines.md.
ipq4019_MACHINE_SRCS := \
    ipq4019.c \
    ipq4019.h \
    modules/gpio.c \
    modules/uart.c \
    modules/bam.c \
    modules/eth.c \
    modules/stub.c \
    modules/board.c \
    modules/flash.c \
    modules/qpic.c \
    modules/qpic.h \
    modules/dump.c
# The meson source set the generated module list is added to.
# tools/machine-meson.sh writes hw/arm/ipq4019/meson.build from
# ipq4019_MACHINE_SRCS during prep/build/sync; the hook patch only enters the
# directory, so adding a module never touches a patch.
ipq4019_MACHINE_SS   := arm_common_ss
ipq4019_MACHINE_SUBDIR := hw/arm/ipq4019

ipq4019_BOARDS       := hap-ac2 hap-ac3
ipq4019_DEV_BRANCH   := ipq4019-model
