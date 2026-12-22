<!--
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
-->
# Tier 1 — start-today mono receiver (Raspberry Pi + I2S HAT)

One of these per speaker.
It is buildable today from off-the-shelf boards and this project's `ravenna-rx`.

**What this tier does and does not do.**
It starts every speaker in phase, to within one sample, and then keeps it there in software.
Each board's audio oscillator free-runs, so the receiver measures the phase error all the time and trims the playout rate by a few parts per million with a band-limited resampler.
See "Staying in phase" below.
For the principle of a design that holds phase without touching the samples, see [`../tier2-imx8mp/`](../tier2-imx8mp/), an earlier paper design; the Tier 2 prototype is being designed around other parts.

**Status:** parts and driver facts below were checked against vendor pages and kernel sources in December 2026.
Nothing has been assembled or measured.

## Block diagram

```
 PTPv2 grandmaster ──┐
                     │ Ethernet (IGMP-snooping switch)
 Ravenna driver ─────┤   one mono RTP stream per speaker, 239.69.1.N
                     ▼
        ┌───────────────────────────────┐
        │ Raspberry Pi 5 / CM4 / CM5    │
        │                               │
        │  NIC PTP clock ◀─ ptp4l       │
        │        │ phc2sys              │
        │        ▼                      │
        │   CLOCK_TAI ──▶ ravenna-rx
        │                       │ ALSA "mono_dac"
        │                       ▼
        │               I2S (HAT is clock master)
        └───────────────────────┬───────┘
                                ▼
                  DAC HAT with its own oscillators   ← free-running
                                │
                   line out ──▶ active speaker / power amp
              (or amp HAT ──▶ one passive speaker)
```

## Bill of materials (per speaker)

| Item | Part | Notes |
|---|---|---|
| Board | **Raspberry Pi 5**, or Compute Module 4 / 5 on a carrier with Ethernet | These have hardware PTP timestamping. See the board table below. |
| DAC, line-level out | **HiFiBerry DAC2 Pro** | PCM5122 DAC, on-board 22.5792 / 24.576 MHz oscillators, HAT is I2S clock master. Overlay `hifiberry-dacplus-pro` (kernel 6.1.77 or later). |
| or DAC + amplifier | **HiFiBerry Amp4 Pro** | On-board clocks, HAT is clock master. Overlay `hifiberry-amp4pro`. Up to 60 W; 12–24 V supply. |
| or DAC + amplifier | **HiFiBerry Amp100** | DAC2 Pro design with a power stage. Overlay `hifiberry-amp100`. 60 W into 4 Ω at 24 V, 100 W at 30 V; 12–30 V supply. |
| Power | Board supply, plus the amp HAT's DC supply if used | |
| Storage | microSD or eMMC with Raspberry Pi OS 64-bit | |
| Network | Wired Ethernet to a switch with IGMP snooping | Not Wi-Fi; PTP does not work usefully over it. |

A USB DAC also works in place of the HAT, as in AOEther's Tier 1; use its `hw:` name directly and skip the ALSA definition below if it accepts one channel.

### Using a stereo amp HAT for one speaker

The HiFiBerry amplifier boards are stereo, and their datasheets state that the left and right outputs cannot be bridged.
For a mono endpoint, connect the speaker to one channel and leave the other unconnected.
The ALSA definition below sends the same signal to both channels, so either works, and a two-way speaker with separate terminals can take one channel per driver.

### Which Pi

| Board | Hardware PTP | How |
|---|---|---|
| Raspberry Pi 5 | Yes | In the RP1 Ethernet MAC (`macb` driver). No PPS or sync pin. |
| Compute Module 4 | Yes | In the BCM54210PE PHY (`bcm-phy-ptp` driver). |
| Compute Module 5 | Yes | Raspberry Pi lists a PHY supporting IEEE 1588; not examined in detail. |
| Raspberry Pi 4 Model B | **No** | Its PHY has no IEEE 1588 support; software timestamping only. |

A Pi 4 Model B still works, but its clock sync is software-timestamped, so expect start alignment in the tens of microseconds rather than within a sample.
Confirm on your board with `ethtool -T eth0`: look for `hardware-transmit`, `hardware-receive` and a PTP Hardware Clock index.

## Software

1. Raspberry Pi OS 64-bit; add the HAT's overlay to `/boot/firmware/config.txt` (for example `dtoverlay=hifiberry-dacplus-pro`) and reboot.
2. Copy [`asound.conf`](asound.conf) to `/etc/asound.conf`.
   Check the card id with `aplay -l` and edit the `slave` line if it is not `sndrpihifiberry`.
3. Run `ptp4l` as a slave and `phc2sys` so `CLOCK_TAI` follows the grandmaster.
   The commands are in [`../../docs/receiver.md`](../../docs/receiver.md).
4. Build the receiver (`cd receiver && make && sudo make install`) and run it against this speaker's group:

```sh
sudo ravenna-rx --iface eth0 --dac mono_dac \
    --group 239.69.1.12 --channels 1 \
    --link-offset-ms 5
```

Change `--group` per speaker using the table in [`../../docs/driver.md`](../../docs/driver.md) (`.12` above is the centre channel).
Use the same `--link-offset-ms` on every speaker.

### Why the ALSA definition is needed

The receiver writes packed 24-bit samples (`S24_3LE`) in one channel.
The HAT's device accepts only `S16_LE`, `S24_LE` and `S32_LE`, and two channels.
`mono_dac` widens each sample to 32 bits, which is a lossless copy with eight zero low bits, and copies the channel to both outputs with a coefficient of 1, which is a plain copy.
ALSA itself never resamples: the receiver opens it with soft-resampling disabled, so a rate the DAC does not support stays silent, with a message in the log.

## Staying in phase

Typical commodity oscillators are specified at ±20 to ±50 ppm.
Two free-running boards can therefore differ by up to 40 to 100 ppm.
Left alone, that would move the speakers apart at these rates:

| Relative offset | Skew at 48 kHz | Time to reach 1 ms |
|---|---|---|
| 20 ppm | about 1 sample per second | 50 s |
| 40 ppm | about 2 samples per second | 25 s |
| 100 ppm | about 5 samples per second | 10 s |

The receiver does not leave it alone.
It runs a sync loop by default (`--sync resample`):

- About a thousand readings a second tell how far playout is from the packet's PTP timestamp.
- A slow servo turns those readings into a rate trim, which settles at the board's own oscillator offset.
- A band-limited interpolator applies the trim, the same kind of filter a DAC uses for oversampling, so nothing is dropped or repeated.

The interpolator's measured error is below the 24-bit noise floor, and in simulation the loop holds the error near one microsecond.
Those figures, and how to reproduce them, are in [`../../docs/receiver.md`](../../docs/receiver.md).
They come from the algorithm, not from this hardware: lock time and residual error on a real board are still to be measured.

Every ten seconds the receiver logs `sync err=… us, varying by … us, trim=… ppm locked`.
The `trim` value is that board's oscillator offset, which is a useful thing to know about each speaker.

What the loop cannot see is a fixed delay inside the DAC.
Identical HATs cancel; if you mix models, give each speaker its own `--link-offset-ms`.

## Verification

1. `ethtool -T eth0` shows hardware timestamping, and `ptp4l` reports a small, stable offset.
2. The receiver starts without a `NOT in phase` message.
3. Two boards on the same group, scoped on a click: start skew within one sample (on hardware-PTP boards).
4. Leave them running for an hour: the skew should stay within a sample, both receivers should log `locked`, and `restarts` at shutdown should be 0.
5. Repeat step 4 on one board with `--sync none` and record how fast the skew grows.
   That is the uncorrected baseline.
