#include <stddef.h>
#include <stdbool.h>
#include <math.h>

#include <libopencm3/stm32/gpio.h>
#include <libopencm3/usb/usbd.h>
#include <libopencm3/usb/usbstd.h>

#include <libopencm3/stm32/desig.h> // For getting device uniq id -> usb serial

#include "usb_audio_uac1.h"
#include "usb_descriptors.h"

#include "audio_ep_next_frame.h"
#include "audio_adc.h"

static uint8_t audio_stream_cur_altsetting = 0;

/* -------------------------------------------------------------------------- */
/* DEVICE DESCRIPTOR                                                          */
/* -------------------------------------------------------------------------- */

const struct usb_device_descriptor dev_descriptor = {
    .bLength            = USB_DT_DEVICE_SIZE,
    .bDescriptorType    = USB_DT_DEVICE,
    .bcdUSB             = 0x0200,
    .bDeviceClass       = 0,      /* class at interface level */
    .bDeviceSubClass    = 0,
    .bDeviceProtocol    = 0,
    .bMaxPacketSize0    = 64,
    .idVendor           = 0x1209, /* pid.codes community VID */
    .idProduct          = 0x0002, /* your PID */
    /* Bump when descriptors change: Windows caches them per VID/PID/bcdDevice. */
    .bcdDevice          = 0x0104,
    .iManufacturer      = 1,
    .iProduct           = 2,
    .iSerialNumber       = 3,
    .bNumConfigurations = 1,
};

/* -------------------------------------------------------------------------- */
/* AUDIO CONTROL (AC) CLASS-SPECIFIC BLOCK                                    */
/* -------------------------------------------------------------------------- */

static const uint8_t audio_ac_cs[] = {
    /* Class-specific AC Interface Header */
    9,  USB_DT_CS_INTERFACE, USB_AUDIO_SUBTYPE_AC_HEADER,
    (USB_AUDIO_BCD_VERSION_1_00 & 0xFF),
    (USB_AUDIO_BCD_VERSION_1_00 >> 8),
    0x27, 0x00,      /* wTotalLength = 39 bytes */
    0x01,            /* bInCollection = 1 streaming IF */
    IFACE_AUDIO_STREAM,

    /* Input Terminal (Microphone) */
    12, USB_DT_CS_INTERFACE, USB_AUDIO_SUBTYPE_AC_INPUT_TERMINAL,
    AUDIO_INPUT_TERM_ID,
    (USB_AUDIO_TERMINAL_MICROPHONE & 0xFF),
    (USB_AUDIO_TERMINAL_MICROPHONE >> 8),
    0x00,            /* bAssocTerminal */
    0x01,            /* bNrChannels = 1 */
    0x00, 0x00,      /* wChannelConfig = mono */
    0x00,            /* iChannelNames */
    0x00,            /* iTerminal */

    /* Feature Unit: master Mute + Volume. Windows expects a microphone to
     * expose these; handled in audio_feature_unit_request(). */
    9,  USB_DT_CS_INTERFACE, USB_AUDIO_SUBTYPE_AC_FEATURE_UNIT,
    AUDIO_FEATURE_UNIT_ID,
    AUDIO_INPUT_TERM_ID,
    0x01,            /* bControlSize = 1 byte */
    USB_AUDIO_FU_MUTE | USB_AUDIO_FU_VOLUME,   /* bmaControls(0): master */
    0x00,            /* bmaControls(1): channel 1 */
    0x00,            /* iFeature */

    /* Output Terminal (USB Streaming) */
    9,  USB_DT_CS_INTERFACE, USB_AUDIO_SUBTYPE_AC_OUTPUT_TERMINAL,
    AUDIO_OUTPUT_TERM_ID,
    (USB_AUDIO_TERMINAL_STREAMING & 0xFF),
    (USB_AUDIO_TERMINAL_STREAMING >> 8),
    0x00,            /* bAssocTerminal */
    AUDIO_FEATURE_UNIT_ID,
    0x00             /* iTerminal */
};

/* -------------------------------------------------------------------------- */
/* AUDIO STREAMING (AS) ALT 1: GENERAL + FORMAT                               */
/* -------------------------------------------------------------------------- */

static const uint8_t audio_as_alt1_cs[] = {
    /* AS General */
    7,  USB_DT_CS_INTERFACE, USB_AUDIO_SUBTYPE_AS_GENERAL,
    AUDIO_OUTPUT_TERM_ID,        /* bTerminalLink */
    0x00,                        /* bDelay */
    (USB_AUDIO_FORMAT_I_PCM & 0xFF),
    (USB_AUDIO_FORMAT_I_PCM >> 8),

    /* Type I Format Descriptor */
    11, USB_DT_CS_INTERFACE, USB_AUDIO_SUBTYPE_AS_FORMAT_TYPE,
    USB_AUDIO_FORMAT_TYPE_I,
    AUDIO_NUM_CHANNELS,
    AUDIO_BYTES_PER_SAMPLE,
    AUDIO_BITS_PER_SAMPLE,
    0x01,                        /* bSamFreqType = 1 discrete frequency */
    (AUDIO_SAMPLE_RATE_HZ & 0xFF),
    (AUDIO_SAMPLE_RATE_HZ >> 8) & 0xFF,
    (AUDIO_SAMPLE_RATE_HZ >> 16) & 0xFF
};

/* -------------------------------------------------------------------------- */
/* ISOCHRONOUS ENDPOINT (DATA EP + CS EP)                                     */
/* -------------------------------------------------------------------------- */

static const uint8_t audio_cs_ep[] = {
    7,  USB_DT_CS_ENDPOINT, USB_AUDIO_SUBTYPE_EP_GENERAL,
    0x00, /* bmAttributes: no pitch, no freq control */
    0x00, /* bLockDelayUnits */
    0x00, 0x00 /* wLockDelay */
};

static const struct usb_endpoint_descriptor audio_iso_ep[] = { {
    .bLength          = USB_DT_ENDPOINT_SIZE,
    .bDescriptorType  = USB_DT_ENDPOINT,
    .bEndpointAddress = EP_AUDIO_IN,     /* 0x81 */
    /* Samples are paced by the ADC timer (crystal), not USB SOF, so the
     * endpoint is asynchronous; packet size varies by +/-1 sample. */
    .bmAttributes     = USB_ENDPOINT_ATTR_ISOCHRONOUS |
                        USB_ENDPOINT_ATTR_ASYNC,
    .wMaxPacketSize   = AUDIO_MAX_PACKET_SIZE,
    .bInterval        = 1,
    .extra            = audio_cs_ep,
    .extralen         = sizeof(audio_cs_ep),
} };

/* -------------------------------------------------------------------------- */
/* AUDIO CONTROL STATUS INTERRUPT ENDPOINT (UAC1 4.4.2.1)                     */
/* -------------------------------------------------------------------------- */

/* Lets the device tell the host that a control changed on its own (here: the
 * PTT button flipping Feature Unit mute). The host then re-reads the control
 * with GET_CUR. Widened to 9 bytes by build_config_descriptor() like every
 * other audio-class endpoint. */
static const struct usb_endpoint_descriptor audio_status_ep[] = { {
    .bLength          = USB_DT_ENDPOINT_SIZE,
    .bDescriptorType  = USB_DT_ENDPOINT,
    .bEndpointAddress = EP_AUDIO_STATUS,  /* 0x82 */
    .bmAttributes     = USB_ENDPOINT_ATTR_INTERRUPT,
    .wMaxPacketSize   = USB_AUDIO_STATUS_WORD_SIZE,
    .bInterval        = 10,               /* ms */
    .extra            = NULL,
    .extralen         = 0,
} };

/* libopencm3's DWC driver sizes the TX FIFO as max_size / 4 words (rounding
 * down), so a 2-byte packet would get no FIFO at all. Round up to a word. */
#define AUDIO_STATUS_FIFO_SIZE  ((USB_AUDIO_STATUS_WORD_SIZE + 3) & ~3)

/* -------------------------------------------------------------------------- */
/* INTERFACES                                                                 */
/* -------------------------------------------------------------------------- */

static const struct usb_interface_descriptor audio_ac_iface[] = { {
    .bLength         = USB_DT_INTERFACE_SIZE,
    .bDescriptorType = USB_DT_INTERFACE,
    .bInterfaceNumber    = IFACE_AUDIO_CONTROL,
    .bAlternateSetting   = 0,
    .bNumEndpoints       = 1,
    .bInterfaceClass     = USB_CLASS_AUDIO,
    .bInterfaceSubClass  = USB_AUDIO_SUBCLASS_AUDIOCONTROL,
    .bInterfaceProtocol  = 0,
    .iInterface          = 0,
    .endpoint            = audio_status_ep,
    .extra               = audio_ac_cs,
    .extralen            = sizeof(audio_ac_cs),
} };

static const struct usb_interface_descriptor audio_as_iface[] = {
    {   /* Alt 0: zero bandwidth */
        .bLength         = USB_DT_INTERFACE_SIZE,
        .bDescriptorType = USB_DT_INTERFACE,
        .bInterfaceNumber    = IFACE_AUDIO_STREAM,
        .bAlternateSetting   = 0,
        .bNumEndpoints       = 0,
        .bInterfaceClass     = USB_CLASS_AUDIO,
        .bInterfaceSubClass  = USB_AUDIO_SUBCLASS_AUDIOSTREAMING,
        .bInterfaceProtocol  = 0,
        .iInterface          = 0,
        .endpoint            = NULL,
        .extra               = NULL,
        .extralen            = 0,
    },
    {   /* Alt 1: active streaming */
        .bLength         = USB_DT_INTERFACE_SIZE,
        .bDescriptorType = USB_DT_INTERFACE,
        .bInterfaceNumber    = IFACE_AUDIO_STREAM,
        .bAlternateSetting   = 1,
        .bNumEndpoints       = 1,
        .bInterfaceClass     = USB_CLASS_AUDIO,
        .bInterfaceSubClass  = USB_AUDIO_SUBCLASS_AUDIOSTREAMING,
        .bInterfaceProtocol  = 0,
        .iInterface          = 0,
        .endpoint            = audio_iso_ep,
        .extra               = audio_as_alt1_cs,
        .extralen            = sizeof(audio_as_alt1_cs),
    }
};

static const struct usb_interface interfaces[] = {
    {
        .num_altsetting = 1,
        .altsetting     = audio_ac_iface,
    },
    {
        .num_altsetting = 2,
        .altsetting     = audio_as_iface,
        .cur_altsetting = &audio_stream_cur_altsetting,   /* REQUIRED */
    },
};

/* -------------------------------------------------------------------------- */
/* CONFIG DESCRIPTOR                                                          */
/* -------------------------------------------------------------------------- */

const struct usb_config_descriptor config_descriptor = {
    .bLength             = USB_DT_CONFIGURATION_SIZE,
    .bDescriptorType     = USB_DT_CONFIGURATION,
    .wTotalLength        = 0,   /* filled in by library */
    .bNumInterfaces      = 2,
    .bConfigurationValue = 1,
    .iConfiguration      = 0,
    .bmAttributes        = 0x80, /* bus powered */
    .bMaxPower           = 50,   /* 100 mA */
    .interface           = interfaces,
};

/* -------------------------------------------------------------------------- */
/* CONFIG DESCRIPTOR SERIALISATION (UAC1 9-byte endpoints)                    */
/* -------------------------------------------------------------------------- */

/*
 * UAC1 (section 4.6.1.1) requires the standard isochronous audio data
 * endpoint descriptor to be 9 bytes: the usual 7 plus bRefresh and
 * bSynchAddress. libopencm3's struct usb_endpoint_descriptor is fixed at
 * 7 bytes and its GET_DESCRIPTOR handler copies only that much. Linux
 * tolerates this; Windows' usbaudio.sys is stricter.
 *
 * So we serialise the configuration ourselves from the same structures
 * libopencm3 uses (one source of truth), widen endpoints that belong to
 * audio-class interfaces, and answer GET_DESCRIPTOR(CONFIGURATION) from a
 * control callback, which libopencm3 consults before its own handler.
 */

#define UAC1_ENDPOINT_SIZE 9

static uint8_t config_desc_buf[160];
static uint16_t config_desc_len;

static bool desc_append(uint16_t *pos, const void *src, uint16_t n)
{
    if (*pos + n > sizeof(config_desc_buf)) {
        return false;
    }
    const uint8_t *s = src;
    for (uint16_t i = 0; i < n; i++) {
        config_desc_buf[*pos + i] = s[i];
    }
    *pos += n;
    return true;
}

static void build_config_descriptor(void)
{
    const struct usb_config_descriptor *cfg = &config_descriptor;
    uint16_t pos = 0;
    bool ok = desc_append(&pos, cfg, USB_DT_CONFIGURATION_SIZE);

    for (unsigned i = 0; ok && i < cfg->bNumInterfaces; i++) {
        const struct usb_interface *itf = &cfg->interface[i];

        if (itf->iface_assoc) {
            ok = desc_append(&pos, itf->iface_assoc, itf->iface_assoc->bLength);
        }

        for (unsigned j = 0; ok && j < itf->num_altsetting; j++) {
            const struct usb_interface_descriptor *alt = &itf->altsetting[j];

            ok = desc_append(&pos, alt, USB_DT_INTERFACE_SIZE) &&
                 desc_append(&pos, alt->extra, (uint16_t)alt->extralen);

            for (unsigned k = 0; ok && k < alt->bNumEndpoints; k++) {
                const struct usb_endpoint_descriptor *ep = &alt->endpoint[k];
                uint16_t ep_start = pos;

                ok = desc_append(&pos, ep, USB_DT_ENDPOINT_SIZE);
                if (ok && alt->bInterfaceClass == USB_CLASS_AUDIO) {
                    const uint8_t sync[2] = {
                        0x00,   /* bRefresh: must be 0 for data endpoints */
                        0x00,   /* bSynchAddress: async IN needs no sync EP */
                    };
                    ok = desc_append(&pos, sync, sizeof(sync));
                    config_desc_buf[ep_start] = UAC1_ENDPOINT_SIZE;
                }
                ok = ok && desc_append(&pos, ep->extra, (uint16_t)ep->extralen);
            }
        }
    }

    /* A buffer overflow here is a build-time mistake: fail loudly. */
    while (!ok) {
    }

    config_desc_buf[2] = (uint8_t)(pos & 0xff);    /* wTotalLength */
    config_desc_buf[3] = (uint8_t)(pos >> 8);
    config_desc_len = pos;
}

static enum usbd_request_return_codes
audio_get_config_descriptor(usbd_device *dev, struct usb_setup_data *req,
                            uint8_t **buf, uint16_t *len,
                            usbd_control_complete_callback *complete)
{
    (void)dev;
    (void)complete;

    if (req->bRequest != USB_REQ_GET_DESCRIPTOR ||
        (req->wValue >> 8) != USB_DT_CONFIGURATION ||
        (req->wValue & 0xff) != 0) {
        return USBD_REQ_NEXT_CALLBACK;
    }

    *buf = config_desc_buf;
    if (*len > config_desc_len) {
        *len = config_desc_len;
    }
    return USBD_REQ_HANDLED;
}

/* -------------------------------------------------------------------------- */
/* FEATURE UNIT CONTROLS (mute / volume)                                      */
/* -------------------------------------------------------------------------- */

/* UAC1 A.9 request codes and A.10.2 Feature Unit control selectors. */
#define UAC1_SET_CUR            0x01
#define UAC1_GET_CUR            0x81
#define UAC1_GET_MIN            0x82
#define UAC1_GET_MAX            0x83
#define UAC1_GET_RES            0x84
#define UAC1_FU_MUTE_CONTROL    0x01
#define UAC1_FU_VOLUME_CONTROL  0x02

/* Volume in 1/256 dB (UAC1 5.2.2.4.3.2). Applied digitally after the
 * filter, so the host's slider really changes the recorded level. */
#define VOLUME_DB(x)    ((int16_t)((x) * 256))
#define VOLUME_MIN      VOLUME_DB(-40)
#define VOLUME_MAX      VOLUME_DB(24)
#define VOLUME_RES      VOLUME_DB(1)

static bool fu_mute;
static int16_t fu_volume = VOLUME_DB(0);

/* Set once the device drives mute itself (PTT). From then on the device's
 * state wins: a host SET_CUR is acknowledged, then reverted and reported
 * back through the status interrupt. */
static bool device_owns_mute;
static bool status_pending;

/* SOF frames (ms) to wait before reporting a reverted host request. Linux
 * caches the value it wrote only after the SET_CUR transfer returns; a status
 * interrupt arriving earlier invalidates the cache too soon and the host
 * keeps the stale value. */
#define STATUS_OVERRIDE_HOLDOFF_MS  20
static volatile uint8_t status_holdoff;

/* Readable from GDB/OpenOCD: status words delivered to the host, and host
 * mute requests reverted because the device owns mute. */
volatile uint32_t audio_status_sent;
volatile uint32_t audio_mute_overrides;

static void fu_apply(void)
{
    float gain = fu_mute ? 0.0f
                         : powf(10.0f, (float)fu_volume / (256.0f * 20.0f));
    audio_adc_set_gain(gain);
}

static enum usbd_request_return_codes
audio_feature_unit_request(usbd_device *dev, struct usb_setup_data *req,
                           uint8_t **buf, uint16_t *len,
                           usbd_control_complete_callback *complete)
{
    static uint8_t reply[2];
    const uint8_t entity  = req->wIndex >> 8;
    const uint8_t iface   = req->wIndex & 0xff;
    const uint8_t control = req->wValue >> 8;
    const uint8_t channel = req->wValue & 0xff;
    int16_t value;

    (void)dev;
    (void)complete;

    if (iface != IFACE_AUDIO_CONTROL || entity != AUDIO_FEATURE_UNIT_ID) {
        return USBD_REQ_NEXT_CALLBACK;
    }
    if (channel != 0) {
        return USBD_REQ_NOTSUPP;    /* controls are on the master channel */
    }

    if (control == UAC1_FU_MUTE_CONTROL) {
        if (req->bRequest == UAC1_SET_CUR && *len >= 1) {
            bool requested = (*buf)[0] != 0;
            if (device_owns_mute && requested != fu_mute) {
                /* Keep the button's state; make the host re-read it. */
                audio_mute_overrides++;
                status_holdoff = STATUS_OVERRIDE_HOLDOFF_MS;
                status_pending = true;
                return USBD_REQ_HANDLED;
            }
            fu_mute = requested;
            fu_apply();
            return USBD_REQ_HANDLED;
        }
        if (req->bRequest == UAC1_GET_CUR) {
            reply[0] = fu_mute;
            *buf = reply;
            *len = 1;
            return USBD_REQ_HANDLED;
        }
        return USBD_REQ_NOTSUPP;
    }

    if (control == UAC1_FU_VOLUME_CONTROL) {
        switch (req->bRequest) {
        case UAC1_SET_CUR:
            if (*len < 2) {
                return USBD_REQ_NOTSUPP;
            }
            value = (int16_t)((*buf)[0] | ((*buf)[1] << 8));
            if (value < VOLUME_MIN) {
                value = VOLUME_MIN;
            }
            if (value > VOLUME_MAX) {
                value = VOLUME_MAX;
            }
            fu_volume = value;
            fu_apply();
            return USBD_REQ_HANDLED;
        case UAC1_GET_CUR: value = fu_volume;  break;
        case UAC1_GET_MIN: value = VOLUME_MIN; break;
        case UAC1_GET_MAX: value = VOLUME_MAX; break;
        case UAC1_GET_RES: value = VOLUME_RES; break;
        default:
            return USBD_REQ_NOTSUPP;
        }
        reply[0] = (uint8_t)((uint16_t)value & 0xff);
        reply[1] = (uint8_t)((uint16_t)value >> 8);
        *buf = reply;
        if (*len > 2) {
            *len = 2;
        }
        return USBD_REQ_HANDLED;
    }

    return USBD_REQ_NOTSUPP;
}

/* -------------------------------------------------------------------------- */
/* DEVICE-INITIATED MUTE + STATUS INTERRUPT                                   */
/* -------------------------------------------------------------------------- */

static bool usb_configured;

void audio_device_set_mute(bool mute)
{
    device_owns_mute = true;
    if (fu_mute == mute) {
        return;
    }
    fu_mute = mute;
    fu_apply();
    /* Coalesces: the word only says "Feature Unit changed"; the host reads
     * the current value, so one pending notification covers any number of
     * changes. */
    status_pending = true;
}

void audio_status_poll(usbd_device *dev)
{
    static const uint8_t status_word[USB_AUDIO_STATUS_WORD_SIZE]
        __attribute__((aligned(4))) = {
        USB_AUDIO_STATUS_IRQ_PENDING | USB_AUDIO_STATUS_ORIG_AC_IF,
        AUDIO_FEATURE_UNIT_ID,
    };

    if (!status_pending || !usb_configured || status_holdoff) {
        return;
    }
    /* Returns 0 while the previous word is still waiting for the host. */
    if (usbd_ep_write_packet(dev, EP_AUDIO_STATUS, status_word,
                             sizeof(status_word)) == sizeof(status_word)) {
        status_pending = false;
        audio_status_sent++;
    }
}

static void usb_bus_reset(void)
{
    usb_configured = false;
}

/* Must be called after usbd_init() and again after every SET_CONFIGURATION,
 * because libopencm3 clears user control callbacks at that point. */
void usb_register_audio_control_handlers(usbd_device *dev)
{
    if (config_desc_len == 0) {
        build_config_descriptor();
    }
    usbd_register_control_callback(dev,
        USB_REQ_TYPE_IN | USB_REQ_TYPE_STANDARD | USB_REQ_TYPE_DEVICE,
        USB_REQ_TYPE_DIRECTION | USB_REQ_TYPE_TYPE | USB_REQ_TYPE_RECIPIENT,
        audio_get_config_descriptor);
    usbd_register_control_callback(dev,
        USB_REQ_TYPE_CLASS | USB_REQ_TYPE_INTERFACE,
        USB_REQ_TYPE_TYPE | USB_REQ_TYPE_RECIPIENT,
        audio_feature_unit_request);
    usbd_register_reset_callback(dev, usb_bus_reset);
}

/* -------------------------------------------------------------------------- */
/* STRING DESCRIPTORS                                                         */
/* -------------------------------------------------------------------------- */

/* Space to populate STM32 unique ID into as hex. */
static char usb_serial[25] = "STM32 Unique ID";

const char *usb_strings[] = {
    "Your Manufacturer",
    "STM32F411 UAC1 Microphone",
    usb_serial,
};

/* -------------------------------------------------------------------------- */
/* STREAMING: QUEUE NEXT PACKET AFTER IN TRANSFER COMPLETES                   */
/* -------------------------------------------------------------------------- */

static volatile bool audio_streaming_enabled = false;
static bool audio_priming;
static volatile uint32_t audio_write_ok;
static volatile uint32_t audio_write_failed;

/*
 * Pick how many samples to send this frame. The FIFO is filled by the ADC at
 * the crystal rate and drained here at the host's SOF rate; nudging the
 * packet size by one sample keeps the fill level near AUDIO_FIFO_TARGET.
 */
static uint32_t audio_frame_samples(uint32_t avail)
{
    const uint32_t hysteresis = AUDIO_SAMPLES_PER_FRAME / 2;

    if (avail > AUDIO_FIFO_TARGET + hysteresis) {
        audio_stats.pkt_long++;
        return AUDIO_SAMPLES_PER_FRAME + 1;
    }
    if (avail < AUDIO_FIFO_TARGET - hysteresis) {
        audio_stats.pkt_short++;
        return AUDIO_SAMPLES_PER_FRAME - 1;
    }
    return AUDIO_SAMPLES_PER_FRAME;
}

static void audio_queue_packet(usbd_device *dev)
{
    /* Word-aligned: the DWC driver copies into the FIFO as uint32_t. */
    static int16_t pcm[AUDIO_EP_FIFO_SIZE / AUDIO_BYTES_PER_SAMPLE]
        __attribute__((aligned(4)));
    static int16_t last_sample;
    uint32_t avail = audio_adc_available();
    uint32_t n;

    gpio_clear(GPIOC, GPIO13);

    if (audio_priming) {
        /* Send silence until the FIFO reaches its target level so the
         * IN-completion chain keeps running from the first frame. */
        if (avail >= AUDIO_FIFO_TARGET) {
            audio_priming = false;
        }
        n = AUDIO_SAMPLES_PER_FRAME;
        for (uint32_t i = 0; i < n; i++) {
            pcm[i] = 0;
        }
    } else {
        n = audio_frame_samples(avail);
        uint32_t got = audio_adc_read(pcm, n);
        if (got) {
            last_sample = pcm[got - 1];
        }
        /* Underrun: hold the last value rather than clicking to zero. */
        for (uint32_t i = got; i < n; i++) {
            pcm[i] = last_sample;
            audio_stats.fifo_underruns++;
        }
    }

    /* Cortex-M is little-endian, matching USB audio PCM byte order. */
    uint16_t len = (uint16_t)(n * AUDIO_BYTES_PER_SAMPLE);
    uint16_t written = audio_ep_write_next_frame(dev, EP_AUDIO_IN, pcm, len);

    if (written == len) {
        audio_write_ok++;
        gpio_set(GPIOC, GPIO13);
    } else {
        audio_write_failed++;
    }
}

/* Called on SOH at 1khz rate */
static void audio_sof_callback(void) 
{
    gpio_toggle(GPIOA, GPIO2);
    if (status_holdoff) {
        status_holdoff--;
    }
}

static void audio_in_complete(usbd_device *dev, uint8_t ep)
{
    gpio_toggle(GPIOA, GPIO1);

    if (ep == (EP_AUDIO_IN & 0x7f) && audio_streaming_enabled) {
        audio_queue_packet(dev);
    }
}

/* Altsetting callback: prime the first packet; completion callback feeds the
 * following packets. Do not also queue packets from SOF. */
static void audio_set_interface(usbd_device *dev, uint16_t iface, uint16_t alt)
{


    if (iface != IFACE_AUDIO_STREAM) {
        return;
    }

    audio_streaming_enabled = (alt == 1);
    /* Drop any packet left from the previous stream before (re)starting. */
    audio_ep_flush(EP_AUDIO_IN);
    if (audio_streaming_enabled) {
        audio_priming = true;
        audio_adc_start();
        audio_queue_packet(dev);
    } else {
        audio_adc_stop();
    }
}

/* Convert a word to 8 hex chars. */
static void word_to_hex(uint32_t w, char *dst)
{
    for (int i = 0; i < 8; i++) {
        uint8_t nib = (w >> 28) & 0xF;
        w <<= 4;
        dst[i] = (nib < 10) ? ('0' + nib) : ('A' + (nib - 10));
    }
}

/* Copy STM32 unique ID into serial location. */
void usb_set_unique_serial(void)
{
    uint32_t uid[3];

    desig_get_unique_id(uid);

    word_to_hex(uid[2], &usb_serial[0]);
    word_to_hex(uid[1], &usb_serial[8]);
    word_to_hex(uid[0], &usb_serial[16]);
    usb_serial[24] = '\0';
}

/* -------------------------------------------------------------------------- */
/* SET CONFIG CALLBACK                                                        */
/* -------------------------------------------------------------------------- */

void usb_set_config(usbd_device *usbd_dev, uint16_t wValue)
{
    (void)wValue;

    /* Pass only the transfer type here; sync type belongs in the descriptor. */
    usbd_ep_setup(usbd_dev,
                  EP_AUDIO_IN,
                  USB_ENDPOINT_ATTR_ISOCHRONOUS,
                  AUDIO_EP_FIFO_SIZE,
                  audio_in_complete);

    usbd_ep_setup(usbd_dev,
                  EP_AUDIO_STATUS,
                  USB_ENDPOINT_ATTR_INTERRUPT,
                  AUDIO_STATUS_FIFO_SIZE,
                  NULL);

    usbd_register_set_altsetting_callback(usbd_dev, audio_set_interface);
    usbd_register_sof_callback(usbd_dev, audio_sof_callback);

    /* libopencm3 flushed our control callbacks before calling us. */
    usb_register_audio_control_handlers(usbd_dev);
    usb_configured = true;
}
