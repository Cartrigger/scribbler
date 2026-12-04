/*
 * Nations N32G455 and N32G430 (Cortex-M4F), as far as the Klipper firmware of the FlashForge
 * Creator 5's eBoard, heaterBoard and levelBoard uses them.  What they share with GigaDevice's
 * chips is in gd32f303.c; a chip of this family is made by gd32_init(..., GD32_N32G455 or
 * GD32_N32G430, ...).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef HW_ARM_N32G4XX_H
#define HW_ARM_N32G4XX_H

#include "gd32f303.h"

#define N32G455_HZ      144000000
#define N32G430_HZ      128000000
#define N32_NIRQ        96          /* the N32G455 has 83; the N32G430's table is not known */
#define N32G455_USART1_IRQ  37
#define N32G430_USART1_IRQ  36
/* where FlashForge's boot stage puts the application (the start of a firmware package's .hex) */
#define N32G455_APP     0x08010000
#define N32G430_APP     0x08004000

typedef struct N32 N32;

/* the chip's memory and peripherals, into s->mem; before the processor is made */
void n32_map(GD32State *s, Object *owner, const char *name);
/* its interrupt lines; after the processor is made */
void n32_connect(GD32State *s);
void n32_reset(GD32State *s);
/*
 * The application is at APP (its vector table); STAGE: FlashForge's boot stage is in front of
 * it and holds the chip after power-on and reset until it is woken (see n32g4xx.c)
 */
void n32_set_app(GD32State *s, uint32_t app, bool stage);
/* the boot stage has the serial line; a byte from the printer for it (true: taken) */
bool n32_line_open(GD32State *s);
bool n32_line_byte(GD32State *s, uint8_t b);
/* what the board says on an N32G455's USART2 or USART3 (UART 2, 3): into its receiver */
void n32_uart_in(GD32State *s, int uart, const uint8_t *buf, int len);
void n32_uart_clear(GD32State *s, int uart);

#endif
