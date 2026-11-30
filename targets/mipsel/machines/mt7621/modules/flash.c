/*
 * MediaTek MT7621 -- the SPI NOR controller (0x1e000b00) and the W25Q128FV
 * die behind it.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "mt7621.h"
#include "spi-nor.h"

/*
 * SPI NOR controller (0x1e000b00).  Register layout, per the Linux and
 * U-Boot drivers:
 *
 *   0x00 TRANS    bit 8 start, bit 16 busy, [3:0] command bytes,
 *                 bit 6 = capture a 4-byte RX word (RouterBOOT style)
 *   0x04 OPCODE   up to 4 command bytes, big-endian
 *   0x08 DATA0..  FIFO, little-endian bytes
 *   0x28 MASTER   clock select / more-buffer mode
 *   0x2c MOREBUF  command/MISO/MOSI bit counts (Linux style)
 *   0x38 POLAR    chip select (written 0 to deassert)
 *   0x3c SPACE    dummy clocks
 *
 * The flash itself is a Winbond W25Q128FV (EF 40 18), matching the ID in
 * the board's hard configuration.
 */
#define MT7621_SPI_OFF          0x00000b00
#define SPI_TRANS               0x00
#define SPI_OPCODE              0x04
#define SPI_DATA0               0x08
#define SPI_MASTER              0x28
#define SPI_MASTER_MORE_BUF     (1u << 2)   /* hold CS across transfers */
#define SPI_MOREBUF             0x2c
#define SPI_POLAR               0x38
#define SPI_SPACE               0x3c

#define SPI_TRANS_START         (1u << 8)
#define SPI_TRANS_BUSY          (1u << 16)
#define SPI_TRANS_RXWORD        (1u << 6)

static const uint8_t mt7621_spi_id[3] = { 0xef, 0x40, 0x18 };

/*
 * Diagnostics, resolved once.  These used to be getenv() calls in the
 * per-byte path, which on a 16 MiB netinstall is sixteen million lookups --
 * far more than the modelling itself.
 */
static bool nor_wrlog;
static bool nor_spilog;

/* MT7621_SPI_JEDEC=0xef4018: override the RDID bytes (identity probing). */
static void mt7621_spi_jedec(uint8_t out[3])
{
    const char *p = getenv("MT7621_SPI_JEDEC");
    unsigned long v;

    memcpy(out, mt7621_spi_id, 3);
    if (!p) {
        return;
    }
    v = strtoul(p, NULL, 0);
    out[0] = (v >> 16) & 0xff;
    out[1] = (v >> 8) & 0xff;
    out[2] = v & 0xff;
}

/*
 * The die's storage.  The machine owns the flash buffer; the shared die model
 * (targets/common/spi-nor.c) owns the command set, so a machine only has to
 * answer "read/write/erase this address".
 */
static uint8_t mt7621_nor_read(void *opaque, uint32_t addr)
{
    MT7621State *s = opaque;

    return (s->flash && addr < s->flash_size) ? s->flash[addr] : 0xff;
}

static void mt7621_nor_write(void *opaque, uint32_t addr, uint8_t val)
{
    MT7621State *s = opaque;

    if (!s->flash || addr >= s->flash_size) {
        return;
    }
    if (nor_wrlog) {
        static int budget = 16;

        if (s->flash[addr] != 0xff && budget-- > 0) {
            fprintf(stderr, "spi: program non-erased byte %06x (%02x <- %02x)\n",
                    addr, s->flash[addr], val);
        }
    }
    s->flash[addr] &= val;              /* NOR can only clear bits */
}

static void mt7621_nor_erase(void *opaque, uint32_t addr, uint32_t len)
{
    MT7621State *s = opaque;

    if (!s->flash) {
        return;
    }
    if (len == 0xffffffffu) {
        len = s->flash_size;            /* chip erase */
        addr = 0;
    }
    if (nor_wrlog) {
        fprintf(stderr, "spi: erase %06x len %06x\n", addr, len);
    }
    if ((uint64_t)addr + len <= s->flash_size) {
        memset(s->flash + addr, 0xff, len);
    }
}

static void mt7621_nor_command(void *opaque, uint8_t cmd)
{
    if (nor_wrlog) {
        fprintf(stderr, "spi: command %s (0x%02x)\n",
                spi_nor_die_cmd_name(cmd), cmd);
    }
}

static const SpiNorOps mt7621_nor_ops = {
    .read = mt7621_nor_read,
    .write = mt7621_nor_write,
    .erase = mt7621_nor_erase,
    .command = mt7621_nor_command,
};

/*
 * Does the controller hold chip select across transfers?  The Linux driver
 * asks for that explicitly (MASTER.MORE_BUFMODE) and then controls CS with
 * POLAR; the bootloader never sets the bit and expects the controller to
 * frame every transfer with its own chip-select pulse, so each transfer there
 * is a complete command.  Getting this wrong merges unrelated commands into
 * one stream -- a second RDID then reads as zeroes because the die is still
 * in the middle of the first reply.
 */
static bool mt7621_spi_holds_cs(MT7621State *s, bool morebuf)
{
    /*
     * Only the MOREBUF interface can continue a transfer.  The legacy one
     * (TRANS byte count, command word in OPCODE) always carries a complete
     * command, which is what the bootloader and RouterOS's netinstaller use,
     * so it is never a continuation even if MORE_BUFMODE was left set by
     * whoever drove the controller before them.
     */
    if (!morebuf) {
        return false;
    }
    return (s->spi_regs[SPI_MASTER / 4] & SPI_MASTER_MORE_BUF) != 0;
}

static void mt7621_spi_exec(MT7621State *s)
{
    uint32_t trans = s->spi_regs[SPI_TRANS / 4];
    uint32_t morebuf = s->spi_regs[SPI_MOREBUF / 4];
    uint32_t opcode = s->spi_regs[SPI_OPCODE / 4];
    uint8_t *fifo = (uint8_t *)&s->spi_regs[SPI_DATA0 / 4];
    uint8_t mosi[4 + 64];
    uint8_t miso[64];
    unsigned cmd_len, mosi_len, rx_len, total, clocks, i;

    if (morebuf) {
        cmd_len = ((morebuf >> 24) & 0x3f) / 8;
        mosi_len = (morebuf & 0x1ff) / 8;
        rx_len = ((morebuf >> 12) & 0x1ff) / 8;
    } else {
        /*
         * Legacy (non MOREBUF) mode, which RouterBOOT uses: TRANS[3:0] is the
         * total byte count, the command word packs the opcode in bits 7:0 and
         * the address MSB first from bit 31.
         */
        unsigned n = trans & 0xf;

        cmd_len = MIN(n, 4);
        mosi_len = n > 4 ? n - 4 : 0;
        rx_len = (trans >> 4) & 0xf;
    }
    cmd_len = MIN(cmd_len, 4);
    mosi_len = MIN(mosi_len, sizeof(mosi) - 4);
    rx_len = MIN(rx_len, sizeof(miso));

    /*
     * OPCODE is shifted out most-significant byte first -- that is why the
     * driver swabs the first word of every 36-byte burst -- and the FIFO is
     * shifted out least-significant byte first.  Both hold for the bursts
     * after the command as well, where those four bytes are page data.
     */
    for (i = 0; i < cmd_len; i++) {
        if (morebuf) {
            mosi[i] = (opcode >> (8 * (cmd_len - 1 - i))) & 0xff;
        } else {
            static const int rot[4] = { 0, 24, 16, 8 };

            mosi[i] = (opcode >> rot[i]) & 0xff;
        }
    }
    for (i = 0; i < mosi_len; i++) {
        mosi[cmd_len + i] = fifo[i];
    }
    total = cmd_len + mosi_len;

    if (!mt7621_spi_holds_cs(s, morebuf)) {
        /* Self-contained transfer: the controller frames it with CS. */
        spi_nor_die_cs(&s->spi_die, true);
    }

    /* The die is clocked for the command/data bytes and then for the bytes
     * the controller wants to capture; MOSI is idle high during those. */
    clocks = total + rx_len;
    memset(miso, 0xff, sizeof(miso));
    for (i = 0; i < clocks; i++) {
        uint8_t out = i < total ? mosi[i] : 0xff;
        uint8_t in = spi_nor_die_xfer(&s->spi_die, out);

        if (i >= total) {
            miso[i - total] = in;
        }
    }

    for (i = 0; i < rx_len; i++) {
        fifo[i] = miso[i];
    }

    if (!mt7621_spi_holds_cs(s, morebuf)) {
        spi_nor_die_cs(&s->spi_die, false);
    }

    if (nor_spilog) {
        fprintf(stderr, "spi: exec trans=%08x more=%08x op=%08x "
                "cmd_len=%u mosi_len=%u rx_len=%u rx0=%02x%02x%02x%02x\n",
                trans, morebuf, opcode, cmd_len, mosi_len, rx_len,
                fifo[0], fifo[1], fifo[2], fifo[3]);
    }

    trans &= ~(SPI_TRANS_START | SPI_TRANS_BUSY);
    s->spi_regs[SPI_TRANS / 4] = trans;
}

static uint64_t mt7621_spi_read(void *opaque, hwaddr addr, unsigned size)
{
    MT7621State *s = opaque;
    uint32_t off = addr & 0xff;
    uint32_t val;

    if (off >= 0x04 && off < 0x24) {
        /* FIFO: expose the individual bytes written by the driver. */
        val = ((const uint32_t *)s->spi_regs)[off / 4];
    } else {
        val = s->spi_regs[off / 4];
    }
    if (mt7621_trace) {
        qemu_log_mask(LOG_UNIMP, "mt7621: spi read  %03x -> %08x\n",
                      (unsigned)off, val);
    }
    return val;
}

static void mt7621_spi_write(void *opaque, hwaddr addr, uint64_t val,
                             unsigned size)
{
    MT7621State *s = opaque;
    uint32_t off = addr & 0xff;

    if (mt7621_trace) {
        qemu_log_mask(LOG_UNIMP, "mt7621: spi write %03x <- %08x\n",
                      (unsigned)off, (uint32_t)val);
    }
    if (nor_spilog &&
        (off <= SPI_DATA0 + 0x18 || off == SPI_MASTER ||
         off == SPI_MOREBUF || off == SPI_POLAR)) {
        fprintf(stderr, "spi: reg %03x <- %08x\n",
                (unsigned)off, (uint32_t)val);
    }
    if (getenv("MT7621_SPIREG")) {
        static int spireg_budget = 200000;
        if (spireg_budget-- > 0) {
            fprintf(stderr, "spi: REG %03x <- %08x (pc=%08x)\n",
                    (unsigned)off, (uint32_t)val,
                    (unsigned)s->pc_hist[(s->pc_hist_idx - 1) % PC_HIST]);
        }
    }
    if (off < 0x04) {
        s->spi_regs[off / 4] = val;
        if (val & SPI_TRANS_START) {
            mt7621_spi_exec(s);
        }
        return;
    }
    if (off >= 0x04 && off < 0x24) {
        ((uint32_t *)s->spi_regs)[off / 4] = val;
        return;
    }
    s->spi_regs[off / 4] = val;
    if (off == SPI_POLAR) {
        /*
         * POLAR carries the chip select: the driver writes BIT(cs) to assert
         * it and 0 to let go.  A transaction begins and ends on these edges,
         * which is what delimits a command stream for the die.
         */
        spi_nor_die_cs(&s->spi_die, val != 0);
    }
}

static const MemoryRegionOps mt7621_spi_ops = {
    .read = mt7621_spi_read,
    .write = mt7621_spi_write,
    .endianness = DEVICE_NATIVE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};


/*
 * SPI controller reset: register file, RX FIFO and the command/address
 * latch.  The NOR contents (s->flash) and the die's unique id (spi_uid) are
 * not controller state and survive.
 */
void mt7621_spi_reset(MT7621State *s)
{
    memset(s->spi_regs, 0, sizeof(s->spi_regs));
    spi_nor_die_reset(&s->spi_die);
}

void mt7621_spi_init(MT7621State *s)
{
    /*
     * lg-gapm7200 has no SPI NOR: the B70's flash is the parallel NAND on the
     * NFI, and the board's docs/log show no SPI device ("Flash: Samsung NAND
     * ... on mt7621-nfi.0" twice, nothing on mt7621-spi).  Exposing the
     * controller there makes the firmware probe a die that is not populated,
     * which costs it a flash-read buffer (~2.5 KiB of heap) that the real
     * board never allocates.
     */
    if (s->board == MT7621_BOARD_LG_GAPM7200) {
        return;
    }
    nor_wrlog = mt7621_flag("MT7621_WRLOG");
    nor_spilog = mt7621_flag("MT7621_SPILOG");
    {
        uint8_t id[3];

        mt7621_spi_jedec(id);
        spi_nor_die_init(&s->spi_die, &mt7621_nor_ops, s, id, s->spi_uid);
    }
    memory_region_init_io(&s->spi, NULL, &mt7621_spi_ops, s, "mt7621.spi", 0x100);
    memory_region_add_subregion(&s->sysctl, MT7621_SPI_OFF, &s->spi);
}

/*
 * Read bytes of the flash's *logical* address space (the concatenation of
 * the main areas).  Dumps that include the spare area store 2112 bytes per
 * page, so a linear read would pick up 64 bytes of OOB every 2048 bytes and
 * corrupt anything larger than one page -- which is what a uImage payload
 * is.
 */
ssize_t mt7621_flash_pread(MT7621State *s, int fd, uint64_t off,
                                  void *buf, size_t len)
{
    uint8_t *dst = buf;
    size_t done = 0;

    while (done < len) {
        uint64_t foff = off + done;
        size_t take = len - done;

        if (s->nand_spare == NAND_SPARE_SECTOR) {
            /*
             * Per-sector raw dump: each 512-byte sector is followed by its 16
             * spare bytes, so a logical (main-area) offset maps to
             * page*2112 + sector*528 + offset-in-sector.
             */
            uint64_t page = foff / MT7621_NAND_PAGE_SIZE;
            uint64_t inpage = foff % MT7621_NAND_PAGE_SIZE;
            uint64_t sector = inpage / 512;
            uint64_t insector = inpage % 512;

            if (take > 512 - insector) {
                take = 512 - insector;
            }
            foff = page * s->nand_stride +
                   sector * (512 + 16) + insector;
        } else if (s->nand_stride &&
                   s->nand_stride != MT7621_NAND_PAGE_SIZE) {
            uint64_t page = foff / MT7621_NAND_PAGE_SIZE;
            uint64_t inpage = foff % MT7621_NAND_PAGE_SIZE;

            if (take > MT7621_NAND_PAGE_SIZE - inpage) {
                take = MT7621_NAND_PAGE_SIZE - inpage;
            }
            foff = page * s->nand_stride + inpage;
        }
        if (pread(fd, dst + done, take, foff) != (ssize_t)take) {
            return -1;
        }
        done += take;
    }
    return len;
}

/*
 * MT7621_FLASH_SAVE=<path> is the part's backing store: mt7621_nor_load()
 * reads it when it exists (it is the flash the guest boots from) and this
 * timer writes it back while the guest runs.  The memory window only exposes
 * the first 4 MiB, so pmemsave cannot reach the rest; netinstall writes the
 * whole 16 MiB.
 */
static void mt7621_flash_save_cb(void *opaque)
{
    MT7621State *s = opaque;
    const char *path = getenv("MT7621_FLASH_SAVE");
    int fd;

    if (path && s->flash) {
        fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_BINARY, 0644);
        if (fd >= 0) {
            if (write(fd, s->flash, s->flash_size) != (ssize_t)s->flash_size) {
                error_report("mt7621: short write saving %s", path);
            }
            close(fd);
        }
    }
    timer_mod(s->flash_save_timer,
              qemu_clock_get_ms(QEMU_CLOCK_REALTIME) + 2000);
}

/*
 * SPI NOR boards boot from a memory-mapped flash: the BootROM maps the
 * first 4 MiB at 0x1fc00000 and enters at 0xbfc00000.  There is no RAM
 * load and no uImage header; RouterBOOT's own stage-1 header jumps into
 * its second stage at flash offset 0x10000.
 */
void mt7621_nor_load(MT7621State *s, const char *filename)
{
    int fd;
    off_t sz;
    uint64_t window;

    fd = open(filename, O_RDONLY | O_BINARY);
    if (fd < 0) {
        error_report("mt7621: cannot open %s: %s", filename, strerror(errno));
        exit(1);
    }
    sz = lseek(fd, 0, SEEK_END);
    lseek(fd, 0, SEEK_SET);
    if (sz <= 0) {
        error_report("mt7621: %s: empty flash image", filename);
        exit(1);
    }

    s->flash = g_malloc0(sz);
    if (pread(fd, s->flash, sz, 0) != sz) {
        error_report("mt7621: %s: short read", filename);
        exit(1);
    }
    close(fd);
    s->flash_size = sz;
    s->spi_nor = true;

    /*
     * MT7621_FLASH_SAVE is the part's backing store, not just a dump sink:
     * if that file exists it is the flash the guest boots from.  Without this
     * an install persisted into it was invisible on the next run -- the
     * -kernel dump (which has no kernel in it) was loaded again and the
     * booter reported "kernel not found or data is corrupted".
     */
    {
        const char *save = getenv("MT7621_FLASH_SAVE");

        if (save) {
            int sfd = open(save, O_RDONLY | O_BINARY);

            if (sfd >= 0) {
                off_t ssz = lseek(sfd, 0, SEEK_END);
                lseek(sfd, 0, SEEK_SET);
                if (ssz == sz && pread(sfd, s->flash, sz, 0) == sz) {
                    fprintf(stderr, "mt7621: flash: %lld bytes from %s\n",
                            (long long)sz, save);
                } else {
                    fprintf(stderr, "mt7621: flash: %s ignored (%lld bytes, "
                            "want %lld)\n", save, (long long)ssz,
                            (long long)sz);
                }
                close(sfd);
            }
        }
    }

    /*
     * The flash controller's memory window covers the whole part, not just the
     * 4 MiB the boot ROM maps for boot: RouterOS's mtd driver reads through
     * this window (its SPI reads never show up as controller transactions),
     * and a YAFFS scan that runs off the end of a 4 MiB alias sees nothing but
     * zeros and refuses to mount.  MT7621_FLASH_WINDOW=4m restores the old
     * behaviour for A/B testing.
     */
    window = (uint64_t)sz;
    {
        const char *w = getenv("MT7621_FLASH_WINDOW");

        if (w && (!strcmp(w, "4m") || !strcmp(w, "4M"))) {
            window = MIN((uint64_t)sz, (uint64_t)MT7621_SPI_WINDOW);
        }
    }
    memory_region_init_ram_ptr(&s->flash_mr, NULL, "mt7621.spi-nor",
                               window, s->flash);
    /*
     * Writable: RouterBOOT does not program settings through the SPI
     * controller at all, it stores them into the memory mapped window
     * ("writing settings to flash.."), which the SoC turns into a flash
     * program cycle.  Keeping the window read-only silently dropped every
     * setting the booter ever saved.
     */
    memory_region_add_subregion(get_system_memory(), MT7621_SPI_FLASH_BASE,
                                &s->flash_mr);

    if (getenv("MT7621_FLASH_SAVE")) {
        s->flash_save_timer = timer_new_ms(QEMU_CLOCK_REALTIME,
                                          mt7621_flash_save_cb, s);
        timer_mod(s->flash_save_timer,
                  qemu_clock_get_ms(QEMU_CLOCK_REALTIME) + 2000);
    }

    s->entry = MT7621_SPI_FLASH_BASE | 0xa0000000;   /* KSEG1 0xbfc00000 */
    printf("mt7621: SPI NOR %0.1f MiB mapped at 0x%08x, entry 0x%08x\n",
           (double)sz / (1024 * 1024), MT7621_SPI_FLASH_BASE, s->entry);
}

