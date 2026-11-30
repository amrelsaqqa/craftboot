/*
 * SPI NOR die -- the device side of an SPI NOR flash, shared by machines.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * A machine models its controller (how bytes are pushed to the wire, how chip
 * select is driven, what the FIFO looks like); everything that depends only
 * on the flash part lives here: the command set, the address phases, the
 * status register, the page wrap, and the 4-byte address mode.
 *
 * The interface is one byte per SPI clock, which is how the die sees the bus.
 * A controller that holds chip select across transfers just keeps clocking;
 * a controller that frames every transfer with its own chip-select pulse
 * calls spi_nor_die_cs() around it.  Nothing here knows about either.
 *
 * Storage is a set of callbacks, so a machine can back the die with a RAM
 * buffer (mt7621), a file-mapped image (ipq4019) or something else, and can
 * keep its own logging and persistence in the callbacks.
 */
#ifndef SPI_NOR_H
#define SPI_NOR_H

#include "qemu/osdep.h"

/* What a command does once its address phase has been shifted in. */
typedef enum SpiNorWrite {
    SPI_NOR_WR_NONE = 0,
    SPI_NOR_WR_PP,                  /* page program */
    SPI_NOR_WR_SE4K,                /* 4 KiB sector erase */
    SPI_NOR_WR_BE32,                /* 32 KiB block erase */
    SPI_NOR_WR_BE64,                /* 64 KiB block erase */
} SpiNorWrite;

typedef struct SpiNorOps {
    uint8_t (*read)(void *opaque, uint32_t addr);
    void (*write)(void *opaque, uint32_t addr, uint8_t val);
    /* len is the range the command erases (the whole die for a chip erase). */
    void (*erase)(void *opaque, uint32_t addr, uint32_t len);
    /* Optional: called for every command byte, for bring-up logs. */
    void (*command)(void *opaque, uint8_t cmd);
} SpiNorOps;

typedef struct SpiNorDie {
    SpiNorOps ops;
    void *opaque;                   /* passed to every callback */
    uint8_t jedec[3];
    uint64_t uid;

    /* --- die state ------------------------------------------------------ */
    uint8_t mode;                   /* SN_* phase */
    uint8_t cmd;                    /* command byte of the open transaction */
    uint8_t next;                   /* SN_* to enter after the address phase */
    uint8_t write;                  /* SpiNorWrite */
    uint8_t addr_len;               /* address bytes for this command */
    uint8_t arg_left;               /* address (+dummy) bytes still owed */
    uint8_t args;                   /* how many have arrived */
    uint8_t dummy_left;             /* fast-read mode bytes left */
    uint8_t ridx;                   /* position within an RDID/RDUID reply */
    uint8_t status;                 /* SR1: WEL, block protect, ... */
    bool wip;                       /* a program/erase is in flight */
    bool addr4;                     /* 4-byte address mode (0xb7/0xe9) */
    uint32_t addr;
    uint32_t page;                  /* page base of an open page program */
} SpiNorDie;

void spi_nor_die_init(SpiNorDie *d, const SpiNorOps *ops, void *opaque,
                      const uint8_t jedec[3], uint64_t uid);
/* Back to idle: the die forgets any open command. */
void spi_nor_die_reset(SpiNorDie *d);
/* Chip select edge.  A controller that holds CS calls this once per message;
 * one that pulses it per transfer calls it around every transfer. */
void spi_nor_die_cs(SpiNorDie *d, bool asserted);
/* Clock one byte through the die and return what it drives on MISO. */
uint8_t spi_nor_die_xfer(SpiNorDie *d, uint8_t mosi);

/* "READ", "0x20", ... for logs. */
const char *spi_nor_die_cmd_name(uint8_t cmd);

#endif
