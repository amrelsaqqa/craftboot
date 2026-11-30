/*
 * MediaTek MT7621 -- the SPI NOR controller (0x1e000b00) and the W25Q128FV
 * die behind it.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "mt7621.h"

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

static uint8_t mt7621_flash_read_byte(MT7621State *s, uint32_t addr)
{
    if (s->flash && addr < s->flash_size) {
        return s->flash[addr];
    }
    return 0xff;
}

static void mt7621_flash_write_bytes(MT7621State *s, uint32_t addr,
                                     const uint8_t *buf, int len)
{
    int i;

    if (!s->flash) {
        if (getenv("MT7621_WRLOG")) {
            fprintf(stderr, "spi: WR helper called with s->flash == NULL "
                    "(addr=%06x len=%d)\n", addr, len);
        }
        return;
    }
    if (getenv("MT7621_WRLOG")) {
        static int prog_budget = 16;
        int dirty = 0;
        uint8_t before = addr < s->flash_size ? s->flash[addr] : 0xee;

        if (addr < s->flash_size) {
            for (i = 0; i < len; i++) {
                if (s->flash[addr + i] != 0xff) {
                    dirty++;
                }
            }
        }
        if (dirty && prog_budget-- > 0) {
            fprintf(stderr, "spi: PROG-NONERASED addr=%06x len=%d dirty=%d "
                    "first=%02x\n", addr, len, dirty, before);
        } else if (prog_budget == 16) {
            fprintf(stderr, "spi: WR helper addr=%06x len=%d flash_size=%06llx "
                    "before=%02x\n", addr, len,
                    (unsigned long long)s->flash_size, before);
            prog_budget--;
        }
    }
    for (i = 0; i < len; i++) {
        if (addr + i < s->flash_size) {
            s->flash[addr + i] &= buf[i];   /* NOR can only clear bits */
        }
    }
}

static void mt7621_flash_erase(MT7621State *s, uint32_t addr, uint32_t len)
{
    uint32_t start = addr & ~(len - 1);

    if (getenv("MT7621_WRLOG")) {
        fprintf(stderr, "spi: ER helper addr=%06x len=%06x -> start=%06x "
                "flash=%p size=%06llx inrange=%d\n", addr, len, start,
                (void *)s->flash, (unsigned long long)s->flash_size,
                !!(s->flash && start + len <= s->flash_size));
    }
    if (s->flash && start + len <= s->flash_size) {
        memset(s->flash + start, 0xff, len);
    }
}

/*
 * The die, seen as an SPI slave.
 *
 * The controller shifts a byte stream out while chip select is asserted and
 * the flash decodes that stream; it never sees the controller's burst
 * boundaries.  Modelling it the same way is what makes a page program that
 * arrives in several 36-byte bursts work: the first burst carries the command
 * and address and every later burst is simply more data.  The previous model
 * tried to recognise bursts instead, and got the first four bytes of each one
 * wrong.
 */
enum {
    SPIS_IDLE = 0,      /* waiting for a command byte */
    SPIS_ARG,           /* shifting in the address (/ dummy) bytes */
    SPIS_READ,          /* shifting data out from spi_addr */
    SPIS_PROGRAM,       /* shifting data in to spi_addr, wrapping in the page */
    SPIS_STATUS,        /* RDSR: status byte, the die is never busy */
    SPIS_RDID,          /* RDID: JEDEC id */
    SPIS_UID,           /* RDUID: dummy byte then the unique id */
    SPIS_IGNORE,        /* a command with nothing to shift */
};

static int mt7621_wrlog_budget = 40000;

static void mt7621_flash_cmd(MT7621State *s, uint8_t cmd)
{
    s->spi_cmd = cmd;
    s->spi_addr = 0;
    s->spi_args = 0;
    s->spi_arg_left = 0;
    s->spi_ridx = 0;

    switch (cmd) {
    case 0x03:                          /* READ */
        s->spi_mode = SPIS_ARG;
        s->spi_arg_left = 3;
        s->spi_next = SPIS_READ;
        break;
    case 0x0b:                          /* FAST READ: one mode byte follows */
    case 0xeb:                          /* QUAD I/O fast read, same framing */
        s->spi_mode = SPIS_ARG;
        s->spi_arg_left = 4;
        s->spi_next = SPIS_READ;
        break;
    case 0x02:                          /* PAGE PROGRAM */
        s->spi_mode = SPIS_ARG;
        s->spi_arg_left = 3;
        s->spi_next = SPIS_PROGRAM;
        break;
    case 0x20:                          /* SECTOR ERASE 4 KiB */
    case 0x52:                          /* BLOCK ERASE 32 KiB */
    case 0xd8:                          /* BLOCK ERASE 64 KiB */
        s->spi_mode = SPIS_ARG;
        s->spi_arg_left = 3;
        s->spi_next = SPIS_IGNORE;
        break;
    case 0x01:                          /* WRITE STATUS */
        s->spi_mode = SPIS_ARG;
        s->spi_arg_left = 1;
        s->spi_next = SPIS_IGNORE;
        break;
    case 0x60:                          /* CHIP ERASE */
    case 0xc7:
        if (s->flash) {
            memset(s->flash, 0xff, s->flash_size);
        }
        s->spi_mode = SPIS_IGNORE;
        break;
    case 0x05:                          /* RDSR */
    case 0x35:                          /* RDSR2 */
        s->spi_mode = SPIS_STATUS;
        break;
    case 0x9f:                          /* RDID */
        s->spi_mode = SPIS_RDID;
        break;
    case 0x4b:                          /* RDUID */
        s->spi_mode = SPIS_UID;
        break;
    case 0x06:                          /* WREN */
    case 0x04:                          /* WRDI */
    case 0xab:                          /* release from deep power down */
        s->spi_mode = SPIS_IGNORE;
        break;
    default:
        s->spi_mode = SPIS_IGNORE;
        break;
    }
}

static void mt7621_flash_addr_done(MT7621State *s)
{
    switch (s->spi_cmd) {
    case 0x20:
        mt7621_flash_erase(s, s->spi_addr, 4096);
        break;
    case 0x52:
        mt7621_flash_erase(s, s->spi_addr, 32768);
        break;
    case 0xd8:
        mt7621_flash_erase(s, s->spi_addr, 65536);
        break;
    case 0x02:
        /* A page program wraps inside its 256-byte page. */
        s->spi_page = s->spi_addr & ~0xffu;
        break;
    default:
        break;
    }
    s->spi_mode = s->spi_next;
}

/* Clock one byte through the die and return what it drives on MISO. */
static uint8_t mt7621_flash_spi(MT7621State *s, uint8_t mosi)
{
    uint8_t id[3];

    switch (s->spi_mode) {
    case SPIS_IDLE:
        mt7621_flash_cmd(s, mosi);
        return 0xff;
    case SPIS_ARG:
        /* The first three bytes are the address; a fourth (fast read's mode
         * byte) is shifted in but ignored. */
        if (s->spi_args < 3) {
            s->spi_addr = (s->spi_addr << 8) | mosi;
        }
        if (++s->spi_args == s->spi_arg_left) {
            mt7621_flash_addr_done(s);
        }
        return 0xff;
    case SPIS_READ:
        return mt7621_flash_read_byte(s, s->spi_addr++);
    case SPIS_PROGRAM:
        mt7621_flash_write_bytes(s, s->spi_addr, &mosi, 1);
        s->spi_addr = s->spi_page | ((s->spi_addr + 1) & 0xff);
        return 0xff;
    case SPIS_STATUS:
        return 0x00;                    /* WIP=0, never busy */
    case SPIS_RDID:
        mt7621_spi_jedec(id);
        if (s->spi_ridx < 3) {
            return id[s->spi_ridx++];
        }
        /* RouterBOOT reads four bytes and compares the whole word. */
        s->spi_ridx++;
        return 0x00;
    case SPIS_UID:
        if (s->spi_ridx == 0) {
            s->spi_ridx++;
            return 0x00;                /* one dummy byte */
        }
        if (s->spi_ridx <= 8) {
            return (uint8_t)(s->spi_uid >> (8 * (s->spi_ridx++ - 1)));
        }
        s->spi_ridx++;
        return 0xff;
    case SPIS_IGNORE:
    default:
        return 0xff;
    }
}

/*
 * Does the controller hold chip select across transfers?  The Linux driver
 * asks for that explicitly (MASTER.MORE_BUFMODE) and then controls CS with
 * POLAR; the bootloader never sets the bit and expects the controller to
 * frame every transfer with its own chip-select pulse, so each transfer there
 * is a complete command.  Getting this wrong merges unrelated commands into
 * one stream -- a second RDID then reads as zeroes because the die is still
 * in the middle of the first reply.
 */
static bool mt7621_spi_holds_cs(MT7621State *s)
{
    return (s->spi_regs[SPI_MASTER / 4] & SPI_MASTER_MORE_BUF) != 0;
}

/* Chip select edges: a transaction starts and ends here. */
static void mt7621_flash_cs(MT7621State *s, bool asserted)
{
    if (getenv("MT7621_SPILOG")) {
        fprintf(stderr, "spi: cs %d (was mode=%u cmd=%02x addr=%06x)\n",
                asserted, s->spi_mode, s->spi_cmd, s->spi_addr);
    }
    s->spi_cs = asserted;
    s->spi_mode = SPIS_IDLE;
    s->spi_cmd = 0;
    s->spi_args = 0;
    s->spi_arg_left = 0;
    s->spi_ridx = 0;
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

    if (!mt7621_spi_holds_cs(s)) {
        /* Self-contained transfer: the controller frames it with CS. */
        mt7621_flash_cs(s, true);
    }

    /* The die is clocked for the command/data bytes and then for the bytes
     * the controller wants to capture; MOSI is idle high during those. */
    clocks = total + rx_len;
    memset(miso, 0xff, sizeof(miso));
    for (i = 0; i < clocks; i++) {
        uint8_t out = i < total ? mosi[i] : 0xff;
        uint8_t in = mt7621_flash_spi(s, out);

        if (i >= total) {
            miso[i - total] = in;
        }
    }

    for (i = 0; i < rx_len; i++) {
        fifo[i] = miso[i];
    }

    if (!mt7621_spi_holds_cs(s)) {
        mt7621_flash_cs(s, false);
    }

    if (getenv("MT7621_SPILOG")) {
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
    if (getenv("MT7621_SPILOG") &&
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
        mt7621_flash_cs(s, val != 0);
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
    mt7621_flash_cs(s, false);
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
 * MT7621_FLASH_SAVE=<path> keeps a copy of the (writable) NOR buffer on disk
 * while the guest runs.  The memory window only exposes the first 4 MiB, so
 * pmemsave cannot reach the rest; netinstall writes the whole 16 MiB.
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

