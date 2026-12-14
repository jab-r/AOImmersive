<!--
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
ALL RIGHTS RESERVED
-->
# ravenna-rx — the receiver

`ravenna-rx` is this project's receiver.
One instance joins one Ravenna / AES67 stream and plays it through one DAC, in phase with every other receiver on the same PTP clock, for as long as the stream runs.

The code is in [`../receiver/`](../receiver/).
It is self-contained: it needs only libc and ALSA, and nothing from AOEther.

**Status:** the resampler and the servo are tested and measured as algorithms (below).
The receiver as a whole has not yet been compiled or run on Linux; it has only been syntax-checked on a development machine.

## Why a receiver has to keep correcting

Three clocks are involved in playing a network stream.

1. **The network clock.**
   A PTPv2 grandmaster distributes time, and every receiver's `CLOCK_TAI` follows it.
2. **The stream's timestamps.**
   The sender stamps every RTP packet with the PTP time, counted in samples, at which its first sample was taken.
   At the 1 ms packet time used here, that is 1000 timestamps per second.
3. **The DAC's sample clock.**
   This decides when samples actually leave the converter.

Timestamps say *when* each sample should play.
They do not make the DAC run at the right rate: a USB DAC or an I2S HAT has its own crystal, which is a few parts per million fast or slow, and nothing on the network can reach it.
At 20 ppm a DAC gains or loses about one sample per second against the stream.
A receiver that only aligned the start would be audibly out of phase with its neighbours within a minute.

So `ravenna-rx` runs a closed loop the whole time:

| Step | What happens |
|---|---|
| Measure | On every packet: when the next sample handed to ALSA will reach the DAC (the time now, plus the audio already queued), minus when its timestamp says it should (sampling instant plus the link offset). |
| Filter | Readings are averaged over 100 ms and passed through a slow, critically damped servo. Its output settles at the DAC crystal's own offset. |
| Correct | A band-limited interpolator trims the playout rate by that many parts per million. |

Packet arrival jitter does not disturb the reading, because a late packet finds the queue shorter by the same amount.

## The correction is interpolation, not sample dropping

The correction stage does what a DAC's oversampling filter does.
It reconstructs the waveform between the input samples with a 128-tap Kaiser-windowed sinc filter and reads it off at instants that slide smoothly against the input grid.
No sample is dropped or repeated, so the output has no step in it.

The arithmetic is double precision.
The result is requantised to 24 bits with TPDF dither.

It is deliberately not a general sample-rate converter: the trim is limited to ±1000 ppm, and it must not be used to convert between rates.

## Measured figures

Sine in, compared against the mathematically exact resampled sine, for trims from 0.5 to 500 ppm.
Error is in dB relative to the tone; the worst trim is shown.

| Sample rate | Worst, 100 Hz – 10 kHz | At 20 kHz |
|---|---|---|
| 44.1 kHz | −160 dB | −147 dB |
| 48 kHz | −161 dB | −149 dB |
| 96 kHz | −173 dB | −161 dB |
| 192 kHz | −173 dB | −175 dB |

- The complete 24-bit path measures −140.3 dBFS of noise.
  Quantising the input to 24 bits and dithering the output accounts for −140.2 dBFS on its own, so the filter adds nothing measurable.
- At a trim of exactly zero the filter is a pure delay, to within 3 × 10⁻¹⁶.
- A simulation of the servo, with ±125 µs of noise on every reading, holds the phase error near 1 µs RMS while the trim moves by about 2 ppm RMS.
  It brings a DAC that is 100 ppm off, or a start that is 3 ms off, to within one sample in about 40 s.

Reproduce all of this, on Linux or macOS, with:

```sh
cd receiver && make check
```

**What these figures are not.**
They come from the algorithms, not from a DAC.
How noisy the phase readings are on a real `snd_usb_audio` or I2S device, and so the real lock time and residual error, has not been measured.

## Build

On the receiver box (Debian, Raspberry Pi OS):

```sh
sudo apt install build-essential libasound2-dev linuxptp
cd receiver
make check      # tests; no hardware needed
make            # build/ravenna-rx
sudo make install
```

## Clock setup

`ravenna-rx` reads PTP time from `CLOCK_TAI`.
Run `ptp4l` as a slave on the stream's interface and `phc2sys` to copy the NIC's clock to the system clock:

```sh
sudo ptp4l -i eth0 -s -m &
sudo phc2sys -s eth0 -c CLOCK_REALTIME -w -m &
```

`phc2sys -w` waits for `ptp4l` and also sets the kernel's TAI offset, which `CLOCK_TAI` depends on.
On a board without hardware timestamping add `-S` to `ptp4l` and expect alignment in the tens of microseconds instead of within a sample.

If the clock is not on the sender's PTP time, `ravenna-rx` says so, plays anyway without alignment, and restarts in phase once the clock becomes usable.

## Run

```sh
sudo ravenna-rx --iface eth0 --dac hw:CARD=DAC,DEV=0 \
    --group 239.69.1.12 --channels 1 --rate 48000 \
    --link-offset-ms 5
```

| Option | Meaning |
|---|---|
| `--iface` | Interface the stream arrives on. |
| `--dac` | ALSA playback device. It must accept packed 24-bit (`S24_3LE`) at the stream's rate and channel count; [`../hardware/tier1-pi/asound.conf`](../hardware/tier1-pi/asound.conf) adapts a DAC that only takes stereo or 32-bit. |
| `--group` | The stream's multicast group. The driver's group-per-channel table is in [`driver.md`](driver.md). |
| `--port` | UDP port, default 5004. |
| `--channels`, `--rate` | Must match the stream. Defaults: 1 channel, 48000 Hz. |
| `--link-offset-ms` | How long after its timestamp a sample is played. Default 5. Use the same value on every receiver that should be in phase, and make it larger than the worst network delay. |
| `--sync` | `resample` (default) runs the loop described above. `none` passes samples through untouched, for a DAC whose clock is itself steered from PTP. |
| `--latency-us` | ALSA buffer length, default 10000. Must be at least the link offset. |
| `--rt-prio` | Run with real-time priority (1–99). Off by default. |

Every ten seconds it reports the loop:

```
ravenna-rx: sync err=+0.8 us trim=-18.42 ppm locked
```

`err` is the remaining phase error.
`trim` is this DAC's crystal offset, as measured against PTP.
Expect `acquiring` for the first half minute after a start.

## Behaviour worth knowing

- **Lost packets** are played as silence of exactly the missing length, so later samples keep their place on the timeline.
  There is no concealment fade; a lost packet is a 1 ms dropout.
- **A jump too large to slew** (more than 20 ms: the sender restarted, or its timestamps jumped) restarts playout on the timeline instead of chasing it.
- **The filter adds 64 samples of delay** (1.3 ms at 48 kHz).
  It comes out of the link offset, so it does not change when sound is heard.
- **A fixed delay inside the DAC is invisible** to the loop.
  Identical DACs cancel.
  For mixed models, give each speaker its own `--link-offset-ms`; the same option trims for speaker distance.
- **The audio queue** settles at roughly the link offset minus the network transit time.
  Raising the link offset needs a matching `--latency-us`.

## Limits

- PCM, 24-bit (`L24`) only.
  No 16-bit streams and no DSD.
- IPv4 only.
- One stream per process, and its address is given by hand.
  It does not yet listen for SAP announcements or pick a stream by name.
- No AES67 stream redundancy (ST 2022-7).

## Files

| File | Purpose |
|---|---|
| `receiver/src/ravenna_rx.c` | Socket, ALSA, start at the presentation instant, the per-packet measurement. |
| `receiver/src/sync_servo.c` | The servo. |
| `receiver/src/asrc.c` | The interpolator. |
| `receiver/src/rtp.c` | RTP header parsing and timestamp-to-PTP-time arithmetic. |
| `receiver/test/sync_bench.c` | The measurements above. |
| `receiver/test/rtp_ts_test.c` | Timestamp arithmetic across rates and wrap boundaries. |
