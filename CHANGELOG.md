# Changelog

## v0.5.0 — 2026-12-01

A vendor image now installs, boots, logs in and survives reboots from SPI
on the MT7621 machines, Breed still boots on both NAND boards (B70 and LG
GAPM-7200), and the machine no longer resets itself under host load.  Most
of the release went into two defects that looked like guest bugs: a late GIC
VP deadline that the model dropped, and GIC state that survived a warm reset
and wedged the next guest in an interrupt it could never acknowledge.  A
vendor-image boot reaches its login prompt in 12-13 s (45 s at the start of the
cycle, 18.5 s after the cache model stopped taxing the kernel), and a B70 /
Linux 6.6 image reaches `br-lan` forwarding in 38.9 s.

### The vendor image and the MT7621 machine

- **Four vCPUs by default.**  The kernel's device tree declares the 1004Kc's
  2 cores x 2 TCs and brings all four up; the machine was creating QEMU's
  default single vCPU, so `smp_call_function_many()` waited for CPUs that
  never started and the hung-task watchdog panicked.  `default_cpus` is 4 now
  (`-smp` still overrides).
- **The watchdog block answers sub-word accesses.**  The vendor image reads TMR1CTL
  with an `lhu`, ORs in the enable bit and writes the word back; the block
  accepted 4-byte accesses only, so that load was a data bus error (ExcCode 7)
  and the kernel panicked ~7.7 s in, then failed to write RouterBOOT's soft
  config.  The ops now take 1..4 byte accesses with proper lane merging.
- **Page programs continue across the driver's 36-byte FIFO bursts.**
  `spi-mt7621` holds chip select and feeds a 256-byte page in 4+32 then 36+36
  byte windows; the model parsed every burst as a new command, executed the
  payload as opcodes and shifted the page by four bytes per burst.  A program
  now stays open across bursts until CS deasserts (or another command), with
  the first window's data half written at the command address.
- **A card-less SD/MMC host.**  The vendor image loads `mtk_sd` and spins on
  `MSDC_CFG` bit 7 (clock stable) until the watchdog panics; the model was
  missing, so an unassigned read returned zero.  The new 0x4000 register file
  reports CKSTB, CDSTS for an empty slot, self-clears the FIFO flush bit
  (otherwise `msdc_init_hw()` burns its whole retry budget) and never fakes a
  completion.
- **xHCI and IPPC are mapped as devices.**  They were added to the 1 MiB
  peripheral container at offsets outside its extent, so the block was
  unreachable and a read landed in the DDR alias.  Both windows are mapped at
  the device tree's addresses now, and HCSPARAMS1 has the spec field order
  (MaxSlots[7:0], MaxIntrs[15:8], MaxPorts[30:24]); the vendor image registers both
  roothubs and starts the controller.
- **The L1D model is the array-based generation again.**  A real 4-way
  write-through cache with data per line, fills and writebacks is what Breed
  needs at `Dl=4`; the tag-only "stale snapshot" generation broke its
  allocator.  The model retires on the first secondary-VP access (one table
  cannot describe four cores), re-arms on reset, and is retired at the kernel
  hand-off so a kernel - including a single-vCPU one - never pays the forced
  TLB slow path.

- **Breed's firmware upgrade writes NAND pages.**  The writer polls
  `NFI_FIFOSTA` (0x64) bit 14 before handing a word to `DATAW`; the model
  answered 0, so the upgrade stopped with "NFI core FIFO write operation
  timed out" before programming.  The register now reports the write stage
  ready.  The row width is derived from `nand_size / nand_stride` (two bytes
  for a 128 MiB / 2 KiB chip), so the writer's trailing address byte no
  longer turns page `0x8000` into `0xf8000` and silently skips the program.
  Verified with `flash erase` + `flash write verify` of 0x800 and 0x2000
  bytes on the 132 MiB die image.

### SPI NOR

- **The die is shared** (`targets/common/spi-nor.[ch]`): command decoding,
  address phases, status/WIP, page wrap, 4-byte address mode, RDID/RDUID,
  chip erase, driven one byte per SPI clock.  A machine supplies only its
  controller and its storage callbacks.  mt7621 is converted; ipq4019 still
  carries its own copy pending the three write-policy moves (write-enable
  gating, block protection, SR2 failure flags), which is the remaining step
  before the two machines cannot drift.
- **The mt7621 controller is modelled as the wire, not the bursts.**  The
  die sees a command byte, three address bytes (four for fast read), then
  read/program/status/RDID phases; a page program wraps inside its page and
  burst boundaries are invisible.  Legacy transfers (the booter and the
  netinstaller) are always self-contained; only a MOREBUF transfer can
  continue a chip-select session, so a stray `MORE_BUFMODE` cannot swallow a
  legacy command.
- **Persistence semantics.**  `MT7621_FLASH_SAVE` now loads an existing image
  at start (it mirrors the ARM machine's backing store) and writes changes
  out; an install survives a cold start instead of only a warm reset.
- **Diagnostics left the hot path.**  The per-byte `getenv` in both machines'
  SPI layers is resolved once, and the ARM write path defers its `pwrite`s to
  a dirty range flushed per command (a 16 MiB image used to cost sixteen
  million syscalls).

### Timers, watchdog and reset

- **A late GIC VP deadline is delivered once.**  The 64-bit compare path
  disarmed any deadline at or behind the counter.  Linux's `gic_next_event()`
  verifies its arm with a 32-bit signed comparison, so a vCPU descheduled for
  2.44 s of ticks reports success while the deadline is already behind; the
  VP then had no event, the guest stopped petting the watchdog, and the reset
  landed in the middle of a flash write.  The model delivers the missed
  deadline at the next main-loop pass and remembers the delivered compare so
  the ISR's same-value ack cannot re-fire it.  32-bit counter mode keeps its
  wrap semantics.  Measured on the installed image under a 20-hog host load:
  bark at 79.1 s before, zero barks in 150 s after, with the frozen `vp1`
  (`pending=0`, compare 11.37 s behind) visible in the bark dump.
- **GIC state no longer survives a warm reset.**  `gic_reset()` stored only
  `COMPARE_LO = 0xffffffff` and left the previous guest's high half, so
  `0xN_ffffffff` was armed instead of the all-ones "not programmed"
  sentinel; its expiry held local 1 pending, `compare_map` routed it to IP2,
  and Breed (which never acknowledges that line) spun in an interrupt/`eret`
  loop - the LG board stalled at `NAND: Scanning for bad blocks` on every
  warm reboot.  The reset now writes `COMPARE_HI = 0` first, resets
  `GIC_VPE_TIMER_MAP`, re-evaluates every CPU input pin after clearing
  pending, clears the gictimer `delivered` marker, cancels every CPU's stale
  CP0 QEMU timer, and flushes the TLBs when the L1D model is re-armed.
- **The 1004Kc GIC counter is 64-bit and its per-VP compare is 64-bit.**
  `GIC_SH_CONFIG.COUNTERBITS` is a machine property (`counter-bits=8`), the
  compare HI register is readable/writable, and the timer follows the counter
  width.  `MT7621_GIC_FREQ` remains an experiment knob; the default is the
  board's 880 MHz.
- **The watchdog always resets when the guest stops petting.**  The
  `MT7621_NO_WDT_RESET` / `MT7621_NO_RESET` holds are gone; `/system reboot`
  can rely on the hardware contract again.  The bark dump now prints every
  CPU's CP0 Count/Compare/Status and every VP's pending compare, which is what
  made the frozen VP visible in one run instead of looking like a guest
  stall.

### ipq4019 Ethernet

- **Attaching a netdev no longer delays the boot.**  Every PHY except the
  bridged one read link down, and RouterBOOT polls PHY register 0x11 bit 10
  about a hundred times at ~71 ms per port while it self-tests the switch, so
  four empty sockets held the menu for 30 s (and stretched the etherboot
  window to ~150 s).  Panel link state is board data now (`eth-ports` or the
  preset); only the port the backend sits behind follows the host's carrier,
  and `eth-empty-sockets=on` restores the old model.
- **Port numbering matches both guests.**  The default bridge port was 5, the
  reference device tree's `lan1`, which is not an interface on the front
  panels (the vendor image's ether1..ether5 are DSA tags 0..4), so its LAN
  never saw the host's frames.  The default is 2 now (vendor-image ether3,
  OpenWrt lan4, RouterBOOT netinstall), and the tag -> interface map is
  documented.
- **A flooded frame keeps its DSA egress bitmap.**  A guest sends one copy
  per egress port, each with a single bit in the bitmap; sending every copy
  "because there is only one wire" put five identical requests on it, and
  netinstall-cli answered each with a fresh key ("key was rejected") while
  the agent kept broadcasting.  The bitmap is enforced again, and
  `QEMU_IPQ_EDMA_LOG=1` prints the first frames' bitmaps and the refused ones.
- **Test:** `tests/arm/ipq4019/scenarios/netdev-boot.sh` asserts that
  attaching a netdev does not delay the menu.

### Build, tests and documentation

- **Machine destinations are derived from the machine name.**  A source no
  longer states where it lands; `tools/machine-dest.sh` derives
  `hw/<arch>/<machine>.c` for the machine file and
  `hw/<arch>/<machine>/<file>` for modules, so two machines can share a
  basename without overwriting and a machine cannot be pointed at another's
  directory.  `tools/machine-copy.sh` is the only copier, and
  `tests/build-layout.sh` pins the rule (unit cases, duplicate refusal,
  uniqueness across the real trees).
- **The patch series is exported from the tree that builds and passes.**
  `make check-patches` applies all target and machine patches to a pristine
  v10.2.2, and a clean `prep` + `build` reproduces the tested binary; the
  stale-hook generation that made a clean build lose the cache model cannot
  come back silently.
- **`net-ping.sh`** accepts both kernel bridge-up messages, reports the
  boot-to-bridge time, enforces `READY_BUDGET=40` by default, fails early if
  QEMU dies, and kills only the QEMU it started (never `pkill` by binary
  name).
- **Documentation**: `model-quirks.md` §19 (vendor-image bring-up, the SD controller
  behind the panic, the warm-reset re-arm), §19.7/§19.7a (the SPI rebuild and
  the two cache generations), §20 (the late VP deadline, with the evidence
  that the earlier "half the expiries" reading was wrong) and §21 (the LG
  warm reboot); `docs/machines.md` records the derived-destination rule and
  the `clean` / `prep` cycle.

### Removed

`MT7621_NO_SYSTICK`, `MT7621_NO_CMGIC`, `MT7621_VPS`,
`MT7621_NO_WDT_RESET`, `MT7621_NO_RESET` and `MT7621_GICTIMER_LEGACY`.
They were A/B or hold knobs for defects that are now fixed; the watchdog,
the CM GIC advertisement and the 2-VPs-per-core topology are unconditional.

### Known limits

- Host load still stretches guest time: the 40 s bridge budget is met at
  38.9 s with an otherwise idle host, and a heavy host can starve the vCPUs
  (18.6 s for the same userspace phase with three guests sharing it).
- The NFI ECC engine remains a stub (images written in the emulator carry
  `0xff` ECC and are emulator-only).
- The ipq4019 SPI write path is compile-verified only (there is no ipq4019
  dump on this machine to boot-test a write); the Ethernet changes above are
  covered by `netdev-boot.sh`.

## v0.4.0 — 2026-11-22

The MT7621 machine now runs the *installed* system end to end: netinstall over
the tapped PHY, the installed vendor image booting from the NAND die image, and
repeated reboots (including `/system reboot` through the watchdog) without
panics or lost state.  The 1004Kc is modelled as what it is (two cores, two VPs
each), the SoC resets completely instead of inheriting latched state from the
boot it replaced, and the NAND path is modelled closely enough to serve a real
yaffs filesystem - which is what made the last class of failures visible.

### Added

- **1004Kc multi-threading bring-up** (2 cores x 2 VPs, `{2,2} total 4`):
  `VPECONTROL.TARGTC` is core-local, the MTTR/MFTR gate asks whether the TC
  exists in the processor, `DVPE`/`EVPE` is per processor, `CPC_Cx_CONFIG.PVPE`
  and `MVPConf0.PVPE` agree with the topology, `GCR_CL_ID`/`GCR_CL_COHERENCE`
  are per core, and per-VP reset state is modelled.
- **CP0 count/compare routed through the GIC** on CM parts: the compare is the
  VP-local `GIC_LOCAL_INT_TIMER` (2), latched in `GIC_VP_PEND` and forwarded only
  when the VP mask bit and `GIC_VPE_TIMER_MAP` allow it.  `GIC_VPE_CTL` reports
  `TIMER_ROUTABLE`, so a guest that registers the r4k clockevent gets the GIC
  path the model implements instead of CPU pin 7.
- **NAND: per-sector spare area** (`512 data + 16 spare` per sector, FDM 8 +
  ECC 8), the controller's raw and `AUTO_FMT` page address spaces, yaffs tag
  synthesis for dumps without spare (`MT7621_NAND_YAFFS`), a write-through
  backend (`MT7621_NAND_IMAGE`, `-drive if=none,id=nand`), and a medium snapshot
  at the first real reset (`MT7621_NAND_SNAP`).
- **NAND diagnostics**: `MT7621_TAGLOG`/`MT7621_TAGLOG_BOOT` (per-boot NFI read
  trace, so two boots of the same medium can be diffed), `MT7621_FDMLOG` (the
  tag bytes actually served to the guest, per row), `MT7621_NAND_WRLOG` with
  timestamps, `MT7621_NFIWLOG`, `MT7621_NFILOG`.
- **GIC diagnostics**: `MT7621_GICIRQLOG` reports per-source rates (`gicrate`),
  held-high levels (`giclevel`) and a filtered VP-local transition trace with
  the guest PC, mask/map and pending bits.
- **Ethernet**: the second (QDMA) RX ring and the hand-off latch, the engine is
  quiesced when the guest asks for a reset (so DMA cannot land in freed pages
  during the slow model reset), the bootloader's ring is refused once the kernel
  owns the engine, stale firmware interrupt status is discarded at the driver's
  first unmask, and `MT7621_TXDBG`/`MT7621_RXDBG`/`MT7621_MDIOLOG`/`QDMALOG`
  traces make the phases visible.
- **xHCI/IPPC** (`modules/usb.c`) wired into the build.

### Changed

- **A reset resets every controller, explicitly** - SYSCTL, MEMC, WDT, CM/CPC,
  NFI, SPI, ethernet (incl. the GIC line), xHCI/IPPC, EIP-93, systick, the L1D
  model and the per-boot bring-up latches.  Only DRAM, the flash media and the
  board's strapping properties survive, like the silicon.  `model-quirks.md`
  §17 has the table and the ordering rules.
- **Watchdog**: expiry now resets the SoC (the hardware contract the vendor image relies
  on for `/system reboot`); `MT7621_NO_WDT_RESET=1` turns it back into a warning.
  The armed bark is dropped on reset, so a reboot cannot inherit the previous
  boot's countdown.
- **Warm boot** skips the DDR-init stage and inherits the *trained* MEMC PLL, so
  the booter reports 880 MHz instead of decoding 440 MHz.
- **L1D model on by default at the hardware `Dl=4`** (32-byte lines); the GIC
  counter is clocked at the CPU rate the guest decodes from the PLL.
- CP0 compare writes tolerate the read-arm race (a fresh arm a few microseconds
  behind `Count` expires immediately instead of 2^32 ticks later).

### Fixed

- `irq 7: nobody cared` storm on guests that never route the local timer.
- RCU stalls / `epc=80017a80` hangs caused by unacknowledged VP-local interrupt
  state (and, separately, host starvation - see §18.3).
- `440 MHz` reported on warm boots.
- Netinstall instability: RX DMA into freed pages, a rewound RX index on
  `RX_EN 0->1`, a shadowed `GLO_CFG`, and stale TX/RX status firing `napi` on a
  zeroed `napi_struct`.
- The NAND warm-boot truncation (`chunks=415/416`, silent hang after
  `jumping to kernel code`): the loader now reports it (`INCOMPLETE`, missing
  chunk, `REFUSING: ELF tail missing`) and the *cause* was tracked to an
  offline image-injection page carrying another page's ECC (§18.1).

### Docs

- `model-quirks.md` §14 (topology and the four registers), §15 (compare routing),
  §16 (engine ownership and `GLO_CFG`), §17 (complete reset policy), §18 (the
  truncated-kernel case, its root cause in our offline tooling, and the model's
  ECC limitation).

### Known limits

- The NFI's ECC engine is a stub: `DECENUM` always reads clean, so the model
  cannot reject a page whose spare/ECC is inconsistent.  Images written *inside*
  the emulator therefore carry `0xff` ECC - fine for emulator tests, invalid on
  flash.  A BCH encoder/decoder for `512+8`-byte sectors (strength 4, 8 parity
  bytes) is the missing piece (§18.2).
- A loaded host starves the vCPUs; an RCU stall report from such a run is not a
  guest bug (§18.3).

## v0.3.0 — 2026-11-16

The MT7621 machine can now run the board's real cache geometry (`Config1.Dl=4`,
32-byte lines) instead of the `Dl=2` workaround it had been pinned to since the
board bring-up.

### Added

- **L1 data-cache model for the MT7621 (MIPS 1004Kc)**, opt-in with
  `MT7621_DCACHE=1`: 32 KiB, 4-way, LRU per set, line size from `Config1`,
  write-through.  There is one DRAM; the model tracks what the cache *holds*
  (residency) and keeps only the bytes an uncached store made stale, because a
  write-through resident line is otherwise bit-identical to memory.
  - uncached stores (the DMA aliases, `0xA0000000|p`) bypass the cache, as on
    silicon, and leave a stale copy behind when they hit a resident line;
  - loads are routed through the model only on pages that hold a stale line;
    everywhere else QEMU's own load path returns exactly what the hardware
    would;
  - `cache` instructions and `synci` drop lines; `sc` invalidates after the
    atomic.
  - Result: Breed boots this firmware at the hardware `Dl=4` — its DMA clear
    keeps the allocator's chunk header in the cache, so the following `malloc`
    finds a valid block instead of failing with "unable to allocate fifos".
- `MT7621DL`, `MT7621_CFGLOG` and `MT7621_EXCLOG` knobs for A/B testing line
  size, asserting what the guest sees, and logging exceptions (including DSP)
  with the instruction words.
- Test tooling: `tools/expect.py` (pass/fail from serial patterns, guest-time
  and stall budgets, serial socket so it can answer "press Enter"),
  `tools/mt7621-boot.sh` (the `base`/`dl4`/`cache`/`reboot` cases with their
  expectations), `tools/guest-peek.py`, `tools/fdt-mem.py`,
  `tools/dump-on-panic.py`, `tools/mipsel/mt7621/breed-dl-probe.sh`.
- The binaries report the CraftBoot build in `--version`:

  ```
  Built by CraftBoot v0.3.0
  QEMU emulator version 10.2.2
  Copyright (c) 2003-2025 Fabrice Bellard and the QEMU Project developers
  ```

  The version comes from `git describe --tags --match 'v[0-9]*'` at build time
  (`CRAFTBOOT_VERSION=...` overrides it), so nothing is hard-coded; the core
  change is a *global* patch (`patches/generic/`) and the include is
  conditional, so a QEMU built without the generated header prints what it
  always did.  That patch also silences QEMU's own `qemu-version.sh`: a
  CraftBoot tree is a fresh repository with no tags, so its `git describe`
  fails by design and used to print a `fatal: No names found` line into every
  build.

### Fixed

Three defects stood between the cache model and a working boot, all found by
instrumentation rather than theory:

- **Force-slow routing never worked.** `TLB_FORCE_SLOW` is `1 << 8` while
  `CPUTLBEntryFull.slow_flags[]` is `uint8_t`, so the request stored zero and
  no access was ever forced — the model only saw TLB misses.  It now travels in
  `MemTxAttrs` and is honoured when the TLB comparator is built.
- **Every cached store happened twice.** The model performed the store and
  invalidated translated blocks from inside the helper, so QEMU re-executed the
  instruction; that is what zeroed the chunk header the allocator had just
  written.  Stores are now handed back to QEMU.
- **KSEG1 looked cacheable.** Cacheability was decided from the address range,
  so Breed's DRAM probe (write through KSEG1, read back) measured 448 MiB on a
  256 MiB board, which aliases physical memory onto itself.  Cacheability now
  follows the actual mapping (`SegCtl` for kseg*, the TLB entry for useg).

Also: DRAM aliases are indexed by their wrapped physical address (a mirror
probe sees one line), and write-allocate on a store miss is kept because the
firmware demonstrates it — without it Breed fails at "unable to allocate
fifos" again.

### Changed

- The board **still reports `Dl=2` by default**; with `MT7621_DCACHE=1` it
  reports the hardware `Dl=4`.  Nothing changes for an ordinary boot.
- NAND: the ID probe is answered on CS0 only (fixes a duplicate `Flash:` line),
  and the part is per board (`lg-gapm7200` = ESMT `0xc8`), overridable with
  `-M mt7621,nand-id=...`.
- `lg-gapm7200` no longer registers the SPI controller; clocks report
  880/1200/220 MHz with a 40 MHz crystal like the real boards.
- Core carries **hooks only** (force-slow routing, the access handler being
  given the resolved physical address, the per-page slow hook, mapping
  cacheability).  No TCG code generation is patched.

### Performance

Measured on one pinned core, wall clock to `br-lan: link becomes ready`
(three runs each):

| | time |
|---|---|
| no cache model | 36.8–39.9 s |
| `MT7621_DCACHE=1` | 67.6–70.1 s |

i.e. ≈1.78×, and the whole difference is the per-store entry into QEMU's slow
path.  The model's own share is a 32-byte set, one SSE2 four-way tag compare
and one LRU stamp; several cheaper designs were built, measured and rejected
(an inline residency tracker in generated code: 85.5 s, and inexact without
true LRU), and they are documented in `docs/mipsel/mt7621/model-quirks.md` so
they are not rediscovered.

Correctness check over a boot: of 8584 reads served from stale snapshots, only
three differed from memory — Breed's two DMA buffers and one kernel read of a
DMA buffer before its invalidation, which is what the hardware returns too.

### Verified

- `Dl=4` + model: Breed → Linux → shell, `Memory: 249772K/262144K` (the right
  256 MiB), network up, `uptime`/`free` answer, no panics; a 900 s run held at
  the shell.
- `Dl=4` without the model fails at "unable to allocate fifos" — the defect the
  model exists to explain.
- `make TARGETS=mipsel,arm check-patches` applies both series cleanly on
  QEMU v10.2.2.

## v0.2.0 and earlier

See the git history; v0.2.0 was the state before the MT7621 cache work.
