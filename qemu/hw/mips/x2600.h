/*
 * Ingenic X2600, as found on FlashForge's Creator 5 and Creator 5 Pro mainboards.
 *
 * The chip is an X2000E's successor and keeps most of it: the two XBurst2 cores with their
 * interrupt controller, core control unit and timers, the UARTs, MSC, I2C and display are at
 * the same places and work the same way, so the machine is one of the X2000 family (x2000.h)
 * with the layout below.  What it adds - the rv32 "Victory0" core at 0x12a00000, the PDMA's
 * own small core, CAN - has no model yet: those registers read back what was written.
 *
 * Addresses and interrupts: Ingenic's X2600 kernel 5.10 SDK (module_drivers/dts/x2600.dtsi,
 * arch/mips/xburst2/soc-x2600) and the Creator 5's own device tree, built into its kernel.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef HW_MIPS_X2600_H
#define HW_MIPS_X2600_H

#include "x2000.h"

#define X2600_GPIO      0x13601000  /* port n at + n * 0x1000 */
#define X2600_WDT       0x13630000  /* TCU0, the watchdog at its start */
#define X2600_EFUSE     0x13480000
#define X2600_USB       0x13540000  /* the second DWC2, host only (the Wi-Fi dongle's) */
#define X2600_RAM_HIGH  0x30000000  /* the second 256 MiB of memory */

#define X2600_IRQ_I2C0  59          /* I2C n: 59 - n */
#define X2600_IRQ_USB   2

extern const X2000Layout x2600_layout;

#endif
