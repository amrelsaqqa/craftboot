/*
 * MediaTek MT7621 -- MSDC (SD/MMC host controller) at 0x1e130000.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * The board has no SD slot, but RouterOS loads its vendor `mtk_sd` driver on
 * every boot and the driver probes the controller unconditionally.  With the
 * block unmodelled the reads land in the model's DDR alias window (a 256 MiB
 * alias at 0x10000000, there so Breed can measure the DRAM size), where the
 * untouched pages read as zero -- with a RAM size that has no alias they would
 * be unassigned space, which also reads as zero.  Either way
 * `msdc_set_mclk()` polls MSDC_CFG for the clock-stable bit in a tight loop
 * with no timeout:
 *
 *     do { cfg = readl(MSDC_CFG); } while (!(cfg & MSDC_CFG_CKSTB));
 *
 * A CPU that never leaves that loop never schedules, so the soft-lockup
 * watchdog panics about 22 s later ("softlockup: hung tasks") -- the failure
 * that looked like an SMP bug in the 7.25 bring-up.
 *
 * What a card-less board answers:
 *
 *   MSDC_CFG (0x00)  the written value, with the clock marked stable and the
 *                    soft-reset bit self-clearing.  MSDC_CFG_CKSTB is bit 7 on
 *                    this block (the driver tests 0x80), and CKDIV occupies
 *                    bits 15:8, which the driver reads-modify-writes.
 *   MSDC_PS  (0x08)  bit 1 (CDSTS) set: the detect input is active low, and
 *                    msdc_ops_get_cd() inverts it, so this reads as "no card"
 *                    and the MMC core never issues a command.
 *
 * Everything else is a plain register file: writes are latched and read back,
 * no interrupt is ever raised, and no command completes.  That is enough for
 * the driver to load, find an empty slot and leave the rest of the boot alone.
 */
#include "qemu/osdep.h"
#include "mt7621.h"

#define MT7621_MSDC_BASE        0x1e130000
#define MT7621_MSDC_SIZE        0x4000

#define MSDC_CFG                0x00
#define MSDC_CFG_RST            (1u << 2)
#define MSDC_CFG_CKSTB          (1u << 7)

#define MSDC_PS                 0x08
#define MSDC_PS_CDSTS           (1u << 1)   /* 1 = no card (active-low input) */

#define MSDC_FIFOCS             0x14
#define MSDC_FIFOCS_CLR         (1u << 31)  /* flush request: self-clearing */

static bool msdc_log;

static uint64_t mt7621_msdc_read(void *opaque, hwaddr addr, unsigned size)
{
    MT7621State *s = opaque;
    hwaddr off = addr & (MT7621_MSDC_SIZE - 1);
    unsigned shift = (off & 3) * 8;
    uint32_t val;

    val = s->msdc_regs[(off & ~3) >> 2];

    switch (off & ~3) {
    case MSDC_CFG:
        /*
         * The controller completes the soft reset at once and reports the
         * clock as stable as soon as the divider is written; a guest that
         * writes RST bit 2 must not see it stay set.
         */
        val = (val & ~MSDC_CFG_RST) | MSDC_CFG_CKSTB;
        break;
    case MSDC_PS:
        val = MSDC_PS_CDSTS;
        break;
    case MSDC_FIFOCS:
        /*
         * msdc_init_hw() writes CLR and polls until it reads back clear.
         * Latching the request makes that loop run its full retry budget
         * (3000-odd iterations on the guest's clock) before giving up.
         */
        val &= ~MSDC_FIFOCS_CLR;
        break;
    default:
        break;
    }

    val >>= shift;
    if (size < 4) {
        val &= (1u << (size * 8)) - 1;
    }

    if (msdc_log) {
        fprintf(stderr, "mt7621: msdc read  %03" HWADDR_PRIx " size=%u -> %08x\n",
                off, size, val);
    }
    return val;
}

static void mt7621_msdc_write(void *opaque, hwaddr addr, uint64_t value,
                              unsigned size)
{
    MT7621State *s = opaque;
    hwaddr off = addr & (MT7621_MSDC_SIZE - 1);
    unsigned shift = (off & 3) * 8;
    uint32_t reg = (off & ~3) >> 2;
    uint32_t mask = size < 4 ? ((1u << (size * 8)) - 1) : 0xffffffffu;

    if (msdc_log) {
        fprintf(stderr, "mt7621: msdc write %03" HWADDR_PRIx " size=%u <- %08"
                PRIx64 "\n", off, size, value);
    }
    if ((off & ~3) == MSDC_PS) {
        return;                 /* pad status is an input register */
    }
    s->msdc_regs[reg] = (s->msdc_regs[reg] & ~(mask << shift)) |
                        (((uint32_t)value & mask) << shift);
}

static const MemoryRegionOps mt7621_msdc_ops = {
    .read = mt7621_msdc_read,
    .write = mt7621_msdc_write,
    .endianness = DEVICE_NATIVE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

void mt7621_msdc_reset(MT7621State *s)
{
    memset(s->msdc_regs, 0, sizeof(s->msdc_regs));
    /* Empty slot: the detect status reads high (active low). */
    s->msdc_regs[MSDC_PS / 4] = MSDC_PS_CDSTS;
}

void mt7621_msdc_init(MT7621State *s)
{
    mt7621_msdc_reset(s);
    msdc_log = mt7621_flag("MT7621_MSDCLOG");

    memory_region_init_io(&s->msdc, NULL, &mt7621_msdc_ops, s,
                          "mt7621.msdc", MT7621_MSDC_SIZE);
    /*
     * Outside the 1 MiB peripheral container (which ends at 0x1e100000), so
     * it is mapped to system memory directly, as the frame engine is.
     */
    memory_region_add_subregion(get_system_memory(), MT7621_MSDC_BASE,
                                &s->msdc);
}
