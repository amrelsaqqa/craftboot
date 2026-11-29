# -M ipq4019 (Qualcomm IPQ4019)

ARMv7 (Cortex-A7), 32-bit ARM Linux.  The machine models the boot path from a
raw SPI-NOR dump and the peripherals a stock image needs: the QPIC NAND
controller, the ESS switch and its EDMA engine, the MDIO bus with copper PHYs,
the QUP SPI controller (with the BAM it uses), UART, GIC, timers and the
Qualcomm power/reset glue.

## Board presets

Selected with the `board` property:

| preset | content |
|---|---|
| `default` | 32 MiB SPI NOR, no NAND |
| `none` | bare SoC, nothing attached |
| `hap-ac2` | 32 MiB NOR, 132 MiB SPI NAND on CS1, five copper PHYs |
| `hap-ac3` | 16 MiB NOR and a 128 MiB parallel NAND behind the QPIC controller |

`hap-ac3` is the reference board for the boot chain and installation flows:

```
ipq4019: board hap-ac3: nor 16 MiB cs gpio 54, nand none, qpic-nand 132 MiB, boot-device spi-nor
ipq4019: qpic-nand 132 MiB, id c2 f1 80 1d, 65536 pages of 2048+64, 1024 blocks (RAM only)
```

By default a NAND is RAM only (a board that has never been installed).  Add
`qpic-nand-file=<die>` to make programming survive the machine exiting.

## Source layout

The machine is split by controller.  `ipq4019.c` is the machine itself
(memory map, reset, boot stages, `-M` properties, state dump); each block owns
its register file, its `MemoryRegionOps`, its state and one init entry point.
The sources are *copied* (they are not patched): `config.mk` maps each one to
the QEMU tree, the machine file to `hw/arm/ipq4019.c` and the blocks to
`hw/arm/ipq4019/`, so a block includes `"ipq4019.h"`.  The hook patch only adds
the machine file and `subdir('ipq4019')`; the module list in
`hw/arm/ipq4019/meson.build` is generated from `config.mk` by the build.

| file | owns |
|---|---|
| `ipq4019_internal.h` | SoC/board state, base addresses, the interface between blocks |
| `ipq4019.c` | machine init, memory map, reset, boot stages, properties, state dump |
| `modules/gpio.c` | TLMM pin controller, LED panel, keys |
| `modules/uart.c` | BLSP UARTDM console |
| `modules/bam.c` | BLSP1 BAM (the QUP FIFOs' DMA engine) |
| `modules/eth.c` | IPQESS, host netdev, MDIO/PHY, board ports |
| `modules/stub.c` | shadowed stubs, register-file, power-hold, watchdog, memory window, clock rates |
| `modules/board.c` | board presets, merge order, env shim |
| `modules/flash.c` | QUP SPI, NOR die, SPI NAND, die store |
| `modules/qpic.c` | QPIC parallel NAND: die, controller, its BAM (`qpic.h` private) |
| `modules/dump.c` | whole-machine state dump and console watcher |

`ipq4019.c` keeps what is the machine rather than a block: init, memory map,
reset, boot stages, the register-file and gcnt blocks, and the `-M`
properties.  Every controller is a module; the ones with a large private
interface (`qpic`) carry their own header.

Rules that keep the split useful:

- a block's state struct lives in `ipq4019_internal.h` and its code in the
  block's file -- the state dump reads every block, so hiding the structs
  would only move the coupling;
- anything another file needs is a prototype in the header; nothing else
  crosses a file boundary, and the header stays small;
- adding a block is a `config.mk` entry (`ipq4019_MACHINE_SRCS`) and, if it
  crosses files, a line in the header -- the meson list follows from the same
  entry.

## Building

The machine is built with the `arm` target, which produces
`qemu-system-arm`.  It is selected like every other target — in `.config` or
on the command line:

```sh
make list                     # [x] arm/ipq4019  (wired)
make TARGET=arm/ipq4019 build # fetch → prep → configure → ninja
make TARGET=arm build         # same, spelled as the whole architecture
```

The binary is symlinked at `build/arm/qemu-system-arm`; the sources it was
built from are a git tree under `build/arm/src`.

The only QEMU-side change this machine needs is `0001-arm-ipq4019-machine-support-hooks.patch`,
kept in the machine's own series (it is not a generic ARM change).
`make TARGET=arm/ipq4019 check-patches` proves it still applies to the pinned
release.

## Running

```sh
build/arm/qemu-system-arm \
  -M "ipq4019,board=hap-ac3,eth-bridge-port=1,qpic-nand-file=/tmp/die.bin" \
  -kernel artifacts/<nor-image>.bin -display none -monitor none -serial stdio \
  -netdev tap,id=net0,ifname=tap0,script=no,downscript=no
```

All images are supplied by the user; the machine never modifies the file named
by `-kernel`.  A die named with `qpic-nand-file=` (or `nor-file=`) is the part
itself: creation is once, then every program and erase is written through.

The tap is only needed for the networking flows.  `eth-bridge-port` selects
which **ESS switch port** the host sits on (0 is the CPU port, 1..5 are the
PHYs); the default is `2`, which is a LAN port both under RouterOS's numbering
(ether3) and OpenWrt's (lan4).  RouterBOOT's netinstall works on any of 1..4.
`5` is the reference device tree's `lan1` -- fine for OpenWrt, but RouterOS has
no interface for it; see the table in `model-quirks.md`.  The Ethernet model is a one-port bridge, not a
switch -- see `model-quirks.md`; serial-only bring-up runs without `-netdev`.

With a backend attached, only that port's carrier follows the host; the other
PHYs keep the board's link state, so RouterBOOT 7.18's switch self-test costs
about two seconds instead of thirty.  Two consequences for netinstall:
start the netinstall side before pressing Ctrl+E (the booter asks for its
address immediately and gives up after ~30 s of retries), and if a harness
depends on the old timing, `eth-empty-sockets=on` restores the previous link
model exactly.

## Documentation

- `../../machines.md` — the machine source layout conventions (blocks,
  interface headers, the move recipe); `ipq4019` is the worked example.
- `model-quirks.md` — emulator gaps and deliberate deviations, including the
  boot-chain handover and what is not modelled.
- `boot-and-storage.md` — the boot stages, the die model and the QPIC NAND
  layout.

## Tests

`tests/arm/ipq4019/` holds payload sources (`payloads/`) and scenario scripts
(`scenarios/`).  The scenarios drive the built binary:

```sh
tests/arm/ipq4019/scenarios/board-matrix.sh
tests/arm/ipq4019/scenarios/netdev-boot.sh
```

`netdev-boot.sh` boots the same dump with and without a `-netdev` and compares
the time to RouterBOOT's menu: attaching a backend must not cost the guest a
port's autonegotiation timeout (see the link bullet in `model-quirks.md`).
