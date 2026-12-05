#include <stdbool.h>
#include <stddef.h>
#include <math.h>

#include <libopencm3/cm3/nvic.h>
#include <libopencm3/stm32/rcc.h>
#include <libopencm3/stm32/gpio.h>
#include <libopencm3/stm32/adc.h>
#include <libopencm3/stm32/dma.h>
#include <libopencm3/stm32/timer.h>

#include "usb_audio_uac1.h"
#include "audio_adc.h"

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

/* -------------------------------------------------------------------------- */
/* Configuration                                                              */
/* -------------------------------------------------------------------------- */

#define ADC_GPIO_PORT       GPIOB
#define ADC_GPIO_PIN        GPIO1
#define ADC_GPIO_RCC        RCC_GPIOB
#define ADC_CHANNEL_NUM     9           /* PB1 = ADC1_IN9 */

#define ADC_DMA             DMA2
#define ADC_DMA_STREAM      DMA_STREAM0
#define ADC_DMA_CHANNEL     DMA_SxCR_CHSEL_0
#define ADC_DMA_IRQ         NVIC_DMA2_STREAM0_IRQ

/* DMA ring: two halves of 1 ms each at 64 kHz -> 16 output samples/half,
 * one USB packet's worth per interrupt. */
#define ADC_HALF_SAMPLES    64
#define ADC_BUF_SAMPLES     (2 * ADC_HALF_SAMPLES)

/* Anti-alias / decimation FIR (windowed sinc, Blackman), designed at init. */
#define FIR_TAPS            95
/* -6 dB point at 0.4125 x output rate (6.6 kHz at 16 kHz): -3 dB ~6.25 kHz,
 * -60 dB just above the output Nyquist frequency. */
#define FIR_CUTOFF_HZ       (0.4125f * (float)AUDIO_SAMPLE_RATE_HZ)

/* DC blocker pole: ~6 Hz corner at 16 kHz. */
#define DC_BLOCK_R          0.9975f

/* 12-bit ADC -> 16-bit PCM. */
#define ADC_MIDSCALE        2048.0f
#define ADC_TO_PCM_GAIN     16.0f

#define TEST_TONE_HZ        1000.0f

#ifdef AUDIO_DEEMPHASIS_US
/* Optional de-emphasis: one-pole low-pass, -6 dB/octave above
 * 1 / (2 pi tau), normalised to 0 dB at DEEMPH_REF_HZ. */
#define DEEMPH_TAU_S        ((float)(AUDIO_DEEMPHASIS_US) * 1e-6f)
#define DEEMPH_REF_HZ       1000.0f
#endif

_Static_assert((AUDIO_FIFO_SIZE & (AUDIO_FIFO_SIZE - 1)) == 0,
               "AUDIO_FIFO_SIZE must be a power of two");
_Static_assert(ADC_HALF_SAMPLES % AUDIO_ADC_OVERSAMPLE == 0,
               "half buffer must hold whole decimation blocks");

/* -------------------------------------------------------------------------- */
/* State                                                                      */
/* -------------------------------------------------------------------------- */

volatile struct audio_stats audio_stats;

static volatile uint16_t adc_buf[ADC_BUF_SAMPLES];

static float fir_coeffs[FIR_TAPS];
static float fir_hist[2 * FIR_TAPS];   /* doubled delay line, no wrap in MAC */
static unsigned fir_pos;
static unsigned decim_phase;

static float dc_x1, dc_y1;

#ifdef AUDIO_DEEMPHASIS_US
static float deemph_a;      /* y += a * (x - y)              */
static float deemph_gain;   /* makes the response 0 dB at 1 kHz */
static float deemph_y;
#endif

/* Host-controlled gain (USB Feature Unit mute/volume), linear. */
static volatile float out_gain = 1.0f;

#ifdef AUDIO_TEST_TONE
static float tone_phase;
#endif

/* Single-producer (DMA ISR) / single-consumer (USB poll loop) FIFO. */
static int16_t fifo[AUDIO_FIFO_SIZE];
static volatile uint32_t fifo_head;    /* written by ISR only  */
static volatile uint32_t fifo_tail;    /* written by main only */

/* -------------------------------------------------------------------------- */
/* FIR design                                                                 */
/* -------------------------------------------------------------------------- */

static void fir_design(void)
{
    const float fc = FIR_CUTOFF_HZ / (float)AUDIO_ADC_RATE_HZ;  /* cycles/sample */
    const int mid = (FIR_TAPS - 1) / 2;
    float sum = 0.0f;

    for (int n = 0; n < FIR_TAPS; n++) {
        int k = n - mid;
        float sinc = (k == 0) ? 2.0f * fc
                              : sinf(2.0f * (float)M_PI * fc * (float)k) /
                                ((float)M_PI * (float)k);
        float w = 0.42f
                - 0.5f  * cosf(2.0f * (float)M_PI * (float)n / (FIR_TAPS - 1))
                + 0.08f * cosf(4.0f * (float)M_PI * (float)n / (FIR_TAPS - 1));
        fir_coeffs[n] = sinc * w;
        sum += fir_coeffs[n];
    }

    /* Unity gain at DC. */
    for (int n = 0; n < FIR_TAPS; n++) {
        fir_coeffs[n] /= sum;
    }
}

#ifdef AUDIO_DEEMPHASIS_US
static void deemph_design(void)
{
    const float fs = (float)AUDIO_SAMPLE_RATE_HZ;
    deemph_a = 1.0f - expf(-1.0f / (fs * DEEMPH_TAU_S));

    /* |H(w)| = a / |1 - (1-a) e^-jw|; scale so |H| = 1 at the reference. */
    const float b = 1.0f - deemph_a;
    const float w = 2.0f * (float)M_PI * DEEMPH_REF_HZ / fs;
    const float mag = deemph_a / sqrtf(1.0f - 2.0f * b * cosf(w) + b * b);
    deemph_gain = 1.0f / mag;
}
#endif

/* -------------------------------------------------------------------------- */
/* Sample processing (DMA ISR context)                                        */
/* -------------------------------------------------------------------------- */

static void fifo_push(int16_t s)
{
    uint32_t head = fifo_head;

    if (head - fifo_tail >= AUDIO_FIFO_SIZE) {
        audio_stats.fifo_overruns++;
        return;
    }
    fifo[head & (AUDIO_FIFO_SIZE - 1)] = s;
    __asm__ volatile ("dmb" ::: "memory");
    fifo_head = head + 1;
}

static int16_t clamp_pcm(float y)
{
    if (y > 32767.0f) {
        return 32767;
    }
    if (y < -32768.0f) {
        return -32768;
    }
    return (int16_t)lrintf(y);
}

static void process_block(const volatile uint16_t *src)
{
    uint16_t lo = audio_stats.adc_min;
    uint16_t hi = audio_stats.adc_max;
    const float gain = out_gain;

    for (unsigned i = 0; i < ADC_HALF_SAMPLES; i++) {
        uint16_t raw = src[i];

        if (raw < lo) {
            lo = raw;
        }
        if (raw > hi) {
            hi = raw;
        }

        /* Push into doubled delay line so taps are contiguous. */
        float x = (float)raw - ADC_MIDSCALE;
        fir_hist[fir_pos] = x;
        fir_hist[fir_pos + FIR_TAPS] = x;
        if (++fir_pos == FIR_TAPS) {
            fir_pos = 0;
        }

        if (++decim_phase < AUDIO_ADC_OVERSAMPLE) {
            continue;
        }
        decim_phase = 0;

        /* fir_hist[fir_pos .. fir_pos+TAPS-1] is oldest..newest. */
        const float *h = &fir_hist[fir_pos];
        float acc = 0.0f;
        for (unsigned t = 0; t < FIR_TAPS; t++) {
            acc += h[t] * fir_coeffs[FIR_TAPS - 1 - t];
        }

        /* DC blocker: y[n] = x[n] - x[n-1] + R*y[n-1] */
        float y = acc - dc_x1 + DC_BLOCK_R * dc_y1;
        dc_x1 = acc;
        dc_y1 = y;

#ifdef AUDIO_DEEMPHASIS_US
        deemph_y += deemph_a * (y - deemph_y);
        y = deemph_y * deemph_gain;
#endif

#ifdef AUDIO_TEST_TONE
        (void)y;
        fifo_push(clamp_pcm(sinf(tone_phase) * 30000.0f * gain));
        tone_phase += 2.0f * (float)M_PI * TEST_TONE_HZ /
                      (float)AUDIO_SAMPLE_RATE_HZ;
        if (tone_phase >= 2.0f * (float)M_PI) {
            tone_phase -= 2.0f * (float)M_PI;
        }
#else
        fifo_push(clamp_pcm(y * ADC_TO_PCM_GAIN * gain));
#endif
        audio_stats.samples_out++;
    }

    audio_stats.adc_min = lo;
    audio_stats.adc_max = hi;
    audio_stats.dma_half_blocks++;
}

void dma2_stream0_isr(void)
{
    if (dma_get_interrupt_flag(ADC_DMA, ADC_DMA_STREAM, DMA_HTIF)) {
        dma_clear_interrupt_flags(ADC_DMA, ADC_DMA_STREAM, DMA_HTIF);
        process_block(&adc_buf[0]);
    }
    if (dma_get_interrupt_flag(ADC_DMA, ADC_DMA_STREAM, DMA_TCIF)) {
        dma_clear_interrupt_flags(ADC_DMA, ADC_DMA_STREAM, DMA_TCIF);
        process_block(&adc_buf[ADC_HALF_SAMPLES]);
    }
}

/* -------------------------------------------------------------------------- */
/* Hardware control                                                           */
/* -------------------------------------------------------------------------- */

static void hw_stop(void)
{
    timer_disable_counter(TIM2);
    adc_disable_dma(ADC1);
    dma_disable_stream(ADC_DMA, ADC_DMA_STREAM);
    while (DMA_SCR(ADC_DMA, ADC_DMA_STREAM) & DMA_SxCR_EN) {
    }
    dma_clear_interrupt_flags(ADC_DMA, ADC_DMA_STREAM,
                              DMA_TCIF | DMA_HTIF | DMA_TEIF |
                              DMA_DMEIF | DMA_FEIF);
}

static void hw_start(void)
{
    hw_stop();

    dma_stream_reset(ADC_DMA, ADC_DMA_STREAM);
    dma_channel_select(ADC_DMA, ADC_DMA_STREAM, ADC_DMA_CHANNEL);
    dma_set_priority(ADC_DMA, ADC_DMA_STREAM, DMA_SxCR_PL_HIGH);
    dma_set_transfer_mode(ADC_DMA, ADC_DMA_STREAM,
                          DMA_SxCR_DIR_PERIPHERAL_TO_MEM);
    dma_set_peripheral_size(ADC_DMA, ADC_DMA_STREAM, DMA_SxCR_PSIZE_16BIT);
    dma_set_memory_size(ADC_DMA, ADC_DMA_STREAM, DMA_SxCR_MSIZE_16BIT);
    dma_enable_memory_increment_mode(ADC_DMA, ADC_DMA_STREAM);
    dma_enable_circular_mode(ADC_DMA, ADC_DMA_STREAM);
    dma_set_peripheral_address(ADC_DMA, ADC_DMA_STREAM,
                               (uint32_t)&ADC_DR(ADC1));
    dma_set_memory_address(ADC_DMA, ADC_DMA_STREAM, (uint32_t)adc_buf);
    dma_set_number_of_data(ADC_DMA, ADC_DMA_STREAM, ADC_BUF_SAMPLES);
    dma_enable_half_transfer_interrupt(ADC_DMA, ADC_DMA_STREAM);
    dma_enable_transfer_complete_interrupt(ADC_DMA, ADC_DMA_STREAM);
    dma_enable_stream(ADC_DMA, ADC_DMA_STREAM);

    /* Re-arm ADC DMA requests (also needed to recover from OVR). */
    adc_clear_overrun_flag(ADC1);
    adc_enable_dma(ADC1);

    timer_set_counter(TIM2, 0);
    timer_enable_counter(TIM2);
}

void audio_adc_init(void)
{
    fir_design();
#ifdef AUDIO_DEEMPHASIS_US
    deemph_design();
#endif

    rcc_periph_clock_enable(ADC_GPIO_RCC);
    rcc_periph_clock_enable(RCC_ADC1);
    rcc_periph_clock_enable(RCC_DMA2);
    rcc_periph_clock_enable(RCC_TIM2);

    gpio_mode_setup(ADC_GPIO_PORT, GPIO_MODE_ANALOG, GPIO_PUPD_NONE,
                    ADC_GPIO_PIN);

    /* TIM2: TRGO on update at AUDIO_ADC_RATE_HZ.
     * APB1 is prescaled (/2), so the timer clock is 2 * APB1 = 96 MHz. */
    rcc_periph_reset_pulse(RST_TIM2);
    timer_set_prescaler(TIM2, 0);
    timer_set_period(TIM2, (2 * rcc_apb1_frequency) / AUDIO_ADC_RATE_HZ - 1);
    timer_set_master_mode(TIM2, TIM_CR2_MMS_UPDATE);

    /* ADC1: 96 MHz APB2 / 4 = 24 MHz ADCCLK (max 36 MHz).
     * 84 + 12 cycles = 4 us per conversion, well inside the 15.6 us period. */
    adc_power_off(ADC1);
    adc_set_clk_prescale(ADC_CCR_ADCPRE_BY4);
    adc_disable_scan_mode(ADC1);
    adc_set_single_conversion_mode(ADC1);
    adc_set_right_aligned(ADC1);
    adc_set_sample_time(ADC1, ADC_CHANNEL_NUM, ADC_SMPR_SMP_84CYC);
    uint8_t seq[1] = { ADC_CHANNEL_NUM };
    adc_set_regular_sequence(ADC1, 1, seq);
    adc_set_dma_continue(ADC1);     /* keep issuing DMA requests (circular) */
    adc_enable_external_trigger_regular(ADC1, ADC_CR2_EXTSEL_TIM2_TRGO,
                                        ADC_CR2_EXTEN_RISING_EDGE);
    adc_enable_overrun_interrupt(ADC1);
    adc_power_on(ADC1);

    nvic_set_priority(ADC_DMA_IRQ, 0x40);
    nvic_enable_irq(ADC_DMA_IRQ);
    nvic_set_priority(NVIC_ADC_IRQ, 0x40);
    nvic_enable_irq(NVIC_ADC_IRQ);
}

/* ADC overrun: DMA requests stop until re-armed, so restart the pipeline. */
void adc_isr(void)
{
    if (adc_get_overrun_flag(ADC1)) {
        audio_stats.adc_overruns++;
        hw_start();
    }
}

void audio_adc_start(void)
{
    nvic_disable_irq(ADC_DMA_IRQ);

    fifo_head = 0;
    fifo_tail = 0;
    for (unsigned i = 0; i < 2 * FIR_TAPS; i++) {
        fir_hist[i] = 0.0f;
    }
    fir_pos = 0;
    decim_phase = 0;
    dc_x1 = 0.0f;
    dc_y1 = 0.0f;
#ifdef AUDIO_DEEMPHASIS_US
    deemph_y = 0.0f;
#endif
#ifdef AUDIO_TEST_TONE
    tone_phase = 0.0f;
#endif
    audio_stats.adc_min = 0xffff;
    audio_stats.adc_max = 0;

    hw_start();
    nvic_enable_irq(ADC_DMA_IRQ);
}

void audio_adc_stop(void)
{
    hw_stop();
}

void audio_adc_set_gain(float gain)
{
    out_gain = gain;
}

/* -------------------------------------------------------------------------- */
/* Consumer side (USB poll context)                                           */
/* -------------------------------------------------------------------------- */

uint32_t audio_adc_available(void)
{
    return fifo_head - fifo_tail;
}

uint32_t audio_adc_read(int16_t *dst, uint32_t n)
{
    uint32_t tail = fifo_tail;
    uint32_t avail = fifo_head - tail;

    if (n > avail) {
        n = avail;
    }
    __asm__ volatile ("dmb" ::: "memory");
    for (uint32_t i = 0; i < n; i++) {
        dst[i] = fifo[(tail + i) & (AUDIO_FIFO_SIZE - 1)];
    }
    __asm__ volatile ("dmb" ::: "memory");
    fifo_tail = tail + n;
    return n;
}
