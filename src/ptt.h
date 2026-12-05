#pragma once

#include <stdbool.h>
#include <stdint.h>

/*
 * Push-to-talk on the Black Pill's KEY button (PA0, pressed = low).
 *
 * The button drives the USB Feature Unit mute: held = unmuted, released =
 * muted. Each change is reported to the host through the AudioControl status
 * interrupt, so the OS mixer (and anything watching it) follows the button.
 */

struct ptt_stats {
    uint32_t presses;
    uint32_t releases;
};
extern volatile struct ptt_stats ptt_stats;

/* Configures PA0 and a 1 kHz SysTick for debouncing. Starts muted. */
void ptt_init(void);

/* Call from the main loop; acts once per millisecond tick. */
void ptt_poll(void);

bool ptt_pressed(void);

/* Milliseconds since ptt_init() (SysTick). */
uint32_t ptt_millis(void);
