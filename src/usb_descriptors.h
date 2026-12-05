#pragma once

#include <stdbool.h>
#include <libopencm3/usb/usbd.h>

/* Interface numbers */
enum {
    IFACE_AUDIO_CONTROL = 0,
    IFACE_AUDIO_STREAM  = 1,
    IFACE_HID           = 2,    /* HID_TELEPHONY builds only */
};

/* Endpoint addresses */
#define EP_AUDIO_IN     0x81    /* iso IN: audio samples */
#define EP_AUDIO_STATUS 0x82    /* interrupt IN: AC status words */
#define EP_HID_IN       0x83    /* interrupt IN: HID telephony reports */

/* Descriptors exposed to main.c */
extern const struct usb_device_descriptor  dev_descriptor;
extern const struct usb_config_descriptor config_descriptor;
extern const char *usb_strings[];

/* Called from main.c after usbd_init() */
void usb_set_config(usbd_device *dev, uint16_t wValue);
void usb_set_unique_serial(void);
void usb_register_audio_control_handlers(usbd_device *dev);


/* Change the Feature Unit mute from the device side (e.g. a PTT button) and
 * notify the host through the status interrupt endpoint. After the first
 * call the device owns mute: host SET_CUR mute requests that disagree are
 * reverted and reported back. */
void audio_device_set_mute(bool mute);

/* Current Feature Unit mute (from the host or the device). */
bool audio_device_muted(void);

/* Call from the main loop: sends a pending status interrupt when the
 * endpoint is free. */
void audio_status_poll(usbd_device *dev);
