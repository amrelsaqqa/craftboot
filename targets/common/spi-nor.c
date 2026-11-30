/*
 * SPI NOR die -- the device side of an SPI NOR flash, shared by machines.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * The command set and its framing follow what the guests in this tree
 * actually drive: RouterBOOT and RouterOS on mt7621, and the ipq4019 boot
 * chain.  Three details are easy to get wrong and are called out where they
 * are implemented:
 *
 *   - 0x13 (READ4B) always carries a four-byte address, whatever mode the die
 *     is in, and a driver picks it as soon as an offset does not fit in 24
 *     bits.  Getting it wrong shifts every read by a byte.
 *   - 0x5a (SFDP) is the first thing a modern spi-nor probe does.
 *   - the first word of a page program may arrive in several bursts; the die
 *     only ever sees a byte stream, so it does not matter.
 */
#include "qemu/osdep.h"
#include "spi-nor.h"

enum {
    SN_IDLE = 0,        /* waiting for a command byte */
    SN_ARG,             /* shifting in the address (/ dummy) bytes */
    SN_READ,            /* shifting data out from addr */
    SN_PROGRAM,         /* shifting data in to addr, wrapping in the page */
    SN_STATUS,          /* RDSR1 */
    SN_STATUS2,         /* RDSR2 / RDCR */
    SN_RDID,            /* RDID */
    SN_UID,             /* RDUID */
    SN_IGNORE,          /* a command with nothing to shift */
};

#define SN_SR_WIP       (1u << 0)
#define SN_SR_WEL       (1u << 1)

/* Address bytes for a command: 0x13/0x12/0x21/0x5c/0xdc are always 4-byte,
 * everything else follows the die's current address mode. */
static unsigned sn_addr_len(const SpiNorDie *d, uint8_t cmd, unsigned base)
{
    switch (cmd) {
    case 0x13: case 0x0c:
    case 0x12: case 0x21: case 0x5c: case 0xdc:
        return 4;
    default:
        return d->addr4 ? 4 : base;
    }
}

static void sn_cmd(SpiNorDie *d, uint8_t cmd)
{
    unsigned dummy = 0;
    bool read = false;

    d->cmd = cmd;
    d->addr = 0;
    d->args = 0;
    d->arg_left = 0;
    d->dummy_left = 0;
    d->ridx = 0;
    d->write = SPI_NOR_WR_NONE;

    if (d->ops.command) {
        d->ops.command(d->opaque, cmd);
    }

    switch (cmd) {
    case 0x03:                          /* READ */
        read = true;
        break;
    case 0x0b:                          /* FAST READ */
        dummy = 1;
        read = true;
        break;
    case 0x6b:                          /* 1-4-4 fast read */
    case 0xeb:                          /* 1-4-4 fast read, extra clocks */
    case 0xbb:                          /* 1-1-4 fast read */
    case 0x5a:                          /* SFDP */
        dummy = 1;
        read = true;
        break;
    case 0x13: case 0x0c:                /* reads with a 4-byte address */
        if (cmd == 0x0c) {
            dummy = 1;
        }
        read = true;
        break;
    case 0xb7:                          /* enter 4-byte address mode */
        d->addr4 = true;
        d->mode = SN_IGNORE;
        return;
    case 0xe9:                          /* exit 4-byte address mode */
        d->addr4 = false;
        d->mode = SN_IGNORE;
        return;
    case 0x02:                          /* PAGE PROGRAM */
    case 0x12:
        d->write = SPI_NOR_WR_PP;
        break;
    case 0x20: case 0x21:                /* SECTOR ERASE 4 KiB */
        d->write = SPI_NOR_WR_SE4K;
        break;
    case 0x52: case 0x5c:                /* BLOCK ERASE 32 KiB */
        d->write = SPI_NOR_WR_BE32;
        break;
    case 0xd8: case 0xdc:                /* BLOCK ERASE 64 KiB */
        d->write = SPI_NOR_WR_BE64;
        break;
    case 0x60:                          /* CHIP ERASE, no address phase */
    case 0xc7:
        if (d->ops.erase) {
            d->ops.erase(d->opaque, 0, 0xffffffffu);
        }
        d->wip = true;
        d->mode = SN_IGNORE;
        return;
    case 0x01:                          /* WRITE STATUS: data bytes follow */
    case 0x31:
        d->mode = SN_IGNORE;
        return;
    case 0x05:                          /* RDSR1 */
        d->mode = SN_STATUS;
        return;
    case 0x35:                          /* RDSR2 */
    case 0x15:                          /* RDCR / RDSR3 */
        d->mode = SN_STATUS2;
        return;
    case 0x9f:                          /* RDID */
        d->mode = SN_RDID;
        return;
    case 0x4b:                          /* RDUID: three dummy bytes first */
        d->dummy_left = 3;
        d->mode = SN_UID;
        return;
    case 0x06:                          /* WREN */
    case 0x50:                          /* WREN for volatile status bits */
        d->status |= SN_SR_WEL;
        d->mode = SN_IGNORE;
        return;
    case 0x04:                          /* WRDI */
        d->status &= ~SN_SR_WEL;
        d->mode = SN_IGNORE;
        return;
    default:                            /* unknown: swallow, never stall */
        d->mode = SN_IGNORE;
        return;
    }

    d->addr_len = sn_addr_len(d, cmd, 3);
    d->dummy_left = dummy;
    d->arg_left = d->addr_len + dummy;
    d->mode = SN_ARG;
    d->next = d->write != SPI_NOR_WR_NONE ? SN_PROGRAM : SN_READ;
    if (!read && d->write == SPI_NOR_WR_NONE) {
        d->next = SN_IGNORE;
    }
}

static void sn_addr_done(SpiNorDie *d)
{
    switch (d->write) {
    case SPI_NOR_WR_SE4K:
        if (d->ops.erase) {
            d->ops.erase(d->opaque, d->addr, 4096);
        }
        d->wip = true;
        break;
    case SPI_NOR_WR_BE32:
        if (d->ops.erase) {
            d->ops.erase(d->opaque, d->addr, 32768);
        }
        d->wip = true;
        break;
    case SPI_NOR_WR_BE64:
        if (d->ops.erase) {
            d->ops.erase(d->opaque, d->addr, 65536);
        }
        d->wip = true;
        break;
    case SPI_NOR_WR_PP:
        /* A page program wraps inside its 256-byte page. */
        d->page = d->addr & ~0xffu;
        break;
    default:
        break;
    }
    d->mode = d->next;
}

void spi_nor_die_init(SpiNorDie *d, const SpiNorOps *ops, void *opaque,
                      const uint8_t jedec[3], uint64_t uid)
{
    memset(d, 0, sizeof(*d));
    if (ops) {
        d->ops = *ops;
    }
    d->opaque = opaque;
    memcpy(d->jedec, jedec, 3);
    d->uid = uid;
    d->mode = SN_IDLE;
}

void spi_nor_die_reset(SpiNorDie *d)
{
    d->mode = SN_IDLE;
    d->cmd = 0;
    d->args = 0;
    d->arg_left = 0;
    d->dummy_left = 0;
    d->ridx = 0;
    d->write = SPI_NOR_WR_NONE;
    d->wip = false;
    d->addr = 0;
    d->page = 0;
}

void spi_nor_die_cs(SpiNorDie *d, bool asserted)
{
    /* Both edges end the transaction: a command cannot span a CS pulse. */
    d->mode = SN_IDLE;
    d->cmd = 0;
    d->args = 0;
    d->arg_left = 0;
    d->dummy_left = 0;
    d->ridx = 0;
    d->write = SPI_NOR_WR_NONE;
    (void)asserted;
}

uint8_t spi_nor_die_xfer(SpiNorDie *d, uint8_t mosi)
{
    uint8_t v;

    switch (d->mode) {
    case SN_IDLE:
        sn_cmd(d, mosi);
        return 0xff;
    case SN_ARG:
        /* Only the address bytes count; a trailing dummy/mode byte is
         * shifted in and ignored. */
        if (d->args < d->addr_len) {
            d->addr = (d->addr << 8) | mosi;
        }
        if (++d->args == d->arg_left) {
            sn_addr_done(d);
        }
        return 0xff;
    case SN_READ:
        v = d->ops.read ? d->ops.read(d->opaque, d->addr) : 0xff;
        d->addr++;
        return v;
    case SN_PROGRAM:
        if (d->ops.write) {
            d->ops.write(d->opaque, d->addr, mosi);
        }
        d->addr = d->page | ((d->addr + 1) & 0xff);
        d->wip = true;
        return 0xff;
    case SN_STATUS:
        /*
         * The die keeps up between commands, so it reports busy for exactly
         * one read: a driver that polls makes one more pass, and one that
         * does not is not punished by a bit that never clears.
         */
        v = d->status | (d->wip ? SN_SR_WIP : 0);
        d->wip = false;
        return v;
    case SN_STATUS2:
        return 0x00;
    case SN_RDID:
        if (d->ridx < 3) {
            return d->jedec[d->ridx++];
        }
        /* RouterBOOT reads four bytes and compares the whole word. */
        d->ridx++;
        return 0x00;
    case SN_UID:
        /* Three dummy bytes are clocked out first, then one dummy byte is
         * read before the eight id bytes. */
        if (d->dummy_left) {
            d->dummy_left--;
            return 0x00;
        }
        if (d->ridx == 0) {
            d->ridx = 1;
            return 0x00;
        }
        if (d->ridx <= 8) {
            return (uint8_t)(d->uid >> (8 * (d->ridx++ - 1)));
        }
        d->ridx++;
        return 0xff;
    case SN_IGNORE:
    default:
        return 0xff;
    }
}

const char *spi_nor_die_cmd_name(uint8_t cmd)
{
    switch (cmd) {
    case 0x03: return "READ";
    case 0x0b: return "FAST_READ";
    case 0x13: return "READ4B";
    case 0x0c: return "FAST_READ4";
    case 0x6b: return "READ_1_4_4";
    case 0xeb: return "READ_1_4_4_X";
    case 0xbb: return "READ_1_1_4";
    case 0x5a: return "SFDP";
    case 0x02: return "PAGE_PROGRAM";
    case 0x12: return "PAGE_PROGRAM4";
    case 0x20: return "SECTOR_ERASE";
    case 0x21: return "SECTOR_ERASE4";
    case 0x52: return "BLOCK_ERASE32";
    case 0x5c: return "BLOCK_ERASE32_4";
    case 0xd8: return "BLOCK_ERASE64";
    case 0xdc: return "BLOCK_ERASE64_4";
    case 0x60: case 0xc7: return "CHIP_ERASE";
    case 0x05: return "RDSR";
    case 0x35: return "RDSR2";
    case 0x15: return "RDCR";
    case 0x01: return "WRSR";
    case 0x31: return "WRSR2";
    case 0x06: return "WREN";
    case 0x50: return "WREN_VOLATILE";
    case 0x04: return "WRDI";
    case 0x9f: return "RDID";
    case 0x4b: return "RDUID";
    case 0xb7: return "ENTER_4BYTE";
    case 0xe9: return "EXIT_4BYTE";
    case 0xab: return "RELEASE_DPD";
    default: return "?";
    }
}
