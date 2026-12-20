/* SPDX-License-Identifier: GPL-3.0-only WITH GPL-3.0-linking-exception */
#include "fm1_device.h"
#define REG32(address) (*(volatile uint32_t *)(address))
#define TIMER4_CONTROL REG32(0x10800U)
#define TIMER4_COUNT REG32(0x10804U)
#define TIMER4_PERIOD REG32(0x10808U)
#define TIMER5_CONTROL REG32(0x10900U)
#define TIMER5_COUNT REG32(0x10904U)
#define TIMER5_PERIOD REG32(0x10908U)

#define TIMER_CLEAR_PENDING 0x4000U
#define TIMER5_IRQ 63U

static void (*input_scan)(void);

static FM1_AUDIO_CODE __attribute__((interrupt(""))) void fm1_panel_irq(void)
{
    TIMER5_CONTROL |= TIMER_CLEAR_PENDING;
    if (input_scan)
        input_scan();
}

void fm1_device_start(void (*scan)(void))
{
    /* TIMER4: free-running 24 MHz timebase; TIMER5: 10 kHz input scan. */
    TIMER4_CONTROL = 0;
    TIMER4_PERIOD = 0xffffffffU;
    TIMER4_COUNT = 0;
    TIMER4_CONTROL = TIMER_CLEAR_PENDING | 0x0009U;
    fm1_device_adc_register(3U); /* PB01 battery */
    fm1_device_adc_register(4U); /* PB06 master */
    input_scan = scan;
    TIMER5_CONTROL = TIMER_CLEAR_PENDING;
    TIMER5_COUNT = 0;
    TIMER5_PERIOD = 600U;
    fm1_device_irq_attach(TIMER5_IRQ, fm1_panel_irq, 5U);
    TIMER5_CONTROL = TIMER_CLEAR_PENDING | 0x0019U;
}
