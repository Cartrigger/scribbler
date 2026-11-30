/*
 * The Allwinner T113's SPI controller with a SPI-NAND flash chip on it (t113_spi.c).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef HW_ARM_T113_SPI_H
#define HW_ARM_T113_SPI_H

#include "system/memory.h"
#include "hw/core/irq.h"
#include "t113_dma.h"

typedef struct T113Spi T113Spi;

/* `drq`: the controller's request line at the DMA controller; `blk`: the chip's contents */
T113Spi *t113_spi_nand_new(MemoryRegion *sysmem, hwaddr base, qemu_irq irq, T113Dma *dma, unsigned drq, BlockBackend *blk);
void t113_spi_reset(T113Spi *s);

#endif
