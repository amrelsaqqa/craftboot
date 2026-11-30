/*
 * MediaTek MT7621 -- the system-controller watchdog (timer 1 of the Ralink
 * timer block at 0x1e000100).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "mt7621.h"

#define MT7621_WDT_OFF          0x100
#define MT7621_WDT_SIZE         0x100
#define WDT_TMRSTAT             0x00
#define WDT_TMR1CTL             0x20
#define WDT_TMR1LOAD            0x24
#define WDT_TMRSTAT_RESTART     (1u << 9)
#define WDT_TMR1CTL_ENABLE      (1u << 7)

/*
 * Watchdog reset: the timer block is cleared and any armed bark is dropped,
 * so a reboot cannot inherit the previous boot's countdown.  SYS_RSTSTAT is
 * handled by mt7621_sysctl_defaults(), which runs before this and latches the
 * recorded cause.
 */
void mt7621_wdt_reset(MT7621State *s)
{
    if (getenv("MT7621_RSTLOG")) {
        fprintf(stderr, "wdt reset: pending=%d ctl=%08x load=%08x cause=%d\n",
                s->wdt_timer ? timer_pending(s->wdt_timer) : -1,
                s->sysctl_regs[(MT7621_WDT_OFF + WDT_TMR1CTL) / 4],
                s->sysctl_regs[(MT7621_WDT_OFF + WDT_TMR1LOAD) / 4],
                s->wdt_rst_cause);
    }
    if (s->wdt_timer) {
        timer_del(s->wdt_timer);
    }
    memset(&s->sysctl_regs[MT7621_WDT_OFF / 4], 0, MT7621_WDT_SIZE);
    s->wdt_rst_cause = false;
}

static void mt7621_wdt_arm(MT7621State *s)
{
    uint32_t ctl = s->sysctl_regs[(MT7621_WDT_OFF + WDT_TMR1CTL) / 4];
    uint32_t load = s->sysctl_regs[(MT7621_WDT_OFF + WDT_TMR1LOAD) / 4];
    uint32_t prescale = (ctl >> 16) & 0xffff;
    int64_t ns;

    if (!(ctl & WDT_TMR1CTL_ENABLE) || load == 0) {
        timer_del(s->wdt_timer);
        return;
    }
    if (prescale == 0) {
        prescale = 1;
    }
    ns = (int64_t)load * prescale * 1000;      /* ticks of prescale usec */
    /* test hook: force a short bark to exercise the reset path */
    if (getenv("MT7621_WDT_TEST_MS")) {
        ns = strtoull(getenv("MT7621_WDT_TEST_MS"), NULL, 0) * 1000000LL;
    }
    timer_mod(s->wdt_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + ns);
    if (getenv("MT7621_WDTLOG")) {
        fprintf(stderr, "wdt: arm t=%lldms ctl=%08x load=%08x prescale=%u "
                "ns=%lld\n",
                (long long)(qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) / 1000000),
                ctl, load, prescale, (long long)ns);
    }
}

static void mt7621_wdt_expire(void *opaque)
{
    MT7621State *s = opaque;

    /*
     * The watchdog resets the SoC when it is enabled and the guest stops
     * petting it - that is the hardware contract, and RouterOS relies on it:
     * /system reboot stops petting and waits for the board to reset.  The
     * installed system pets every 4 s with a 15 s timeout (MT7621_WDTLOG), so
     * a healthy guest never trips it.
     */
    /*
     * A bark means the guest stopped petting for a full period.  Record what
     * the CPUs were doing: a halted CPU that no interrupt ever wakes looks
     * exactly like this, and so does a task that simply blocked.
     */
    if (!getenv("MT7621_QUIET")) {
        int i;

        for (i = 0; i < MT7621_MAX_CPUS; i++) {
            CPUState *cs = qemu_get_cpu(i);

            if (!cs) {
                continue;
            }
            CPUMIPSState *env = cpu_env(cs);

            fprintf(stderr, "mt7621: wdt bark: cpu%d halted=%d irq=0x%x "
                    "pc=%08x ra=%08x count=%08x compare=%08x status=%08x\n",
                    i, cs->halted, cs->interrupt_request,
                    (unsigned)env->active_tc.PC,
                    (unsigned)env->active_tc.gpr[31],
                    (unsigned)env->CP0_Count,
                    (unsigned)env->CP0_Compare,
                    (unsigned)env->CP0_Status);
        }
        if (s->gic) {
            MIPSGICState *gic = MIPS_GIC(s->gic);
            MIPSGICTimerState *gt = gic->gic_timer;

            if (gt) {
                uint64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
                uint64_t freq = mips_gictimer_get_freq(gt);
                uint64_t cnt = gt->countstop ? gt->sh_counter :
                    gt->sh_counter + muldiv64(now, freq,
                                              NANOSECONDS_PER_SECOND);

                for (i = 0; i < gt->num_vps && i < MT7621_MAX_CPUS; i++) {
                    int64_t left = (int64_t)(gt->vptimers[i].compare - cnt);

                    fprintf(stderr, "mt7621: timer vp%d pending=%d compare=%016"
                            PRIx64 " cnt=%016" PRIx64 " left=%" PRId64 "us "
                            "mask=%08x tmap=%08x pend=%08x\n",
                            i, timer_pending(gt->vptimers[i].qtimer),
                            gt->vptimers[i].compare, cnt,
                            left * 1000000 / (int64_t)freq,
                            gic->vps[i].mask, gic->vps[i].timer_map,
                            gic->vps[i].pend);
                }
            }
        }
    }
    warn_report("mt7621: watchdog expired at t=%lldms, resetting",
                (long long)(qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) / 1000000));
    s->wdt_rst_cause = true;
    {
        mt7621_eth_quiesce(s);
        qemu_system_reset_request(SHUTDOWN_CAUSE_GUEST_RESET);
    }
}

static uint64_t mt7621_wdt_read(void *opaque, hwaddr addr, unsigned size)
{
    MT7621State *s = opaque;
    uint32_t off = addr & (MT7621_WDT_SIZE - 1);
    uint32_t val = s->sysctl_regs[(MT7621_WDT_OFF + (off & ~3u)) >> 2];

    /*
     * The block is 32-bit oriented, but the SoC answers byte and halfword
     * loads, and RouterOS 7.25 uses one: its watchdog driver reads TMR1CTL
     * with an lhu, or-s the enable bit in and writes the word back.  Not
     * shifting here made that lhu an invalid access, which the CPU reported
     * as a data bus error (ExcCode 7) and the kernel turned into a panic at
     * ~7 s into the boot -- the same shape mt7621_reg_read() handles for the
     * chip revision.
     */
    if (size < 4) {
        val >>= 8 * (off & 3);
    }

    if (mt7621_trace) {
        qemu_log_mask(LOG_UNIMP, "mt7621: wdt read  %03x -> %08x\n",
                      (unsigned)off, val);
    }
    return val;
}

static void mt7621_wdt_write(void *opaque, hwaddr addr, uint64_t val,
                             unsigned size)
{
    MT7621State *s = opaque;
    uint32_t off = addr & (MT7621_WDT_SIZE - 1);
    uint32_t idx = (MT7621_WDT_OFF + (off & ~3u)) >> 2;
    uint32_t word;

    if (mt7621_trace) {
        qemu_log_mask(LOG_UNIMP, "mt7621: wdt write %03x <- %08x\n",
                      (unsigned)off, (uint32_t)val);
    }
    if (getenv("MT7621_WDTLOG")) {
        fprintf(stderr, "wdt: write %03x <- %08x (pc=%08x)\n",
                (unsigned)off, (uint32_t)val,
                s->cpu ? (uint32_t)s->cpu->env.active_tc.PC : 0);
    }
    if (size < 4) {
        /* merge a byte or halfword into the word the driver keeps there */
        unsigned shift = 8 * (off & 3);
        uint32_t mask = (1u << (8 * size)) - 1;

        word = (s->sysctl_regs[idx] & ~(mask << shift)) |
               (((uint32_t)val & mask) << shift);
    } else {
        word = (uint32_t)val;
    }
    s->sysctl_regs[idx] = word;

    switch (off & ~3u) {
    case WDT_TMRSTAT:
        if (val & WDT_TMRSTAT_RESTART) {
            mt7621_wdt_arm(s);
        }
        break;
    case WDT_TMR1CTL:
    case WDT_TMR1LOAD:
        mt7621_wdt_arm(s);
        break;
    }
}

static const MemoryRegionOps mt7621_wdt_ops = {
    .read = mt7621_wdt_read,
    .write = mt7621_wdt_write,
    .endianness = DEVICE_NATIVE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};


void mt7621_wdt_init(MT7621State *s)
{
    s->wdt_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, mt7621_wdt_expire, s);
    memory_region_init_io(&s->wdt, NULL, &mt7621_wdt_ops, s,
                          "mt7621.wdt", MT7621_WDT_SIZE);
    memory_region_add_subregion(&s->sysctl, MT7621_WDT_OFF, &s->wdt);
}
