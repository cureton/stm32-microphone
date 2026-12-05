#include <libopencm3/cm3/nvic.h>
#include <libopencm3/cm3/systick.h>
#include <libopencm3/stm32/gpio.h>
#include <libopencm3/stm32/rcc.h>

#include "ptt.h"
#include "usb_descriptors.h"
#include "trace.h"

#define PTT_PORT        GPIOA
#define PTT_PIN         GPIO0
#define PTT_DEBOUNCE_MS 10

volatile struct ptt_stats ptt_stats;

static volatile uint32_t systick_ms;
static uint32_t last_ms;
static bool stable_pressed;
static uint8_t same_count;

void sys_tick_handler(void)
{
    systick_ms++;
}

void ptt_init(void)
{
    rcc_periph_clock_enable(RCC_GPIOA);
    /* KEY shorts PA0 to GND; no external pull-up on the Black Pill. */
    gpio_mode_setup(PTT_PORT, GPIO_MODE_INPUT, GPIO_PUPD_PULLUP, PTT_PIN);

    systick_set_clocksource(STK_CSR_CLKSOURCE_AHB);
    systick_set_reload(rcc_ahb_frequency / 1000 - 1);
    systick_clear();
    systick_interrupt_enable();
    systick_counter_enable();

    stable_pressed = false;
    TRACE(TR_BOOT, 0, 0);
    audio_device_set_mute(true);
}


void ptt_poll(void)
{
    uint32_t now = systick_ms;

    if (now == last_ms) {
        return;
    }
    last_ms = now;

    bool raw_pressed = gpio_get(PTT_PORT, PTT_PIN) == 0;

    if (raw_pressed == stable_pressed) {
        same_count = 0;
        return;
    }
    /* Accept a new level only after it has held for the debounce time. */
    if (++same_count < PTT_DEBOUNCE_MS) {
        return;
    }
    same_count = 0;
    stable_pressed = raw_pressed;

    if (stable_pressed) {
        ptt_stats.presses++;
    } else {
        ptt_stats.releases++;
    }
    TRACE(TR_PTT, stable_pressed, 0);
    /* Edges only: between presses the mute may be changed from the call
     * app (HID telephony), and the next press or release resyncs it. */
    audio_device_set_mute(!stable_pressed);
}

uint32_t ptt_millis(void)
{
    return systick_ms;
}

bool ptt_pressed(void)
{
    return stable_pressed;
}
