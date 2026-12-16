<!--
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
ALL RIGHTS RESERVED
-->
# ravenna-rx — the receiver

`ravenna-rx` is this project's receiver.
One instance joins one Ravenna / AES67 stream, or several mono streams that become the channels of one DAC, and plays it in phase with every other receiver on the same PTP clock, for as long as the stream runs.

The code is in [`../receiver/`](../receiver/).
It is self-contained: it needs only libc and ALSA, and nothing from AOEther.

**Status:** the PCM resampler, the DSD re-modulator and the servo are tested and measured as algorithms (below).
The receiver compiles without warnings on Debian 12, 13 and unstable and on Ubuntu 22.04 and 24.04 (in containers; arm64, and x86-64 on Ubuntu 24.04), but it has not yet been run with a real DAC, or on a clock that follows PTP.
It has played real streams over a wired network and over Wi-Fi into a pretend DAC that notes when each sample would be heard; see "When the hardware falls short".
In a Debian 13 container it has received real RTP streams with ALSA recording instead of playing: one, two, three and eight mono streams came out with every sample in its place (`make check-stream`).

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

## Several mono streams into one DAC

Both senders here put each speaker in its own mono stream.
A stereo (or larger) DAC plays several of them at once:

```sh
sudo ravenna-rx --iface eth0 --dac hw:CARD=DAC,DEV=0 \
    --group 239.69.1.10,239.69.1.11
```

The first address feeds the DAC's channel 1, the second channel 2, and so on.
Any pair works, not only left and right: one box can play both side surrounds, another a pair of heights.
Giving the same address twice plays one stream on both channels.
`--channels` is not needed; each group is one mono channel.

How the streams are joined:

- **By timestamp.**
  Equal RTP timestamps mean the same PTP instant, so samples are placed by timestamp and every frame sent to the DAC holds the same instant of each stream.
  After that the channels share one DAC clock and one correction, so they cannot drift apart.
- **A lost packet** is silence in that channel only, of exactly the missing length.
- **A stream that stops** is waited for once, for half the link offset (50 ms at most), and then plays as silence while the others carry on.
  When it returns it is back in place within a packet or two.
- **In DSD (`--dop`)** a missing channel gets DSD silence under the other channels' markers, so the DAC stays in DSD mode.

The streams must share one sample rate, one port and one PTP clock.
Linux limits a socket to 20 groups unless `net.ipv4.igmp_max_memberships` is raised.

## DSD

A 1-bit DSD stream cannot be interpolated directly.
On a DAC with its own crystal, keeping DSD in phase therefore takes three steps (`--dop` with the default `--sync resample`):

1. **Decode.** The bits are low-passed to a multi-bit signal at one eighth of the DSD rate (352.8 kHz for DSD64). The filter is flat to about 40 kHz and removes the recording's ultrasonic noise above about 100 kHz.
2. **Interpolate.** The same interpolator as PCM trims the rate.
3. **Re-modulate.** The result is upsampled by eight and turned back into 1-bit DSD by a 7th-order sigma-delta modulator.

What reaches the DAC is DSD at the DAC's own rate.
**It is not the original bitstream.**
Every bit is regenerated, and the modulator's noise is added to the recording's.
This is the same kind of processing HQPlayer and similar tools do, with a simpler modulator.

With `--dop --sync clock` the stream reaches the DAC bit for bit and the DAC's clock is steered instead (see "Steering the DAC clock").
With `--dop --sync none` it is also bit for bit, but nothing is corrected, so a free-running DAC will drift.

### Measured figures, DSD64

Reference DSD is made from a sine, passed through all three steps, and analysed in the 0–20 kHz band.
Levels are relative to DSD full scale; SACD's reference level is −6 dB on this scale and its permitted peak is −3 dB.

| Case | Noise + distortion, 0–20 kHz |
|---|---|
| The modulator alone (what one pass of 7th-order modulation costs) | −121 dB |
| Full path, 1 kHz at −6 dB, trims of 0, +20, −200, +500 ppm | −117 dB |
| Full path, 10 kHz and 19 kHz at −6 dB | −118 dB |
| Full path, 1 kHz at −60 dB | −116 dB |
| Full path, 1 kHz and 19 kHz at −3 dB (SACD peak level) | −115 dB, −119 dB |
| Full path, 1 kHz at −2.5 dB | −114 dB |

- Tone level is preserved to within 0.01 dB, and timing to within a fraction of one DSD bit.
- The modulator overloads between −2.5 dB and −1.9 dB.
  That is above SACD's permitted peak, but a recording that exceeds the specification would distort.
- For scale: a good DSD64 recording's own audio-band noise is around −120 dB, so this path roughly doubles it.
  That is far below audibility, and it is also not nothing.

`make check` reproduces these as `dsd-bench`.
They are measured on DSD made by this project's own modulator, not on commercial recordings, and not through a DAC.

### Processor load

The DSD path is much heavier than PCM, because the modulator runs at 2.8 MHz.
One channel of DSD64 runs at 10 to 12 times real time on one core of an Apple M1 Max.

| Board | One channel of DSD64 | Comment |
|---|---|---|
| Raspberry Pi 5 | Roughly a quarter of one core (estimate) | Mono or stereo should fit; DSD128 is heavier in proportion; DSD256 will not fit on one core. |
| Raspberry Pi 4 | Roughly 60 % of one core (estimate) | Marginal. |
| i.MX 8M Plus | Slower than a Pi 4 | Not suitable; this board is the clock-steered tier and should run `--sync clock`, which does no re-modulation. |

The Pi figures are scaled from the Mac measurement by typical single-core speed ratios, not measured.
`build/dsd-bench` prints the real figure for whatever machine it runs on; run it on the target before relying on this.
The code is plain C with no vector optimisation, so there is room to improve.
PCM sync, by contrast, is negligible on any of these boards.

### Lost packets in DSD

With `--sync resample`, a lost packet is bridged in the decoded domain: the level just before the gap is held and decays toward silence, so the gap begins without a step.
With `--sync clock` or `--sync none`, lost audio is filled with DSD silence under correctly alternating DoP markers, so the DAC stays in DSD mode.

## Steering the DAC clock (`--sync clock`)

Where the DAC's master clock comes from a Skyworks Si5345 (or Si5344 / Si5342), the correction can go to the clock instead of the samples.
The measurement and the servo are the same; the servo's output, in parts per million, is written to the chip over I2C about ten times a second.
The audio then reaches the DAC bit for bit, PCM or DSD, and the processor load is negligible.

How it works, from the chip's reference manual (Rev. D, chapter 8, "DCO with Direct Register Writes"):

- Each output divider divides by a 44-bit numerator over a 32-bit denominator.
- Writing a new numerator and then the divider's update bit changes the output frequency, in the manual's words, "without any glitches", whether the chip is free-running or locked.
- `ravenna-rx` reads the divider at start, scales it so one numerator step is a few hundredths of a part per billion, and from then on writes `base / (1 + correction)`.
- On exit it puts the divider back as it found it.

Requirements:

- The divider must be configured as fractional.
  If it is in integer mode the receiver says so and stops; changing that is part of the chip's configuration.
- No kernel driver may own the chip.
  The receiver uses the plain I2C device interface and refuses to share.
- All of the DAC's clocks (system, bit and frame) must come from outputs on the steered divider.
  The wiring is in [`../hardware/tier2-imx8mp/`](../hardware/tier2-imx8mp/README.md).

**Status:** the arithmetic and the register traffic are tested against a simulated register map (`make check`, `si5345-test`).
It has never been run against a real chip, and the chip's jitter with a fractional, moving divider has not been measured.

## What was tried: correcting DSD without regenerating it

The DSD path above regenerates every bit, even when the trim is zero.
An alternative was tested and rejected: pass each original bit through, add a small multi-bit correction to it, and re-quantise the sum to one bit with a noise shaper.
With no correction that structure leaves the stream bit for bit unchanged, which is the attraction.

Result (`cd receiver && make build/dsd-passthru-bench && build/dsd-passthru-bench`), re-quantiser alone, no rate change, a −46 dB correction added to a −6 dB tone:

| Noise shaper | Outcome |
|---|---|
| Orders 2, 4, 6 at gentle settings | Stable, but the correction is never applied: no bit ever changes. |
| Order 3 | Correction applied; noise + distortion −72 dB at best. |
| Orders 5 and 7, gentlest setting | Correction applied; noise + distortion −48 to −53 dB. |
| Orders 3 to 7 at the settings a normal modulator uses | Unstable. |

Full re-modulation measures −117 dB, so this is 45 dB or more worse in every usable case, and the rate-change stage was not built.

Why it fails:

- A bit can only be flipped one way.
  When the shaper needs to raise the output and the original bit is already a one, nothing can be done and the error carries over.
  In the runs above this happened about as often as a successful flip.
- Seen from the noise shaper, the original bitstream is a full-scale wideband input.
  High-order 1-bit modulators are only stable for inputs well below full scale, which is why the working path low-passes the stream first.
- Small corrections fall into a dead zone: until the accumulated error exceeds a whole bit, no bit changes at all.

What this leaves:

- No filter can turn a 1-bit stream into a 1-bit stream on its own; anything but a pure delay gives multi-bit values, so a re-quantiser is unavoidable.
- The published work on processing in the sigma-delta domain keeps that re-quantiser and arranges it differently: bitstream adders (O'Leary and Maloberti, "Bit Stream Adder for Oversampling Coded Data", 1990), bitstream FIR filters (Kershaw, "Realization and Implementation of a Sigma-Delta Bitstream FIR Filter", 1995), and multi-bit processing at the DSD rate in workstations.
  Only the existence and outline of these was checked, from citations; the papers were not read.
- No published method for a parts-per-million rate trim in the 1-bit domain was found.
- The way to keep every original bit is to steer the DAC's clock instead (`--sync clock`).

## When the hardware falls short

Less than ideal hardware should cost delay and some precision, not dropouts.
The receiver uses the best time it can get, and every ten seconds says which, and how late the packets are:

```
ravenna-rx: clock: sender (within 1.1 ms); packets arrive 1.1 to 58.8 ms after their timestamps, of 100.0 ms allowed
```

| What the box has | Time from | In phase within | Link offset |
|---|---|---|---|
| Wire, network port with PTP timestamps | `ptp4l` and `phc2sys` | microseconds expected; not yet measured here | 5 ms |
| Wire, no PTP timestamps | `ptp4l -S` and `phc2sys` | tens of microseconds expected; not yet measured here | 5–20 ms |
| Wire, no PTP at all | the stream's own packets | under 0.1 ms measured | 5–20 ms |
| Wi-Fi | asked from the sender (`--from`) | about 1 ms at worst; see below | 100 ms |

**All receivers that play together need the same `--link-offset-ms`.**
One box on Wi-Fi therefore puts 100 ms of delay on the whole room, which does not matter for music but does for film and for playing live.
Channels on one box are always exactly in step with each other.
A millisecond is how much later sound arrives from a speaker 34 cm further away, so keep speakers that form a stereo image (the fronts) on a wire.

### Wi-Fi

Access points send multicast at a low rate, without repeating what was lost.
Measured on one ordinary network, 79 % of the audio packets were lost that way, and the rest came seconds late.
Packets addressed to one box are repeated until they arrive: none of 360,000 were lost, though some came 70 ms late.
PTP is multicast too, and suffers the same.

So a box on Wi-Fi asks the sender for its own copy:

```sh
ravenna-tx --iface eth0 --unicast ALBUM                         # on the sender
ravenna-rx --from sender.local --dac hw:CARD=DAC,DEV=0 \
    --group 239.69.1.10,239.69.1.11                             # on the Wi-Fi box
```

The groups only name the channels; nothing is received by multicast.
The sender goes on sending multicast to everybody else.
Eight times a second the receiver asks again, and each answer brings the sender's PTP time, as in NTP.
Waiting for a turn on the air makes some answers slow, so each is trusted according to how quick it was.
What cannot be seen is a delay that is always longer one way than the other; the log's "within" is the most that could come to, half of the quickest round trip.

`--from` works over a wire as well, for a box without PTP or a switch that mishandles multicast.
It needs this project's `ravenna-tx`; other makers' senders do not know it.
Anyone on the network can ask, up to 16 receivers.

### When the clock goes away

Playout does not stop for want of a clock.

- **PTP stops, or the system's clock is set** (`--clock auto`, the default without `--from`).
  The receiver cannot see whether anybody steers `CLOCK_TAI`, but it sees the stream: the soonest packets always arrive the same short time after their timestamps.
  If that moves by more than 1 ms, it takes the time from the stream's packets instead, and goes back once the two agree again.
  This also means that an ordinary NTP clock that happens to be within a few milliseconds is accepted at first, so the log says "the system's" and not "PTP".
- **The sender no longer answers.**
  Time runs on at the rate learned so far.
- **The sender restarts.**
  The receiver keeps asking, looks the name up again, and joins in.
  If the sample rate has changed it stops with exit code 3, to be started again.

After a dropout the receiver skips ahead to the first audio that can still start on time.

### Measured

2026-12-16, `ravenna-tx` on an Ubuntu 24.04 machine, 48 kHz, two channels.
The receivers played into a pretend DAC with a crystal 10 to 40 ppm off.

| Receiver | Result |
|---|---|
| Wired server, `--from`, against a second receiver there timing by packet arrival | 56 µs apart on average, varying by 7 µs RMS, 71 µs at worst, over 80 s |
| Two receivers on that server, both by packet arrival | 6 µs apart on average, 14 µs at worst |
| In a container on a laptop, over Wi-Fi (802.11ax, 5 GHz), `--from`, about three minutes | nothing lost; packets 1 to 74 ms after their timestamps, of 100 ms allowed |

On Wi-Fi the phase against a wired box has not been measured, because that needs both DACs on one recorder.
A simulation with the delays measured on that network gives 0.02 ms at worst after the first minute, plus the invisible part above, about 1 ms at most.
It has been tried on one network with a good signal; a busy channel or a weak signal will need a larger `--link-offset-ms`, and the log says so when audio goes missing.

## Build

On the receiver box (Debian, Raspberry Pi OS):

```sh
sudo apt install build-essential libasound2-dev linuxptp
cd receiver
make check      # tests; no hardware needed
make check-stream   # the whole receiver against real streams; no sound card needed
sudo make -C ../sender check-phase  # receivers on different clocks against each other; needs libflac-dev
make            # build/ravenna-rx
sudo make install
```

## Clock setup

For the best result `ravenna-rx` reads PTP time from `CLOCK_TAI`.
Without it, see "When the hardware falls short".
Run `ptp4l` as a slave on the stream's interface and `phc2sys` to copy the NIC's clock to the system clock:

```sh
sudo ptp4l -i eth0 -s -m &
sudo phc2sys -s eth0 -c CLOCK_REALTIME -w -m &
```

`phc2sys -w` waits for `ptp4l` and also sets the kernel's TAI offset, which `CLOCK_TAI` depends on.
On a board without hardware timestamping add `-S` to `ptp4l` and expect alignment in the tens of microseconds instead of within a sample.

If the clock is not on the sender's PTP time, `ravenna-rx` says so and takes the time from the stream's packets instead.
With `--clock ptp` it uses only `CLOCK_TAI`: it plays anyway without alignment, and restarts in phase once the clock becomes usable.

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
| `--group` | The stream's multicast group, or several separated by commas (see "Several mono streams into one DAC"). The driver's group-per-channel table is in [`driver.md`](driver.md). |
| `--from` | `HOST[:PORT]`: ask the `ravenna-tx --unicast` there for an own copy of the groups, and for the time. Needs no `--iface`, and takes the rate from the sender. |
| `--clock` | `auto` (default): `CLOCK_TAI` while it agrees with the stream, else the stream's packets. `ptp`: only `CLOCK_TAI`. `sender`: the time asked from the sender, the default with `--from`. |
| `--port` | UDP port, default 5004. |
| `--channels`, `--rate` | Must match the stream. Defaults: 1 channel, 48000 Hz. Leave `--channels` out with several groups. |
| `--link-offset-ms` | How long after its timestamp a sample is played. Default 5, or 100 with `--from`. Use the same value on every receiver that should be in phase, and make it larger than the worst network delay. |
| `--sync` | `resample` (default) runs the loop described above and corrects the samples. `clock` runs the same loop but corrects the DAC's clock chip instead, leaving the samples untouched; it needs `--si5345`. `none` corrects nothing. |
| `--si5345` | For `--sync clock`: `BUS,ADDR,N`, the I2C bus device, the 7-bit address and which of the chip's N dividers feeds the audio outputs. Example: `/dev/i2c-1,0x68,0`. |
| `--latency-us` | ALSA buffer length. Default twice the link offset, and at least 10000. Must be at least the link offset. |
| `--dop` | The stream is DSD carried as DoP. `--rate` is then the carrier rate: 176400 for DSD64, 352800 for DSD128, 705600 for DSD256. The DAC must accept DoP. |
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
  If `--latency-us` is given it must be at least the link offset.

## Limits

- 24-bit (`L24`) streams only: PCM, or DSD carried as DoP.
  No 16-bit streams, and no native (non-DoP) DSD output to ALSA.
- Whether a given sender puts DSD on the wire as DoP has to be checked per sender.
  AOEther's talker does; the kernel-module driver has not been checked.
- IPv4 only.
- One DAC per process, and the stream addresses are given by hand.
  It does not yet listen for SAP announcements or pick a stream by name.
- No AES67 stream redundancy (ST 2022-7).

## Files

| File | Purpose |
|---|---|
| `receiver/src/ravenna_rx.c` | Options, ALSA, start at the presentation instant, the per-packet measurement. |
| `receiver/src/join.c` | Places the packets of one or more streams by timestamp. |
| `receiver/src/rx_socket.c` | The UDP socket and its multicast groups. |
| `receiver/src/rx_clock.c` | The time playout follows: PTP, the sender, or the packets. |
| `receiver/src/unicast.c` | The messages of `--from`; also used by the sender. |
| `receiver/src/sync_servo.c` | The servo. |
| `receiver/src/asrc.c` | The interpolator. |
| `receiver/src/dsd_sync.c` | DSD decode, re-modulation and DoP framing. |
| `receiver/src/clock_si5345.c` | Si5345 clock steering over I2C. |
| `receiver/src/rtp.c` | RTP header parsing and timestamp-to-PTP-time arithmetic. |
| `receiver/test/join_test.c` | Joining streams under loss, delay, reordering, dropouts and sender restarts. |
| `receiver/test/stream_test.sh`, `stream_tool.c` | `make check-stream`: sends real streams and checks what the receiver hands to ALSA. Linux only. |
| `receiver/test/clock_test.c` | The clock sources on simulated networks, with PTP failing and Wi-Fi delays. |
| `receiver/test/fake_dac.c`, `phase_tool.c` | A pretend DAC with its own crystal, and the comparison of when two of them are heard. Used by `sender/test/phase_test.sh`. |
| `receiver/test/sync_bench.c` | The PCM and servo measurements above. |
| `receiver/test/dsd_bench.c` | The DSD measurements above, and the throughput figure. |
| `receiver/test/si5345_test.c` | Clock-steering arithmetic and register traffic, against a simulated chip. |
| `receiver/test/dsd_passthru_bench.c` | The rejected pass-through experiment described under "What was tried". Not part of `make check`. |
| `receiver/test/rtp_ts_test.c` | Timestamp arithmetic across rates and wrap boundaries. |
