# Mono receiver reference design

A mono receiver is a small network endpoint that sits at one speaker.
It joins the one multicast stream carrying that speaker's channel, and plays it through a DAC.
An array is one receiver per speaker: 14 for 7.1.6, 16 for 9.1.6.

The source is the Ravenna broadcast driver in [`driver.md`](driver.md), or AOEther's talker ([`talker-alternative.md`](talker-alternative.md)).
The receiving software is AOEther's `receiver`, unchanged apart from two flags added for this purpose.

## Two tiers

| | Tier 1 — start today | Tier 2 — reference |
|---|---|---|
| Hardware | Raspberry Pi 5 or Compute Module + HiFiBerry DAC or amp HAT | Toradex Verdin iMX8M Plus + Si5345 clock cleaner + PCM1794A in mono mode |
| Audio clock | The HAT's own oscillator, free-running | Derived from the network PTP clock |
| Starts in phase | Yes, within one sample on hardware-PTP boards | Yes |
| Stays in phase | **No.** Drifts roughly 1 to 5 samples per second between speakers | Yes, once the clock servo exists |
| Buildable now | Yes | Hardware yes; the clock servo is not written (AOEther issue #29) |
| Good for | Bring-up, validating the driver and network, non-critical channels | The finished array |
| Details | [`../hardware/tier1-pi/`](../hardware/tier1-pi/README.md) | [`../hardware/tier2-imx8mp/`](../hardware/tier2-imx8mp/README.md) |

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

`--presentation-time` ties the first two together: the receiver holds the first audio it gets and starts the DAC at the packet's timestamp plus a fixed link offset.
Every receiver using the same link offset starts the same sample at the same PTP instant.

It does nothing about the third clock.
After the start, samples leave at the DAC's own rate.
In Tier 1 that rate comes from a free-running oscillator and differs from speaker to speaker.
In Tier 2 it is derived from the network clock and is the same everywhere.

## Running a receiver

```sh
sudo ./build/receiver --iface eth0 --dac <alsa-device> \
    --transport rtp --group 239.69.1.<N> --port 5004 \
    --channels 1 --rate 48000 \
    --presentation-time --link-offset-ms 5
```

- `--group`: this speaker's group, from the table in [`driver.md`](driver.md).
- `--link-offset-ms`: the same on every speaker, and larger than the worst network plus scheduling delay.
  If the receiver logs `presentation lead … out of range`, it started unaligned; raise the value.
- `--dac`: the ALSA device.
  Stereo-only I2S DACs need the small ALSA definition in the Tier 1 directory to accept one channel.

To see what is on the network first: `sudo ./build/receiver --iface eth0 --list-sap`.

These flags are in AOEther on the `feature/rtp-presentation-time` branch (AOEther issue #34) and have not yet been built or measured on Linux hardware.

## What is and is not established

Established by reading sources and datasheets:

- The part numbers, pin functions, driver names and overlay names in the two hardware documents.
- The RTP timestamp arithmetic (unit-tested).

Not established, and needing hardware:

- That the receiver change builds and starts within one sample of the target instant.
- Real drift rates and re-prime behaviour on Tier 1.
- Every analog and clock-quality property of Tier 2, and the whole of its clock servo.
