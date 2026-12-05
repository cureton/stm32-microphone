#pragma once

#include <stdint.h>

/*
 * Event log in RAM for debugging host interaction (EVENT_TRACE=1, on with
 * HID_TELEPHONY). Read it over SWD while the firmware runs: trace_count is
 * the total number of events; the newest is trace_buf[(trace_count - 1) %
 * TRACE_LEN]. Times are SysTick milliseconds since boot.
 */

enum trace_type {
    TR_BOOT = 1,        /* a: -           */
    TR_PTT,             /* a: pressed     */
    TR_HID_LEDS,        /* a: LED bits (0 off-hook, 1 mute, 2 ring), b: previous */
    TR_HID_PRESS,       /* a: app Mute LED at the time, b: target mute */
    TR_HID_REPORT,      /* a: input bits delivered */
    TR_UAC_SET_MUTE,    /* a: requested, b: 1 = reverted (device owns mute) */
    TR_UAC_GET_MUTE,    /* a: value returned */
    TR_DEV_MUTE,        /* a: new device mute */
    TR_UAC_NOTIFY,      /* a: - (status interrupt delivered) */
    TR_STREAM,          /* a: alt setting */
    TR_USB_RESET,
    TR_USB_CONFIG,
    TR_HID_ADOPT,       /* a: app mute adopted as device mute */
};

struct trace_event {
    uint32_t ms;
    uint8_t type;
    uint8_t a;
    uint8_t b;
    uint8_t pad;
};

#define TRACE_LEN 128

#ifdef EVENT_TRACE
void trace(uint8_t type, uint8_t a, uint8_t b);
#define TRACE(t, a, b) trace((t), (uint8_t)(a), (uint8_t)(b))
#else
#define TRACE(t, a, b) do { } while (0)
#endif
