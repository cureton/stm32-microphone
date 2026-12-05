PROJECT = microphone
BUILD_DIR = bin

SHARED_DIR = 
CFILES = main.c usb_descriptors.c audio_adc.c ptt.c hid_telephony.c trace.c
CFILES += 
AFILES +=
LDLIBS+= -lm

# `make TEST_TONE=1` replaces ADC samples with a 1 kHz sine (still ADC-paced).
ifeq ($(TEST_TONE),1)
TGT_CFLAGS += -DAUDIO_TEST_TONE
endif

# First-order de-emphasis with time constant DEEMPHASIS_US microseconds
# (750 = narrowband FM voice, 50/75 = FM broadcast). Default 750 for the
# pre-emphasised radio hand mic; `make DEEMPHASIS_US=0` turns it off.
# Run `make clean` when changing it: objects do not depend on these flags.
DEEMPHASIS_US ?= 750
ifneq ($(filter-out 0,$(DEEMPHASIS_US)),)
TGT_CFLAGS += -DAUDIO_DEEMPHASIS_US=$(DEEMPHASIS_US)
endif

# PTT on the Black Pill KEY button (PA0): held = unmuted, released = muted,
# reported to the host via the AudioControl status interrupt. On by default;
# `make PTT_BUTTON=0` keeps the mic always live. `make clean` when changing.
PTT_BUTTON ?= 1
ifeq ($(PTT_BUTTON),1)
TGT_CFLAGS += -DPTT_BUTTON
endif

# HID telephony interface (Phone Mute / Hook Switch, LED Mute / Off-Hook) so
# call apps such as Teams follow the PTT. Needs PTT_BUTTON=1. On by default;
# `make HID_TELEPHONY=0` to leave it out. `make clean` when changing.
HID_TELEPHONY ?= 1
ifeq ($(PTT_BUTTON)$(HID_TELEPHONY),11)
TGT_CFLAGS += -DHID_TELEPHONY
# RAM event log of PTT / HID / UAC mute traffic, read over SWD (trace.h).
EVENT_TRACE ?= 1
ifeq ($(EVENT_TRACE),1)
TGT_CFLAGS += -DEVENT_TRACE
endif
endif

# USB Audio Class version: 2 (default) or 1 (`make UAC_VERSION=1`).
# Windows' UAC2 driver acts on mute change notifications (the PTT button);
# its UAC1 driver ignores them. `make clean` when changing.
UAC_VERSION ?= 2
ifeq ($(UAC_VERSION),2)
TGT_CFLAGS += -DAUDIO_UAC2
endif

# TODO - you will need to edit these two lines!
DEVICE=STM32F411CE
#OOCD_FILE = board/stm32f4discovery.cfg
OOCD_INTERFACE = stlink-v2
OOCD_TARGET = stm32f4x



# You shouldn't have to edit anything below here.
VPATH += $(SHARED_DIR)
INCLUDES += $(patsubst %,-I%, . $(SHARED_DIR))
OPENCM3_DIR=../libopencm3

include $(OPENCM3_DIR)/mk/genlink-config.mk
include ../rules.mk
include $(OPENCM3_DIR)/mk/genlink-rules.mk

