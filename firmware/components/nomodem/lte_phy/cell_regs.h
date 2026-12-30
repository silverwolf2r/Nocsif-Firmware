/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* The REG tables of the cell the decoders work on, made at run time (cell_regs.c). PHICH: 3 REGs per group; PDCCH: per CFI the REGs in PDCCH order, each 600 * OFDM symbol + its first RE (50 PRB, normal CP). */
#ifndef CELL_REGS_H_
#define CELL_REGS_H_
#include <stdint.h>

#define CELL_REGS_MAX 390	/* CFI 3, PHICH Ng 1/6 */
#define CELL_DCI_1A_BITS 27	/* 50 PRB, FDD */
extern uint16_t (*cell_pdcch_regs)[CELL_REGS_MAX];	/* [3]: phy_mem.c */
extern uint16_t cell_pdcch_nregs[3], cell_phich_regs[13][3];
extern int cell_ports;		/* esp_sdr_dl_set_ports() */
extern int cell_regs_pci;	/* the PCI the tables are for, -1 before the first build */
#define CELL_TAB_PCI cell_regs_pci
#endif
