#pragma once

#include <stdint.h>

#include "usb_audio_uac1.h"

/*
 * ADC audio capture for the UAC1 microphone.
 *
 *   PB1 (ADC1_IN9) <- analog mic preamp (e.g. MAX9814), biased mid-rail
 *   TIM2 TRGO      -> triggers ADC1 at AUDIO_ADC_RATE_HZ (4x oversampled)
 *   DMA2 Stream0   -> circular buffer, half/full interrupts
 *   ISR            -> FIR low-pass + decimate by 4 + DC block -> int16 FIFO
 *
 * The USB side pulls samples with audio_adc_read(). Because the ADC is
 * clocked from the crystal (not USB SOF), the endpoint is asynchronous and
 * the USB code sends N-1/N/N+1 samples per frame to keep the FIFO level steady.
 *
 * Build with -DAUDIO_TEST_TONE to replace the ADC samples with a 1 kHz sine
 * (still paced by TIM2/DMA, so the whole pipeline is exercised).
 */

#define AUDIO_ADC_OVERSAMPLE    4
#define AUDIO_ADC_RATE_HZ       (AUDIO_SAMPLE_RATE_HZ * AUDIO_ADC_OVERSAMPLE)

/* Output FIFO (int16 samples at AUDIO_SAMPLE_RATE_HZ). Must be a power of two. */
#define AUDIO_FIFO_SIZE         512
/* Target FIFO fill level in samples: 4 ms of latency. */
#define AUDIO_FIFO_TARGET       (AUDIO_SAMPLE_RATE_HZ * 4 / 1000)

/* Statistics, readable from GDB: `p audio_stats` */
struct audio_stats {
    uint32_t dma_half_blocks;   /* DMA half-buffers processed            */
    uint32_t samples_out;       /* output samples pushed into FIFO       */
    uint32_t fifo_overruns;     /* samples dropped, FIFO full            */
    uint32_t fifo_underruns;    /* samples padded, FIFO empty            */
    uint32_t adc_overruns;      /* ADC OVR events (DMA too slow)          */
    uint32_t pkt_short;         /* packets sent with N-1 samples         */
    uint32_t pkt_long;          /* packets sent with N+1 samples         */
    uint16_t adc_min;           /* raw ADC min/max since start           */
    uint16_t adc_max;
};

extern volatile struct audio_stats audio_stats;

void audio_adc_init(void);
void audio_adc_start(void);
void audio_adc_stop(void);

/* Linear output gain applied after filtering (0 = mute, 1 = unity). */
void audio_adc_set_gain(float gain);

/* Number of output samples waiting in the FIFO. */
uint32_t audio_adc_available(void);

/* Pop up to n samples into dst; returns number actually read. */
uint32_t audio_adc_read(int16_t *dst, uint32_t n);
