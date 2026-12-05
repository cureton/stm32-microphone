#pragma once

#include <stdint.h>

/*
 * USB Audio Class 2.0 (UAC2) definitions used when building with
 * UAC_VERSION=2. Shared format parameters and entity IDs live in
 * usb_audio_uac1.h; this adds what differs in UAC2.
 *
 * References are to "Universal Serial Bus Device Class Definition for Audio
 * Devices, Release 2.0" (ADC-2).
 */

/* Interface protocol / function protocol: IP_VERSION_02_00 (A.6, A.3). */
#define UAC2_PROTOCOL                     0x20
/* Function subclass in the Interface Association descriptor (A.2). */
#define UAC2_FUNCTION_SUBCLASS_UNDEFINED  0x00
/* Function category (A.7): microphone. */
#define UAC2_CATEGORY_MICROPHONE          0x03

#define UAC2_BCD_ADC_2_00                 0x0200

/* AC descriptor subtypes that differ from or are new in UAC2 (A.9). */
#define UAC2_SUBTYPE_AC_CLOCK_SOURCE      0x0A

/* Clock source bmAttributes (4.7.2.1): internal fixed clock. */
#define UAC2_CLOCK_INTERNAL_FIXED         0x01

/* Control bitmap pairs (4.7.2): 01 = read-only, 11 = host programmable. */
#define UAC2_CTRL_RO                      0x1
#define UAC2_CTRL_RW                      0x3

/* Class-specific request codes (A.14). Direction comes from bmRequestType. */
#define UAC2_REQ_CUR                      0x01
#define UAC2_REQ_RANGE                    0x02

/* Clock Source control selectors (A.17.1). */
#define UAC2_CS_SAM_FREQ_CONTROL          0x01
#define UAC2_CS_CLOCK_VALID_CONTROL       0x02

/* Feature Unit control selectors (A.17.7). */
#define UAC2_FU_MUTE_CONTROL              0x01
#define UAC2_FU_VOLUME_CONTROL            0x02

/* Interrupt data message (6.1, Table 6-1): bInfo, bAttribute, wValue,
 * wIndex. bInfo 0 = class-specific, originator is an interface entity. */
#define UAC2_INTERRUPT_MSG_SIZE           6
#define UAC2_INTERRUPT_INFO_IFACE         0x00

/* Clock source entity ID (shares the ID space with the UAC1 topology). */
#define AUDIO_CLOCK_SOURCE_ID             0x04
