# Tier 1 — start-today mono receiver (Raspberry Pi + I2S HAT)

One of these per speaker.
It is buildable today from off-the-shelf boards and AOEther's shipped RTP receiver.

**What this tier does and does not do.**
It starts every speaker in phase, to within one sample.
It does not keep them in phase: each board's audio oscillator free-runs, so the speakers drift apart until a receiver underruns and re-aligns.
See "Drift" below for the numbers.
For alignment that holds, see [`../tier2-imx8mp/`](../tier2-imx8mp/).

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
        │   CLOCK_TAI ──▶ AOEther receiver --presentation-time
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
   Use the PTPv2 default-profile configuration in AOEther's `docs/ptp-setup.md`.
4. Build AOEther's receiver (`cd receiver && make`) and run it against this speaker's group:

```sh
sudo ./build/receiver --iface eth0 --dac mono_dac \
    --transport rtp --group 239.69.1.12 --port 5004 \
    --channels 1 --rate 48000 \
    --presentation-time --link-offset-ms 5
```

Change `--group` per speaker using the table in [`../../docs/driver.md`](../../docs/driver.md) (`.12` above is the centre channel).
Use the same `--link-offset-ms` on every speaker.

### Why the ALSA definition is needed

The receiver writes packed 24-bit samples (`S24_3LE`) in one channel.
The HAT's device accepts only `S16_LE`, `S24_LE` and `S32_LE`, and two channels.
`mono_dac` widens each sample to 32 bits, which is a lossless copy with eight zero low bits, and copies the channel to both outputs with a coefficient of 1, which is a plain copy.
It cannot resample: the receiver opens ALSA with soft-resampling disabled, so an unsupported rate fails at startup.

## Drift

Typical commodity oscillators are specified at ±20 to ±50 ppm.
Two free-running boards can therefore differ by up to 40 to 100 ppm.

| Relative offset | Skew at 48 kHz | Time to reach 1 ms |
|---|---|---|
| 20 ppm | about 1 sample per second | 50 s |
| 40 ppm | about 2 samples per second | 25 s |
| 100 ppm | about 5 samples per second | 10 s |

The same offset also slowly drains or fills the receiver's buffer, because the stream arrives at the grandmaster's rate and the DAC consumes it at its own.
A receiver whose DAC runs fast eventually underruns, with an audible gap, and re-aligns when it re-primes.
How a receiver whose DAC runs slow behaves over a long session has not been measured.
A larger `--link-offset-ms` makes underruns rarer but does not slow the drift between speakers.

This tier is therefore for bring-up, checking the driver and network end to end, and non-critical channels.
It is not a finished multichannel playback system.

## Verification

1. `ethtool -T eth0` shows hardware timestamping, and `ptp4l` reports a small, stable offset.
2. The receiver starts without a `presentation lead … out of range` message.
3. Two boards on the same group, scoped on a click: start skew within one sample (on hardware-PTP boards).
4. Leave them running and record how fast the skew grows and how often each re-primes.
   That measurement is the baseline the Tier 2 design has to beat.
