/*
 * What LTE Mode leaves for the boots after it (docs/design/lte-mode.md): the towers of the last search.
 *
 * WHERE: the top 2 KB of RTC slow RAM. It keeps its contents over a restart, costs no internal DRAM and no flash wear, and is
 * empty again after a power-off (so the cells' identities, which say where the watch was, are never stored). The CRC tells real
 * contents from power-on noise. Nothing else is linked there (src/cellscan_box.ld fails the link if it ever is).
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define CELLSCAN_BOX_ADDR   0x50001800u
#define CELLSCAN_BOX_SIZE   0x800u
#define CELLSCAN_MAGIC      0x4C54454Eu
#define CELLSCAN_VERSION    7
#define CELLSCAN_CELLS      32

enum {
    CELLSCAN_ST_RUNNING = 2,   /* LTE Mode is on. A normal boot reading this: it ended in a reset or a crash */
    CELLSCAN_ST_DONE,          /* left by the user                                                        */
};
enum { CELLSCAN_KIND_NONE = 0, CELLSCAN_KIND_LTE = 1, CELLSCAN_KIND_NR = 2, CELLSCAN_KIND_BOTH = 3, CELLSCAN_KIND_GSM = 4, CELLSCAN_KIND_UMTS = 8,
       CELLSCAN_KIND_OLD = 12, CELLSCAN_KIND_ALL = 15 };       /* a bit each: 4G, 5G, 2G, 3G */
enum { CELLSCAN_BAND_ALL = 0, CELLSCAN_BAND_ALL_FDD = 254, CELLSCAN_BAND_ONE = 255 };     /* ONE: a single frequency */

enum {
    CELLSCAN_F_TDD = 1, CELLSCAN_F_NR = 2, CELLSCAN_F_MIB = 4, CELLSCAN_F_SIB1 = 8, CELLSCAN_F_BARRED = 16,
    CELLSCAN_F_ADDON = 32,     /* 5G: the MIB says that there is no SIB1 here, so no phone can start on this cell */
    CELLSCAN_F_GSM = 64, CELLSCAN_F_UMTS = 128,                /* 2G, 3G; none of these and not NR: 4G. MIB: its sync was read; SIB1: its name was */
};

/* Why a cell is in the list of changes ("Watch for changes"). The first that applies is what a list says (cellscan_reason()). */
enum {
    CELLSCAN_WHY_SWAPPED = 1,          /* a known frequency and code, but another tower's number          */
    CELLSCAN_WHY_MOVED   = 2,          /* a known tower's number on another frequency or with another code */
    CELLSCAN_WHY_TEST    = 4,          /* the network number that test gear uses                          */
    CELLSCAN_WHY_COUNTRY = 8,          /* a network of a country that was not here                        */
    CELLSCAN_WHY_2G      = 16,         /* 2G where there was none                                         */
    CELLSCAN_WHY_3G      = 32,
    CELLSCAN_WHY_NETWORK = 64,         /* a network that was not here                                     */
    CELLSCAN_WHY_AREA    = 128,        /* an area code that its network did not use here                  */
    CELLSCAN_WHY_LOUD    = 256,        /* much louder than before; new: the loudest of all                */
    CELLSCAN_WHY_NEW     = 512,
    CELLSCAN_WHY_GONE    = 1024,
    CELLSCAN_WHY_ODD     = 0x8000,     /* all in all: worth a look                                        */
};

typedef struct {
    int32_t  khz;          /* carrier (LTE) or SSB centre (5G)      */
    int16_t  signal_x10;   /* dB x 10, relative to this board       */
    int16_t  snr_x10;      /* dB x 10                               */
    uint16_t pci;
    uint8_t  band;
    uint8_t  flags;        /* CELLSCAN_F_*                          */
    uint8_t  nprb;         /* 4G: width in resource blocks, 0 = unknown. 5G: subcarrier spacing, kHz */
    uint8_t  ports;        /* 4G: antennas. 5G: the beam (SSB index)  */
    uint8_t  mnc_digits;   /* 2 or 3                                */
    uint8_t  nmore;        /* further operators on this cell        */
    uint16_t mcc, mnc;     /* with F_SIB1                           */
    uint32_t tac;
    uint32_t cell_id;      /* 5G: the lower 32 of 36 bits           */
    struct { uint16_t mcc, mnc; } more[4];     /* mnc bit 15: 3 digits  */
    int8_t   tdd_config, tdd_ssp;              /* with F_SIB1; -1 = not TDD */
    uint8_t  cell_id_hi;                       /* 5G: the upper 4 bits       */
    uint8_t  pad;
    uint16_t why;          /* CELLSCAN_WHY_*, in a list of changes (base.h); else 0 */
    uint16_t pad2;
} cellscan_cell_t;
/* 2G: pci is the colour code (BSIC), tac the location area, cell_id 16 bits. 3G: pci is the scrambling code, tac the location
 * area, cell_id 28 bits (controller and cell). */

typedef struct {
    uint32_t magic;
    uint16_t version, size;
    uint8_t  state;        /* CELLSCAN_ST_*                                          */
    uint8_t  kind;         /* what cells[] is from: CELLSCAN_KIND_*                  */
    uint8_t  band;         /* of that scan: its number or CELLSCAN_BAND_*             */
    uint8_t  stopped;      /* that scan was stopped (or is still running)            */
    uint8_t  pad[4];
    uint32_t elapsed_s;    /* of that scan                                           */
    uint32_t ncells;
    cellscan_cell_t cells[CELLSCAN_CELLS];
    uint32_t crc;          /* of everything before it                                */
} cellscan_box_t;

_Static_assert(sizeof(cellscan_cell_t) == 52, "mailbox layout");
_Static_assert(sizeof(cellscan_box_t) == 24 + 32 * 52 + 4, "mailbox layout");
_Static_assert(sizeof(cellscan_box_t) <= CELLSCAN_BOX_SIZE, "mailbox does not fit");

static inline uint32_t cellscan_crc(const cellscan_box_t *b)
{
    const uint8_t *p = (const uint8_t *)b;
    uint32_t c = 0xFFFFFFFFu;
    for (size_t i = 0; i < offsetof(cellscan_box_t, crc); i++) {
        c ^= p[i];
        for (int k = 0; k < 8; k++) c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1u)));
    }
    return ~c;
}

/* Copy between RAM and the mailbox. RTC slow RAM takes 32-bit accesses safely, so both go by words. may_alias: without it the
 * compiler may copy a field before the line that sets it. */
typedef uint32_t __attribute__((may_alias)) cellscan_word_t;
static inline void cellscan_box_write(cellscan_box_t *b)
{
    b->magic = CELLSCAN_MAGIC;
    b->version = CELLSCAN_VERSION;
    b->size = (uint16_t)sizeof *b;
    b->crc = cellscan_crc(b);
    volatile uint32_t *d = (volatile uint32_t *)CELLSCAN_BOX_ADDR;
    const cellscan_word_t *s = (const cellscan_word_t *)(const void *)b;
    for (size_t i = 0; i < sizeof *b / 4; i++) d[i] = s[i];
}

static inline bool cellscan_box_read(cellscan_box_t *b)
{
    const volatile uint32_t *s = (const volatile uint32_t *)CELLSCAN_BOX_ADDR;
    cellscan_word_t *d = (cellscan_word_t *)(void *)b;
    for (size_t i = 0; i < sizeof *b / 4; i++) d[i] = s[i];
    return b->magic == CELLSCAN_MAGIC && b->version == CELLSCAN_VERSION && b->size == sizeof *b &&
           b->crc == cellscan_crc(b) && b->ncells <= CELLSCAN_CELLS;
}

static inline void cellscan_box_clear(void)
{
    *(volatile uint32_t *)CELLSCAN_BOX_ADDR = 0;
}
