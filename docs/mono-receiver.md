<!--
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
-->
# Mono receiver reference design

A mono receiver is a small network endpoint that sits at one speaker.
It joins the one multicast stream carrying that speaker's channel, and plays it through a DAC.
An array is one receiver per speaker: 14 for 7.1.6, 16 for 9.1.6.

The source is the Ravenna broadcast driver in [`driver.md`](driver.md), or AOEther's talker ([`talker-alternative.md`](talker-alternative.md)).
The receiving software is this project's own `ravenna-rx`, described in [`receiver.md`](receiver.md).

## Two tiers

| | Tier 1 — start today | Tier 2 — reference |
|---|---|---|
| Hardware | Raspberry Pi 5 or Compute Module + HiFiBerry DAC or amp HAT | A board whose DAC clock can be steered; the parts are being chosen anew |
| Audio clock | The HAT's own oscillator, free-running | Derived from the network PTP clock |
| Starts in phase | Yes, within one sample on hardware-PTP boards | Yes |
| Stays in phase | Yes, in software: a sync loop resamples by a few ppm (unmeasured on hardware) | Yes, with samples untouched: the same loop steers the DAC's clock chip (written, never run on the part) |
| Buildable now | Yes | No: a prototype is being designed, and the steering code is unproven on hardware |
| Good for | A working array from off-the-shelf boards | The bit-exact reference array |
| Details | [`../hardware/tier1-pi/`](../hardware/tier1-pi/README.md) | [`../hardware/tier2-imx8mp/`](../hardware/tier2-imx8mp/README.md), an earlier paper design that the prototype does not follow |

Both tiers run the same software and the same commands.
What differs is where the DAC's sample clock comes from, and that decides whether alignment holds.

## How alignment works

Three clocks are involved.

1. **The network clock.**
   A PTPv2 grandmaster distributes time; every receiver runs `ptp4l` and `phc2sys` so its `CLOCK_TAI` follows it.
2. **The stream's timestamps.**
   The source stamps every RTP packet with the PTP time, in samples, at which its first sample was taken.
   All mono streams from one source share one timestamp domain, so the same instant of the recording carries the same timestamp in every stream.
3. **The DAC's sample clock.**
   This decides when samples actually leave the converter.

The receiver ties the first two together: it holds the first audio it gets and starts the DAC at the packet's timestamp plus a fixed link offset.
Every receiver using the same link offset starts the same sample at the same PTP instant.

The third clock is handled differently in each tier.
In Tier 1 it is a free-running oscillator, different on every speaker, so the receiver keeps measuring the phase error and trims the playout rate with a band-limited resampler (`--sync resample`, the default).
In Tier 2 the same measurement steers the chip that generates the DAC's clock, so the clock itself follows the network and the samples are left untouched (`--sync clock`).

## Running a receiver

```sh
sudo ravenna-rx --iface eth0 --dac <alsa-device> \
    --group 239.69.1.<N> --channels 1 \
    --link-offset-ms 5
```

- `--group`: this speaker's group, from the table in [`driver.md`](driver.md).
- `--link-offset-ms`: the same on every speaker, and larger than the worst network plus scheduling delay.
  If the receiver logs `starting now, NOT in phase`, it started unaligned; raise the value or check the PTP clock.
- `--dac`: the ALSA device.
  Stereo-only I2S DACs need the small ALSA definition in the Tier 1 directory to accept one channel.

A speaker can also be given its room and its place in it from the page of a sender, with nobody logging in to it: `--room NAME --settings FILE` in place of `--group`, or installed with `install-rx.sh --shipped`.
The page then shows each box with a button that makes it sound, so that a row of the same boxes can be told apart; see "A receiver that is set up from a sender's page" in [`receiver.md`](receiver.md).

To see what is on the network first, ask the driver host: `curl -s http://<driver-host>:8080/api/sources`.

Build instructions, every option and the measured figures are in [`receiver.md`](receiver.md).
The receiver has not yet been built or measured on Linux hardware.

## What is and is not established

Established by reading sources and datasheets:

- The part numbers, pin functions, driver names and overlay names in the two hardware documents.
- The RTP timestamp arithmetic, the interpolator's accuracy and the servo's behaviour in simulation (`cd receiver && make check`).

Not established, and needing hardware:

- That `ravenna-rx` builds on Linux and starts within one sample of the target instant.
- How quickly the Tier 1 sync loop locks and how small its residual error is on an I2S HAT; one USB DAC has been measured, see [`receiver.md`](receiver.md).
  It is tested as an algorithm and in simulation only.
- Every analog and clock-quality property of Tier 2, and its clock steering on a real Si5345.
