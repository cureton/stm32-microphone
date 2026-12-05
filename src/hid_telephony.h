#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <libopencm3/usb/usbd.h>

/*
 * HID telephony interface (HID_TELEPHONY=1): makes the device look like a
 * headset's call-control buttons to apps such as Microsoft Teams, which keep
 * their own mute state and ignore the OS microphone mute.
 *
 * Input report 1:  Hook Switch (0x0B:0x20, mirrors the host's Off-Hook LED)
 *                  Phone Mute  (0x0B:0x2F, a press toggles the app's mute)
 * Output report 1: LED Off-Hook (0x08:0x17), Mute (0x08:0x09), Ring (0x08:0x18)
 *
 * The device mute stays the single source of truth (see hid_telephony.c):
 * during a call, Phone Mute presses bring the app's mute into line with it,
 * and mute changes made in the app are adopted into it.
 */

struct hid_tel_stats {
    uint32_t set_reports;   /* output reports received from the host */
    uint32_t toggles_sent;  /* Phone Mute presses sent */
    uint32_t reports_sent;  /* input reports delivered */
    uint8_t  leds;          /* last output report: bit0 off-hook, bit1 mute, bit2 ring */
};
extern volatile struct hid_tel_stats hid_tel_stats;

extern const struct usb_interface_descriptor hid_tel_iface[];

/* USB plumbing, called from usb_descriptors.c. */
void hid_tel_register_control(usbd_device *dev);
void hid_tel_set_config(usbd_device *dev);
void hid_tel_reset(void);
void hid_tel_sof(void);

/* Main loop: sends input reports and keeps the app's mute in line. */
void hid_tel_poll(usbd_device *dev);

/* True while the host has a call up (Off-Hook LED set). */
bool hid_tel_in_call(void);

/* True while the mic is live because the user unmuted in the call app
 * (rather than holding PTT). Cleared by PTT, an app mute or the call ending. */
bool hid_tel_latched_open(void);
