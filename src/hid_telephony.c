#ifdef HID_TELEPHONY

#include <stddef.h>

#include <libopencm3/usb/hid.h>
#include <libopencm3/usb/usbd.h>
#include <libopencm3/usb/usbstd.h>

#include "hid_telephony.h"
#include "usb_descriptors.h"
#include "trace.h"
#include "ptt.h"

#define HID_REPORT_ID       1
#define HID_REPORT_LEN      2       /* report ID + one byte of bits */
#define HID_EP_MAX_PACKET   8

/* Input bits */
#define IN_HOOK_SWITCH      (1u << 0)
#define IN_PHONE_MUTE       (1u << 1)
/* Output (LED) bits */
#define LED_OFF_HOOK        (1u << 0)
#define LED_MUTE            (1u << 1)

/*
 * Mute model: the device mute (Feature Unit, what the audio actually does) is
 * the single source of truth. PTT edges set it; the app's own mute changes
 * (its Mute LED, e.g. the user clicking or using a hotkey in Teams) are
 * adopted into it. Phone Mute presses only nudge the app's display into line.
 *
 * Measured with Teams (2026-12-06): it follows OS mute changes on its own
 * ~0.35 s later, writes "unmute" to the OS endpoint when joining a call,
 * sets Off-Hook briefly when a device appears (no call), and missed 2 ms
 * Phone Mute pulses. Hence the settle time, the guard and the long press.
 */
/* Wait after a device mute change (or call start) before pressing, so an
 * app that follows the OS mute by itself gets there first. */
#define SYNC_SETTLE_MS      600
/* Hold Phone Mute this long: like a real button, not a one-frame pulse. */
#define PRESS_HOLD_MS       150
/* After a press, wait this long for the app's LED before pressing again. */
#define PRESS_WAIT_MS       1500
/* Presses per device mute change, after which we leave the app alone. */
#define MAX_PRESSES         2
/* App LED changes against the device state within this time of our own
 * change or press are the app settling (or double-toggling), not the user. */
#define GUARD_MS            1500

/* -------------------------------------------------------------------------- */
/* DESCRIPTORS                                                                */
/* -------------------------------------------------------------------------- */

static const uint8_t hid_report_desc[] = {
    0x05, 0x0B,         /* Usage Page (Telephony) */
    0x09, 0x05,         /* Usage (Headset) */
    0xA1, 0x01,         /* Collection (Application) */
    0x85, HID_REPORT_ID, /*  Report ID */
    0x15, 0x00,         /*   Logical Minimum (0) */
    0x25, 0x01,         /*   Logical Maximum (1) */
    0x75, 0x01,         /*   Report Size (1) */
    0x95, 0x01,         /*   Report Count (1) */
    0x09, 0x20,         /*   Usage (Hook Switch) */
    0x81, 0x22,         /*   Input (Data, Var, Abs, No Preferred) */
    0x09, 0x2F,         /*   Usage (Phone Mute) */
    0x81, 0x06,         /*   Input (Data, Var, Rel) */
    0x95, 0x06,         /*   Report Count (6) */
    0x81, 0x01,         /*   Input (Const): padding */
    0x05, 0x08,         /*   Usage Page (LEDs) */
    0x95, 0x03,         /*   Report Count (3) */
    0x09, 0x17,         /*   Usage (Off-Hook) */
    0x09, 0x09,         /*   Usage (Mute) */
    0x09, 0x18,         /*   Usage (Ring) */
    0x91, 0x22,         /*   Output (Data, Var, Abs, No Preferred) */
    0x95, 0x05,         /*   Report Count (5) */
    0x91, 0x01,         /*   Output (Const): padding */
    0xC0,               /* End Collection */
};

static const struct {
    struct usb_hid_descriptor hid;
    struct {
        uint8_t  bReportDescriptorType;
        uint16_t wDescriptorLength;
    } __attribute__((packed)) report;
} __attribute__((packed)) hid_function = {
    .hid = {
        .bLength         = sizeof(hid_function),
        .bDescriptorType = USB_HID_DT_HID,
        .bcdHID          = 0x0111,
        .bCountryCode    = 0,
        .bNumDescriptors = 1,
    },
    .report = {
        .bReportDescriptorType = USB_HID_DT_REPORT,
        .wDescriptorLength     = sizeof(hid_report_desc),
    },
};

static const struct usb_endpoint_descriptor hid_ep[] = { {
    .bLength          = USB_DT_ENDPOINT_SIZE,
    .bDescriptorType  = USB_DT_ENDPOINT,
    .bEndpointAddress = EP_HID_IN,
    .bmAttributes     = USB_ENDPOINT_ATTR_INTERRUPT,
    .wMaxPacketSize   = HID_EP_MAX_PACKET,
    .bInterval        = 4,      /* ms */
} };

const struct usb_interface_descriptor hid_tel_iface[] = { {
    .bLength            = USB_DT_INTERFACE_SIZE,
    .bDescriptorType    = USB_DT_INTERFACE,
    .bInterfaceNumber   = IFACE_HID,
    .bAlternateSetting  = 0,
    .bNumEndpoints      = 1,
    .bInterfaceClass    = USB_CLASS_HID,
    .bInterfaceSubClass = USB_HID_SUBCLASS_NO,
    .bInterfaceProtocol = USB_HID_INTERFACE_PROTOCOL_NONE,
    .iInterface         = 0,
    .endpoint           = hid_ep,
    .extra              = &hid_function,
    .extralen           = sizeof(hid_function),
} };

/* -------------------------------------------------------------------------- */
/* STATE                                                                      */
/* -------------------------------------------------------------------------- */

volatile struct hid_tel_stats hid_tel_stats;

static bool configured;
static uint8_t leds;            /* last output report from the host */
static uint8_t idle_rate;
static uint32_t now_ms;         /* counted in USB SOFs */

static bool last_dev_mute = true;
static bool latched_open;          /* unmuted from the app, not by PTT */
static uint32_t last_change_ms;     /* our mute change, call start or press */
static uint32_t next_check_ms;
static uint8_t presses_left;
static bool press_held;
static uint32_t release_ms;

/* Small queue of input-report bytes (the byte after the report ID). */
#define TXQ_LEN 4
static uint8_t txq[TXQ_LEN];
static uint8_t txq_head, txq_count;

static bool in_call(void)
{
    return (leds & LED_OFF_HOOK) != 0;
}

static uint8_t input_bits(void)
{
    return in_call() ? IN_HOOK_SWITCH : 0;
}

static void txq_push(uint8_t bits)
{
    if (txq_count < TXQ_LEN) {
        txq[(txq_head + txq_count) % TXQ_LEN] = bits;
        txq_count++;
    }
}

/* Start a fresh sync attempt after delay_ms. */
static void schedule_sync(uint32_t delay_ms)
{
    last_change_ms = now_ms;
    next_check_ms = now_ms + delay_ms;
    presses_left = MAX_PRESSES;
}

static bool app_muted(void)
{
    return (leds & LED_MUTE) != 0;
}

/* -------------------------------------------------------------------------- */
/* CONTROL REQUESTS                                                           */
/* -------------------------------------------------------------------------- */

static void host_set_leds(uint8_t new_leds)
{
    bool was_in_call = in_call();
    uint8_t old_leds = leds;

    hid_tel_stats.set_reports++;
    TRACE(TR_HID_LEDS, new_leds, old_leds);
    leds = new_leds;
    hid_tel_stats.leds = new_leds;

    if (!in_call()) {
        if (was_in_call) {
            /* Call ended. Teams clears Mute ~35 ms before Off-Hook when it
             * hangs up, which looked like a user unmute: go back to the
             * button so the mic is never left live after a call. */
            audio_device_set_mute(!ptt_pressed());
            last_dev_mute = audio_device_muted();
            latched_open = false;
        }
        return;
    }
    if (!was_in_call) {
        /* Call start: the device state wins; bring the app into line. */
        schedule_sync(SYNC_SETTLE_MS);
        return;
    }
    if (!((new_leds ^ old_leds) & LED_MUTE) ||
        app_muted() == audio_device_muted()) {
        return;
    }
    if ((int32_t)(now_ms - last_change_ms) < (int32_t)GUARD_MS) {
        return;     /* app still settling; the sync check will sort it out */
    }
    /* The user changed mute in the app: adopt it. */
    TRACE(TR_HID_ADOPT, app_muted(), 0);
    audio_device_set_mute(app_muted());
    last_dev_mute = app_muted();
    latched_open = !app_muted();
}

static enum usbd_request_return_codes
hid_control_request(usbd_device *dev, struct usb_setup_data *req,
                    uint8_t **buf, uint16_t *len,
                    usbd_control_complete_callback *complete)
{
    static uint8_t reply[HID_REPORT_LEN];
    const uint8_t type = req->bmRequestType & USB_REQ_TYPE_TYPE;

    (void)dev;
    (void)complete;

    if ((req->wIndex & 0xff) != IFACE_HID) {
        return USBD_REQ_NEXT_CALLBACK;
    }

    if (type == USB_REQ_TYPE_STANDARD) {
        if (req->bRequest != USB_REQ_GET_DESCRIPTOR) {
            return USBD_REQ_NEXT_CALLBACK;
        }
        switch (req->wValue >> 8) {
        case USB_HID_DT_REPORT:
            *buf = (uint8_t *)hid_report_desc;
            if (*len > sizeof(hid_report_desc)) {
                *len = sizeof(hid_report_desc);
            }
            return USBD_REQ_HANDLED;
        case USB_HID_DT_HID:
            *buf = (uint8_t *)&hid_function;
            if (*len > sizeof(hid_function)) {
                *len = sizeof(hid_function);
            }
            return USBD_REQ_HANDLED;
        default:
            return USBD_REQ_NOTSUPP;
        }
    }

    if (type != USB_REQ_TYPE_CLASS) {
        return USBD_REQ_NEXT_CALLBACK;
    }

    const uint8_t report_type = req->wValue >> 8;
    const uint8_t report_id = req->wValue & 0xff;

    switch (req->bRequest) {
    case USB_HID_REQ_TYPE_SET_IDLE:
        idle_rate = req->wValue >> 8;
        return USBD_REQ_HANDLED;

    case USB_HID_REQ_TYPE_GET_IDLE:
        reply[0] = idle_rate;
        *buf = reply;
        *len = 1;
        return USBD_REQ_HANDLED;

    case USB_HID_REQ_TYPE_SET_REPORT:
        if (report_type != USB_HID_REPORT_TYPE_OUTPUT ||
            report_id != HID_REPORT_ID) {
            return USBD_REQ_NOTSUPP;
        }
        /* With report IDs the data starts with the ID. */
        if (*len >= 2 && (*buf)[0] == HID_REPORT_ID) {
            host_set_leds((*buf)[1]);
        } else if (*len == 1) {
            host_set_leds((*buf)[0]);
        } else {
            return USBD_REQ_NOTSUPP;
        }
        return USBD_REQ_HANDLED;

    case USB_HID_REQ_TYPE_GET_REPORT:
        if (report_id != HID_REPORT_ID) {
            return USBD_REQ_NOTSUPP;
        }
        reply[0] = HID_REPORT_ID;
        if (report_type == USB_HID_REPORT_TYPE_INPUT) {
            reply[1] = input_bits();
        } else if (report_type == USB_HID_REPORT_TYPE_OUTPUT) {
            reply[1] = leds;
        } else {
            return USBD_REQ_NOTSUPP;
        }
        *buf = reply;
        if (*len > HID_REPORT_LEN) {
            *len = HID_REPORT_LEN;
        }
        return USBD_REQ_HANDLED;

    default:
        return USBD_REQ_NOTSUPP;
    }
}

/* -------------------------------------------------------------------------- */
/* USB PLUMBING                                                               */
/* -------------------------------------------------------------------------- */

void hid_tel_register_control(usbd_device *dev)
{
    /* Standard GET_DESCRIPTOR and class requests addressed to an interface;
     * requests for other interfaces fall through to the next handler. */
    usbd_register_control_callback(dev,
        USB_REQ_TYPE_INTERFACE, USB_REQ_TYPE_RECIPIENT,
        hid_control_request);
}

void hid_tel_set_config(usbd_device *dev)
{
    /* libopencm3 sizes the TX FIFO as max_size / 4 words. */
    usbd_ep_setup(dev, EP_HID_IN, USB_ENDPOINT_ATTR_INTERRUPT,
                  HID_EP_MAX_PACKET, NULL);
    txq_count = 0;
    configured = true;
}

void hid_tel_reset(void)
{
    configured = false;
    leds = 0;
    hid_tel_stats.leds = 0;
    txq_count = 0;
    press_held = false;
}

void hid_tel_sof(void)
{
    now_ms++;
}

/* -------------------------------------------------------------------------- */
/* MUTE ENFORCEMENT                                                           */
/* -------------------------------------------------------------------------- */

bool hid_tel_in_call(void)
{
    return in_call();
}

bool hid_tel_latched_open(void)
{
    return latched_open && !audio_device_muted();
}

void hid_tel_poll(usbd_device *dev)
{
    static uint8_t report[HID_REPORT_LEN] __attribute__((aligned(4)));
    bool dev_mute = audio_device_muted();

    if (!configured) {
        return;
    }

    if (dev_mute != last_dev_mute) {
        /* PTT (or the host) changed the device mute. */
        last_dev_mute = dev_mute;
        latched_open = false;
        schedule_sync(SYNC_SETTLE_MS);
    }

    if (press_held && (int32_t)(now_ms - release_ms) >= 0) {
        press_held = false;
        txq_push(input_bits());
    }

    if (txq_count) {
        report[0] = HID_REPORT_ID;
        report[1] = txq[txq_head];
        /* Returns 0 while the previous report is still waiting. */
        if (usbd_ep_write_packet(dev, EP_HID_IN, report, sizeof(report)) ==
            sizeof(report)) {
            txq_head = (txq_head + 1) % TXQ_LEN;
            txq_count--;
            hid_tel_stats.reports_sent++;
            TRACE(TR_HID_REPORT, report[1], 0);
        }
        return;
    }

    if (press_held || !in_call() || app_muted() == dev_mute) {
        return;
    }
    if ((int32_t)(now_ms - next_check_ms) < 0 || presses_left == 0) {
        return;
    }

    /* Phone Mute toggles the app's mute: hold it like a real button. */
    txq_push(input_bits() | IN_PHONE_MUTE);
    press_held = true;
    release_ms = now_ms + PRESS_HOLD_MS;
    hid_tel_stats.toggles_sent++;
    TRACE(TR_HID_PRESS, app_muted(), dev_mute);
    presses_left--;
    last_change_ms = now_ms;
    next_check_ms = now_ms + PRESS_HOLD_MS + PRESS_WAIT_MS;
}

#endif /* HID_TELEPHONY */
