/*
 * The Broadcom BCM43430 / BCM43438 Wi-Fi chip (modules AP6212, AP6212A) as an SDIO card:
 * scribbler_bcm43430.c.  One chip a machine.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef SCRIBBLER_BCM43430_H
#define SCRIBBLER_BCM43430_H

#include "hw/core/qdev.h"

#define TYPE_SCRIBBLER_BCM43430 "scribbler-bcm43430"

void scribbler_bcm43430_init(BusState *sdbus, qemu_irq *wake, const char *nic_model, bool has_reg_on);
/* the chip's enable line WL_REG_ON, as a qemu_irq handler (boards that switch the chip) */
void scribbler_bcm43430_reg_on(void *opaque, int n, int level);
/* joined to a network and past its key agreement: packets go through */
bool scribbler_bcm43430_up(void);

#endif
