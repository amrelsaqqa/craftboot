/*
 * MT7621A (MIPS 1004Kc) data cache model.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * QEMU has no cache model: KSEG0 (cached) and KSEG1 (uncached) both read and
 * write the same RAM.  On silicon they do not.  A store through KSEG1 (the
 * DMA aliases, 0xA0000000|p) goes straight to memory and does not update the
 * copy of that line that the cache holds from earlier KSEG0 traffic.
 *
 * That difference is observable in the firmware this machine runs.  Breed's
 * DMA wrapper allocates a buffer, rounds the pointer up to the cache line size
 * and clears n = size - 1 + 2*line bytes from the rounded pointer *through the
 * uncached alias*.  When the rounded pointer is not line aligned the clear
 * runs a few bytes past the allocation, into the next chunk's size field -
 * which the allocator wrote through KSEG0 moments earlier.  On hardware the
 * cache still returns the old size, so the next malloc finds a valid block and
 * the boot continues; without a cache model the zero is immediately visible,
 * the allocator sees a zero-sized block and gives up ("unable to allocate
 * fifos").
 *
 * Geometry is the 1004Kc's L1D (32 KiB, 4-way, line size from Config1.Dl).
 * The cache is write-through, because the firmware writes relocated code
 * through KSEG0 and executes it without ever issuing a cache or synci
 * instruction - stores have to reach memory for instruction fetch to work.
 * Reads come from the line once it is resident, which is what makes an
 * uncached write leave a stale copy behind, exactly as on the board.
 *
 * Cached pages are forced through the TCG slow path, where
 * mt7621_dcache_access() serves the data access from here instead of RAM;
 * uncached pages and device accesses never reach it.  `cache` instructions are
 * applied through mt7621_dcache_cache_op() and synci through
 * mt7621_dcache_cache_op(type=data, op=hit writeback invalidate).
 */

#include "qemu/osdep.h"
#include "qemu/units.h"
#include "hw/core/cpu.h"
#include "exec/cpu-dcache.h"
#include "exec/mips-dcache.h"
#include "exec/cputlb.h"
#include "system/memory.h"
#include "mt7621.h"

/* 1004Kc L1 D-cache: 32 KiB, 4-way. */
#define MT7621_DCACHE_BYTES   (32 * KiB)
#define MT7621_DCACHE_WAYS    4
#define MT7621_DCACHE_MAXLINE 64

#define KSEG0_BASE 0x80000000u
#define KSEG2_BASE 0xc0000000u

/* implemented in target/mips; declared here so the machine can ask */
bool mips_mapping_is_cacheable(CPUMIPSState *env, target_ulong address,
                               MMUAccessType access_type, int mmu_idx);

static MT7621State *dcache_state;

/*
 * One cache table describes one CPU.  RouterOS brings up four TCs and a load
 * on one core could be served a line, or a stale copy, that another core's
 * cache holds -- that is how a return address came back as zeros.  The model
 * is a bootloader shim, so it is retired at the kernel hand-off (or as soon
 * as a secondary runs, for a bootloader that starts one).  The retirement
 * lasts for one boot only -- a reset hands the CPU to a different guest.
 */
static bool dcache_baseline;
static bool dcache_trace;

static MT7621DLine *dcache_lookup(MT7621State *s, hwaddr pa, bool *hit)
{
    unsigned shift = s->dcache.line_shift;
    unsigned set = (pa >> shift) % s->dcache.nsets;
    MT7621DLine *line = &s->dcache.lines[set * MT7621_DCACHE_WAYS];
    uint64_t tag = pa >> shift;
    int i;

    for (i = 0; i < MT7621_DCACHE_WAYS; i++) {
        if (line[i].valid && line[i].tag == tag) {
            *hit = true;
            return &line[i];
        }
    }
    *hit = false;
    return line;
}

static void dcache_writeback(MT7621State *s, MT7621DLine *line)
{
    if (line->valid && line->dirty) {
        address_space_write(&s->dcache.as, line->tag << s->dcache.line_shift,
                            MEMTXATTRS_UNSPECIFIED, line->data,
                            s->dcache.line_size);
        line->dirty = false;
    }
}

static MT7621DLine *dcache_fill(MT7621State *s, hwaddr pa)
{
    unsigned shift = s->dcache.line_shift;
    unsigned set = (pa >> shift) % s->dcache.nsets;
    MT7621DLine *line = &s->dcache.lines[set * MT7621_DCACHE_WAYS];
    MT7621DLine *victim = &line[0];
    int i;

    for (i = 0; i < MT7621_DCACHE_WAYS; i++) {
        if (!line[i].valid) {
            victim = &line[i];
            break;
        }
        if (line[i].lru < victim->lru) {
            victim = &line[i];
        }
    }
    if (victim->valid) {
            dcache_writeback(s, victim);
    }
    victim->tag = pa >> shift;
    victim->valid = true;
    victim->dirty = false;
    address_space_read(&s->dcache.as, (pa >> shift) << shift,
                       MEMTXATTRS_UNSPECIFIED, victim->data,
                       s->dcache.line_size);
    return victim;
}

static uint8_t dcache_read_byte(MT7621State *s, hwaddr pa)
{
    bool hit;
    MT7621DLine *line = dcache_lookup(s, pa, &hit);

    if (!hit) {
        line = dcache_fill(s, pa);
    }
    line->lru = ++s->dcache.clock;
    return line->data[pa & (s->dcache.line_size - 1)];
}

/*
 * Write-through: the caller also sends the store to the next level.  This is
 * what the guest depends on - it writes relocated code through KSEG0 and
 * executes it without ever issuing a cache or synci instruction, so stores
 * must reach memory.  Reads still come from the line, which is why an
 * uncached write (the DMA clear) leaves the cached copy stale.
 */
static void dcache_store(MT7621State *s, hwaddr pa, uint8_t v)
{
    bool hit;
    MT7621DLine *line = dcache_lookup(s, pa, &hit);

    if (!hit) {
        line = dcache_fill(s, pa);
    }
    line->data[pa & (s->dcache.line_size - 1)] = v;
    line->dirty = false;
}

/*
 * Stop modelling *and* stop paying for it.  The hook also makes the MIPS TLB
 * force every cacheable access through the slow path, so leaving it installed
 * after the bootloader is done costs the guest three times its speed
 * (measured: 45 s to login instead of 14) while modelling nothing - and a
 * guest that slow takes long enough in a yaffs scan that its own 15 s
 * watchdog bites, which is how a reset ends up in the middle of a flash
 * write.
 *
 * The model is a bootloader shim: it exists because Breed's DMA allocator
 * mis-handles the hardware Dl=4 line size.  The machine retires it at the
 * kernel hand-off (mt7621.c), so the slow path is gone for the whole kernel,
 * not just from the first secondary-CPU access; a bootloader that starts a
 * second VP retires it here too.  A reset re-installs it for the next boot.
 */
void mt7621_dcache_retire(MT7621State *s)
{
    CPUState *cs = qemu_get_cpu(0);

    if (!s || !s->dcache.enabled) {
        return;
    }
    s->dcache.enabled = false;
    cpu_dcache_access_handler = NULL;
    mips_dcache_op = NULL;
    if (cs) {
        tlb_flush_all_cpus_synced(cs);
    }
    if (dcache_trace) {
        fprintf(stderr, "mt7621: L1 data cache model retired\n");
    }
}

/*
 * Slow-path data access hook.  Only called for data accesses to pages the
 * guest mapped as cacheable; the access may cross a line or a page, so it is
 * served byte by byte through the cache.
 */
static bool mt7621_dcache_access(CPUState *cs, vaddr addr, unsigned size,
                                 bool is_write, uint64_t *value)
{
    MT7621State *s = dcache_state;
    CPUMIPSState *env;
    hwaddr pa, p;
    uint64_t w = value ? *value : 0;
    uint64_t r = 0;
    unsigned done = 0, left = size;

    if (!s || !s->dcache.enabled || size > 8) {
        return false;
    }
    if (unlikely(cs->cpu_index != 0)) {
        /* Fallback: a bootloader that starts a second VP. */
        mt7621_dcache_retire(s);
        return false;
    }
    env = cpu_env(cs);
    if (!mips_mapping_is_cacheable(env, addr,
                                   is_write ? MMU_DATA_STORE : MMU_DATA_LOAD,
                                   0)) {
        return false;
    }
    if (addr >= KSEG0_BASE && addr < KSEG2_BASE) {
        /* kseg0/kseg1 are unmapped: the physical address is a mask */
        pa = addr & 0x1fffffff;
    } else {
        pa = cpu_get_phys_page_debug(cs, addr);
        if (pa == (hwaddr)-1) {
            return false;
        }
    }

    /* Accesses may span a line; MIPS is little endian. */
    p = pa;
    while (left) {
        unsigned line_off = p & (s->dcache.line_size - 1);
        unsigned n = MIN(left, s->dcache.line_size - line_off);
        bool hit;
        MT7621DLine *line = dcache_lookup(s, p, &hit);
        unsigned k;

        if (!hit) {
            line = dcache_fill(s, p);
        }
        line->lru = ++s->dcache.clock;
        for (k = 0; k < n; k++) {
            if (is_write) {
                line->data[line_off + k] = (uint8_t)(w >> ((done + k) * 8));
            } else {
                r |= (uint64_t)line->data[line_off + k] << ((done + k) * 8);
            }
        }
        p += n;
        left -= n;
        done += n;
    }
    /*
     * Write-through: the store also reaches the next level.  The guest writes
     * relocated code through KSEG0 and executes it without a cache or synci
     * instruction, so stores must be visible to instruction fetch.  Reads come
     * from the line, which is why the uncached DMA clear leaves it stale.
     */
    if (is_write) {
        address_space_write(&s->dcache.as, pa, MEMTXATTRS_UNSPECIFIED,
                            &w, done);
    } else {
        *value = r;
    }
    return true;
}

void mt7621_dcache_invalidate_line(MT7621State *s, hwaddr pa)
{
    bool hit;
    MT7621DLine *line = dcache_lookup(s, pa, &hit);

    if (hit) {
        line->valid = false;
        line->dirty = false;
    }
}

void mt7621_dcache_writeback_line(MT7621State *s, hwaddr pa)
{
    bool hit;
    MT7621DLine *line = dcache_lookup(s, pa, &hit);

    if (hit) {
        dcache_writeback(s, line);
    }
}

void mt7621_dcache_invalidate_set(MT7621State *s, unsigned set)
{
    MT7621DLine *line = &s->dcache.lines[set * MT7621_DCACHE_WAYS];
    int i;

    for (i = 0; i < MT7621_DCACHE_WAYS; i++) {
        line[i].valid = false;
        line[i].dirty = false;
    }
}

void mt7621_dcache_flush_all(MT7621State *s, bool invalidate)
{
    unsigned n = s->dcache.nsets * MT7621_DCACHE_WAYS;
    unsigned i;

    for (i = 0; i < n; i++) {
        dcache_writeback(s, &s->dcache.lines[i]);
        if (invalidate) {
            s->dcache.lines[i].valid = false;
        }
    }
}

/*
 * Apply a `cache` instruction to the data side.  Called from target/mips.
 * Index operations select a set by address; hit operations take a virtual
 * address, translated here to the physical line the cache is tagged with.
 */
void mt7621_dcache_cache_op(CPUState *cs, vaddr addr, unsigned type,
                            unsigned op)
{
    MT7621State *s = dcache_state;

    if (!s || !s->dcache.enabled) {
        return;
    }
    if (type == 0) {
        /* primary instruction cache: the icache shadow owns that side */
        return;
    }
    if (op <= 3) {
        /* index invalidate / index store tag initialise the cache */
        if (op == 1) {
            return;             /* index load tag: nothing reads tags back */
        }
        mt7621_dcache_invalidate_set(s, (addr >> s->dcache.line_shift) %
                                        s->dcache.nsets);
        return;
    }

    hwaddr pa = cpu_get_phys_page_debug(cs, addr);

    if (pa == (hwaddr)-1) {
        return;
    }
    switch (op) {
    case 4:                     /* hit invalidate */
        mt7621_dcache_invalidate_line(s, pa);
        break;
    case 5:                     /* hit writeback invalidate */
        mt7621_dcache_writeback_line(s, pa);
        mt7621_dcache_invalidate_line(s, pa);
        break;
    case 6:                     /* hit writeback */
        mt7621_dcache_writeback_line(s, pa);
        break;
    default:
        break;
    }
}

/*
 * (Re)configure the cache from the CPU's Config1, so the geometry follows the
 * Dl the machine presents: Dl=2 -> 8-byte lines, Dl=4 -> 32 like the board.
 */
void mt7621_dcache_reset(MT7621State *s)
{
    CPUState *cs = qemu_get_cpu(0);
    unsigned dl, line;

    if (!cs || !s->dcache.lines) {
        return;
    }
    /* The retirement is per boot, not per machine. */
    s->dcache.enabled = dcache_baseline;
    if (s->dcache.enabled) {
        /* A retired boot dropped the hooks; re-install them. */
        cpu_dcache_access_handler = mt7621_dcache_access;
        mips_dcache_op = mt7621_dcache_cache_op;
        /*
         * The previous guest filled TLBs after the model was retired, and
         * those entries do not carry TLB_FORCE_SLOW.  QEMU preserves
         * CPUMIPSState.tlb across a CPU reset, so without this flush the
         * re-installed model is bypassed by every entry the old guest left
         * behind - Breed then hangs in its NAND bad-block scan on a warm
         * reboot because it maintains the hardware Dl=4 cache that the
         * model is supposed to be describing.
         */
        tlb_flush_all_cpus_synced(cs);
    }
    dl = (cpu_env(cs)->CP0_Config1 >> 10) & 7;
    line = 1u << (dl + 1);      /* Breed's encoding: Dl=2 -> 8, Dl=4 -> 32 */
    if (line < 4 || line > MT7621_DCACHE_MAXLINE) {
        line = 32;
    }
    s->dcache.line_size = line;
    s->dcache.line_shift = ctz32(line);
    s->dcache.nsets = MT7621_DCACHE_BYTES / (line * MT7621_DCACHE_WAYS);
    mt7621_dcache_flush_all(s, true);
}

void mt7621_dcache_init(MT7621State *s)
{
    /*
     * Installed for the bootloader: the machine reports the hardware Dl=4,
     * and this model is what makes an unmaintained bootloader survive that
     * line size.  It is retired at the kernel hand-off (mt7621.c) so the
     * forced slow path does not tax the kernel.  MT7621_DCACHE=0 keeps the
     * bare-TCG baseline for A/B.
     */
    if (getenv("MT7621_DCACHE") && !mt7621_flag("MT7621_DCACHE")) {
        return;
    }
    dcache_state = s;
    dcache_trace = getenv("MT7621_STALETRACE") != NULL;
    dcache_baseline = true;
    s->dcache.lines = g_new0(MT7621DLine, MT7621_DCACHE_BYTES / 4);
    s->dcache.enabled = true;
    s->dcache.line_size = 32;
    s->dcache.line_shift = 5;
    s->dcache.nsets = MT7621_DCACHE_BYTES / (32 * MT7621_DCACHE_WAYS);

    /* DRAM as its own address space: fills and writebacks bypass the CPU. */
    address_space_init(&s->dcache.as, &s->ram, "mt7621-dcache-ram");
    cpu_dcache_access_handler = mt7621_dcache_access;
    mips_dcache_op = mt7621_dcache_cache_op;
    fprintf(stderr, "mt7621: L1 data cache model enabled\n");
}
