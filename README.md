# STM32 USB Microphone

A USB Audio Class 2 (UAC2) microphone built from an STM32F411CE board and an analog mic preamp, with a push-to-talk button
and an optional UAC1 build.
Plug it into a computer and it shows up as a standard USB microphone. No drivers needed.

![Mic preamp wired to PB1 on an STM32F411CE board, connected over USB to a host PC](docs/hardware.svg)

- **Format:** 16 kHz (wideband voice, audio up to ~6.3 kHz), mono, 16-bit PCM
- **Input:** PB1 (ADC1_IN9), sampled at 64 kHz (4× oversampled)
- **Processing:** 95-tap FIR anti-alias filter (−3 dB at 6.25 kHz), decimation by 4, DC blocker
- **USB:** full-speed isochronous IN endpoint, asynchronous (sends 15/16/17 samples per frame to track clock drift)
- **Built with:** [libopencm3](https://github.com/libopencm3/libopencm3), no vendor HAL

## How it works

```
mic ─► preamp ─► PB1 ─► ADC1 ──DMA──► ring buffer ─► FIR + ÷4 + DC block ─► FIFO ─► USB iso IN
                         ▲                                                          (1 packet / ms)
                    TIM2 @ 64 kHz
```

1. **TIM2** triggers **ADC1** at 64 kHz from the 25 MHz crystal (96 MHz system clock).
2. **DMA2 Stream0** copies conversions into a circular buffer and interrupts on each half (every 1 ms, one packet's worth of output).
3. The interrupt handler low-pass filters, keeps every 4th sample, removes the DC offset, and pushes 16-bit samples into a FIFO.
4. On each USB frame, the IN-completion callback sends the next packet. The ADC clock and the host's USB clock differ slightly, so the packet carries 15, 16 or 17 samples to keep the FIFO near its target level (about 4 ms of latency).

Capture starts when the host opens the microphone and stops when it closes it. Any packet still queued from the previous
recording is flushed first, so each recording starts with a few milliseconds of silence rather than stale audio.

The sample rate is set by `AUDIO_SAMPLE_RATE_HZ` in `src/usb_audio_uac1.h`; the ADC rate, filter cutoff, packet sizes and
latency target all follow from it.

## Hardware

| Board pin | Connects to | Purpose |
|---|---|---|
| **PB1** | Preamp `OUT` | Analog audio input (ADC1_IN9) |
| 3V3 / GND | Preamp `VDD` / `GND` | Preamp power |
| PA11 / PA12 | USB D− / D+ | USB full-speed |
| SWDIO / SWCLK / GND | ST-Link | Flashing and debugging |
| PC13 | On-board LED (active low) | Mic state: off = muted, on = live (PTT held), blinking = latched open from a call app (see [Calls](#calls-hid-telephony)) |
| PA0 | KEY button, or any button to GND | Push-to-talk (`PTT_BUTTON=1`, default): low (pressed) = unmuted, high = muted. Internal pull-up enabled |

**Preamp:** a bare electret capsule gives millivolts, far too little for the ADC, so use a mic module with a gain stage.
A **MAX9814** module (with automatic gain control, output centred around 1.25 V) works well. A MAX4466 also works.
Power it from the board's clean 3.3 V and keep its ground close to the board's ground.

The code assumes a **25 MHz HSE crystal**, as on the common "Black Pill" STM32F411CE boards.

## Building

Requirements: `arm-none-eabi-gcc` with newlib, `make`, and `openocd` for flashing.
On Debian/Ubuntu:

```sh
sudo apt install gcc-arm-none-eabi libnewlib-arm-none-eabi make openocd gdb-multiarch
```

```sh
git clone --recurse-submodules https://github.com/cureton/stm32-microphone.git
cd stm32-microphone
make -C libopencm3 TARGETS=stm32/f4      # once
make -C src                              # builds src/microphone.elf / .bin
```

### Test tone

To check the USB side without a microphone attached:

```sh
make -C src clean && make -C src TEST_TONE=1
```

This replaces the ADC data with a 1 kHz sine. Timing still comes from the real TIM2/ADC/DMA, so everything except the analog input is tested.

### De-emphasis (for pre-emphasised sources such as a radio mic)

Some sources, such as radio hand microphones, boost treble by 6 dB/octave (pre-emphasis). The firmware undoes it
with a first-order de-emphasis filter after decimation, **on by default at 750 µs**. To change or disable it:

```sh
make -C src clean && make -C src DEEMPHASIS_US=75   # other time constant (µs)
make -C src clean && make -C src DEEMPHASIS_US=0    # off, for a flat (non-pre-emphasised) mic
```

The filter is normalised to 0 dB at 1 kHz. Use 750 µs for narrowband FM voice (corner 212 Hz), or 50 / 75 µs for
FM broadcast. With 750 µs at 16 kHz it follows the ideal curve within 0.5 dB up to 3 kHz,
cutting slightly less than the ideal above that (about 2 dB less at 6 kHz).
Low frequencies are boosted by up to about 13.6 dB relative to 1 kHz, so leave some headroom in the analog input.

## Flashing

With an ST-Link connected to the SWD pins:

```sh
cd src
openocd -f interface/stlink.cfg -f target/stm32f4x.cfg \
        -c "program microphone.elf verify reset exit"
```

The board should then show up as **"STM32F411 UAC2 Microphone"** (or "UAC1 Microphone" with `UAC_VERSION=1`; USB ID `1209:0002`).

## Testing

On Linux:

```sh
arecord -l                                            # find the card
arecord -D hw:Microphone -f S16_LE -r 16000 -c 1 -d 5 test.wav
```

On Windows and macOS, select the device as the input in your sound settings.
Tested on Linux and Windows 11.
On Windows it appears under *Audio inputs and outputs* and can be selected as an input. macOS is untested.

**Windows tips:**

- **Hear it live:** run `mmsys.cpl` → *Recording* → the microphone → *Properties* → *Listen* → tick *Listen to this device*.
- **Test tone sounds faint or muffled:** turn off audio enhancements (*Properties* → *Advanced* → untick *Enable audio enhancements*,
  or *Settings → System → Sound →* the microphone → *Audio enhancements: Off*). Windows' noise suppression treats a steady tone as noise and removes most of it.
  Enhancements are fine to turn back on for speech.

## Debugging

The firmware keeps counters in a global `audio_stats` struct that you can read from GDB while it runs:

```sh
openocd -f interface/stlink.cfg -f target/stm32f4x.cfg &
gdb-multiarch -q src/microphone.elf \
  -ex 'target extended-remote :3333' -ex 'monitor halt' \
  -ex 'p audio_stats' -ex 'monitor resume' -ex 'detach' -ex 'quit'
```

| Field | Meaning |
|---|---|
| `samples_out` | Output samples produced |
| `fifo_underruns` / `fifo_overruns` | FIFO ran empty / full (should stay 0) |
| `adc_overruns` | ADC data lost because DMA fell behind (should stay 0) |
| `pkt_short` / `pkt_long` | 15- and 17-sample packets sent to correct clock drift |
| `adc_min` / `adc_max` | Raw 12-bit ADC range since capture started (useful for setting input level) |

With HID telephony (the default) there is also an **event log** of mute traffic: PTT edges, OS mute requests,
the call app's LED reports and the Phone Mute presses sent, each with a millisecond timestamp.
It is a 128-entry ring in RAM (`trace_buf`, `trace_count`, format in `src/trace.h`), readable over SWD while the firmware runs,
which makes it possible to watch how an app such as Teams behaves during a call. `EVENT_TRACE=0` leaves it out.

## Volume and mute

The device exposes **Mute** and **Volume** controls (−40 dB to +24 dB in 1 dB steps), so the host's input-level slider works.
They are applied digitally after filtering. On Linux they appear as `Mic Capture Switch` / `Mic Capture Volume`:

```sh
amixer -c Microphone -- sset Mic 0dB
```

Hosts choose their own default level when the device first appears (Linux's ALSA may pick +24 dB, and resets it whenever the descriptors change),
so check the slider if a recording sounds too loud or noisy. On Linux, `alsactl store` keeps the level across replugs.
If the analog signal itself is too weak or too strong, adjust `ADC_TO_PCM_GAIN` in `src/audio_adc.c`.

## Push-to-talk

With `PTT_BUTTON=1` (the default) a button on **PA0** (the board's KEY button, or any switch that pulls PA0 to GND) drives
the Mute control: held = unmuted, released = muted.
The device starts muted. Each change is reported to the host on an AudioControl **interrupt endpoint** (EP 0x82),
so the OS mute state follows the button without polling, and apps watching it (or a bridge to an app such as Mumble) can react.

While PTT is enabled the button owns mute: if the host or a user tries to mute or unmute the device in a way that disagrees
with the button, the device accepts the request, keeps its own state, and tells the host to read it again
(after ~20 ms, because Linux caches the value it wrote only after the request completes). Build with `PTT_BUTTON=0`
for an always-live microphone.
The one exception is a call app using the HID telephony interface: during a call, muting or unmuting in the app is
honoured (see [Calls](#calls-hid-telephony)).

## Calls (HID telephony)

Call apps such as Microsoft Teams keep their **own** mute and largely ignore the OS microphone mute, so on its own the
PTT button would leave Teams' mute icon out of step. With `HID_TELEPHONY=1` (the default, needs `PTT_BUTTON=1`) the device
also presents a HID **telephony** interface, like a headset's call buttons (interrupt IN endpoint 0x83):

| Report | Direction | Contents |
|---|---|---|
| Input 1 | Device → app | Hook Switch (mirrors the app's Off-Hook), Phone Mute (a press toggles the app's mute) |
| Output 1 | App → device | LED Off-Hook (a call is up), LED Mute (the app's mute state), LED Ring |

On Linux it binds as a plain `hidraw` device (no input events), so nothing on the desktop reacts to it.

**Mute model.** The device mute (what the audio actually does) is the single source of truth:

- **PTT press / release** sets it. The app usually follows the OS mute change by itself (Teams: ~0.35 s later); if it has
  not after 0.6 s, the device sends a Phone Mute press (held 150 ms, like a real button) to bring it into line.
- **Joining a call**: the device keeps its state (muted unless PTT is held) and pushes the app into line, even though Teams
  tries to unmute the mic when it joins.
- **Muting or unmuting in the app** (button, Ctrl+Shift+M, Ctrl+Space) during a call is **adopted**: unmuting there latches the
  mic open without holding PTT, and the LED blinks to show it. The next PTT release, a mute in the app, or the call ending
  clears it. App changes are only honoured while the app reports a call (Off-Hook).
- **Call end** always returns to the button state, so the mic is never left open after hanging up.
- For 1.5 s after the device changes mute or sends a press, app changes in the other direction are treated as the app
  settling rather than the user.

| LED | Meaning |
|---|---|
| Off | Muted |
| On | Live, PTT held (or no call app involved) |
| Blinking (2 Hz) | Live, latched open from the call app |

Tested with Teams on Windows 11. Teams accepts Phone Mute from this generic (non-certified) device, but missed presses
that were only a few milliseconds long; it also sets Off-Hook for a few seconds when the device is plugged in, with no call.
`HID_TELEPHONY=0` leaves the interface out (bcdDevice 2.04 / 1.04 instead of 2.05 / 1.05).

## USB Audio Class 1 or 2

```sh
make -C src clean && make -C src UAC_VERSION=1
```

The default is UAC2. `UAC_VERSION=1` builds a USB Audio Class 1.0 device instead (same audio, same controls).
The difference that matters is mute tracking:

| Host | UAC1 | UAC2 |
|---|---|---|
| Linux | Mute follows the button | Mute follows the button |
| Windows | Audio is muted, but the mute icon does not follow the button (the UAC1 driver ignores the interrupt endpoint) | Mute icon follows the button |

The two builds use different `bcdDevice` values (1.04 / 2.04) and product names, so Windows does not reuse cached descriptors.

## Source layout

| File | Contents |
|---|---|
| `src/main.c` | Clocks, GPIO, USB init, main loop |
| `src/audio_adc.c` | TIM2 / ADC1 / DMA capture, FIR decimator, sample FIFO |
| `src/usb_descriptors.c` | UAC1 / UAC2 descriptors and class requests, status interrupt, streaming callbacks, packet sizing |
| `src/usb_audio_uac1.h` | UAC1 constants, plus entity IDs and audio format parameters shared by both builds |
| `src/usb_audio_uac2.h` | UAC2 constants (`UAC_VERSION=2`) |
| `src/ptt.c` | KEY button push-to-talk: debounce and device-side mute |
| `src/hid_telephony.c` | HID telephony interface: call state from the app, Phone Mute presses, mute adoption |
| `src/trace.c` | RAM event log for debugging host interaction |
| `src/audio_ep_next_frame.h` | Schedules isochronous IN packets for the correct odd/even frame |

### Note on libopencm3's endpoint FIFO size

libopencm3's DWC (OTG FS) driver allocates an IN endpoint's TX FIFO as `max_size / 4` words, **rounding down**.
With 18-byte (9-sample) packets that gives a 16-byte FIFO, and the first long packet corrupts the stream.
The firmware passes a size rounded up to whole words (`AUDIO_EP_FIFO_SIZE`) when it sets up the endpoint.

### Note on UAC1 endpoint descriptors

UAC1 requires the audio data endpoint descriptor to be 9 bytes (the standard 7 plus `bRefresh` and `bSynchAddress`).
libopencm3 only emits 7-byte endpoint descriptors. In testing, both Linux and Windows accepted the 7-byte form,
but the firmware follows the spec anyway: it builds the configuration descriptor itself, from the same structures libopencm3 uses,
and serves it from a control-request callback (`usb_register_audio_control_handlers()` in `src/usb_descriptors.c`).

### Why the Feature Unit has Mute and Volume

Windows needs them. With a Feature Unit that exposed no controls, Windows loaded the driver ("working properly")
but created no recording device. Adding Mute and Volume fixed that.

If a Windows PC has seen an older build, it may have cached the old descriptors. `bcdDevice` is bumped whenever the descriptors change, but if in doubt, uninstall the device in Device Manager and plug it in again.
