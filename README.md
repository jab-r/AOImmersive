<!--
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
-->
# AOImmersive

Music over an ordinary home network as Ravenna / AES67, every speaker its own stream: senders for Linux and macOS, a receiver that stays in phase on the PTP clock, a web page that plays files and sets the receivers up, and a reference design for one-per-speaker mono endpoints.

This is a standalone project, formerly called AOEther-ravenna.
It grew out of [AOEther](https://github.com/jab-r/AOEther) and shares its goals, but builds and runs without it.
It holds these:

1. **A Ravenna broadcast driver.**
   A Linux sound card named `ravenna`.
   Each channel an application plays into it is multicast as its own mono AES67 / Ravenna stream.
   See [`docs/driver.md`](docs/driver.md).
2. **A receiver, `ravenna-rx`.**
   It joins one stream, starts playout at the PTP instant the stream's timestamps call for, and then keeps correcting so that a DAC running on its own crystal stays in phase.
   The correction is band-limited interpolation, the kind a DAC's oversampling filter does; its measured error is below the 24-bit noise floor.
   DSD (as DoP, or as it is in the packets) is handled too: passed through bit for bit where the DAC clock is PTP-steered or there is only one DAC, or decoded, interpolated and re-modulated where it is not.
   See [`docs/receiver.md`](docs/receiver.md).
3. **A mono receiver reference design.**
   Hardware for a one-per-speaker endpoint running that receiver, in a start-today tier and a PTP-clock-slaved reference tier.
   See [`docs/mono-receiver.md`](docs/mono-receiver.md).
4. **Senders without a kernel module, `ravenna-tx`.**
   For Linux and for macOS, each a sound card per room that any program plays into, with a fold-down for files that have more speakers than the room, and room correction by convolution with filters from a measurement program.
   See [`docs/linux-sender.md`](docs/linux-sender.md), [`docs/mac-sender.md`](docs/mac-sender.md) and [`docs/room-correction.md`](docs/room-correction.md).
5. **A player and set-up page, `ravenna-player`.**
   A web page on the sender that plays files into a room and sets the receivers up, so that nobody logs in to a receiver: a new box shows up on the page, a tone tells which box it is, and its name, its room, the speaker on each output of its DAC and its buffer are chosen there and kept by the box.
   A room can be one receiver or several, such as two of eight channels for 7.1.6, or one for each speaker.
   The page also says how each receiver is doing: audio that did not arrive, a DAC that ran out, how late packets come, and how far the DAC is from its time.
   See [`docs/player.md`](docs/player.md).

The target is the same as AOEther's multichannel scope: standard Atmos arrays, 7.1.6 (14 channels) and 9.1.6 (16 channels), in a home listening room.

## Networks as homes have them

AES67 was made for networks in which every switch keeps PTP time.
Homes have switches without PTP, and Wi-Fi, and this project is meant to work there: less than ideal hardware should cost delay and some precision, not dropouts.

- **A receiver uses the best time it can get**, and says on the page which: PTP where the network carries it; the sender's time, asked from the sender, where it does not; and what it had last when PTP is heard no more.
  On a wire without PTP that was measured at under 0.1 ms from a receiver on PTP; on Wi-Fi it is about 1 ms at worst, partly by measurement and partly by estimate.
- **On Wi-Fi a receiver asks the sender for its own copy of the streams.**
  Access points send multicast slowly and do not repeat what was lost: on one ordinary network 79 % of multicast audio packets were lost, and none of 360,000 that were addressed to one box, though some came 70 ms late.
- **The buffer is a room's setting**, from 50 ms to 1 s, changed on the page: longer rides out a slow network.
- **Short losses are bridged**, so that they do not click, and the page says how much was lost and how late packets come.
- **`tools/network_check.py`** measures on any machine what a network does: PTP accuracy, packet timing and what it drops.
- **`tools/dac_check.py`** measures what comes of it at the DACs, from a recording of their outputs: whether one DAC's output stays steady, and whether two stay together, whether the packets leave anything in an output at their own rate, and whether a sound that is placed between left and right is there at the outputs, at every pitch.
- **`tools/speaker_remap.py`** makes a room correction for speakers that are not where the layout wants them: each channel is shared among the speakers around its place. It has not been heard in a room.
- **`tools/speaker_positions.py`** finds where the speakers are for that, from the delays a measurement program shows with the microphone at several places. It has not been tried with a microphone.

A millisecond is what 34 cm of distance to a speaker makes, so speakers that form a stereo image belong on the same box or on a wire.
See "When the hardware falls short" in [`docs/receiver.md`](docs/receiver.md).

## Status

Each document says in detail what has been checked and what has not; in short, as of December 2026:

- **Senders.**
  `ravenna-tx` runs on Ubuntu 24.04, on a PC with a Mellanox/NVidia network card that is also the network's PTPv2 grandmaster, and on macOS 27.2 on a MacBook Pro.
- **Receiver on a wire, on PTP.**
  A Compulab fitlet2 with an iFi USB DAC, installed as a service: it kept the DAC about 7 µs from PTP time while music played, followed rates from 44.1 to 384 kHz, and took DSD64 to DSD256 in the DAC's own DSD format.
- **Receiver over Wi-Fi.**
  An Intel NUC with a USB DAC, and a MacBook Pro with an iFi USB DAC, taking their time from the sender: on the MacBook, packets came up to 60 ms late against a buffer of 300 ms with nothing lost, and the DAC stayed within about 6 µs of its time.
  These are single readings, not statistics of long runs.
- **Set-up from the page.**
  The buffer of a room has been set from the page on all three of those receivers, and the page shows how each is doing.
  Naming a receiver, putting it in a room, choosing its speakers and the tone have been done with receivers that play into nothing and into a loopback device of 16 channels on a Mac, not yet with a real box.
- **Rooms of several receivers.**
  Tested with such stand-ins up to fourteen receivers of one channel.
  Two real DACs have not been compared at their outputs.
- **Equipment of other makers.**
  The streams are AES67 / Ravenna, announced over Bonjour and RTSP as Ravenna equipment looks for them, and none of it has been tried yet with a receiver or sender of another maker.
- **Algorithms.**
  The receiver's resampler and servo are tested and measured as algorithms (`cd receiver && make check`).
- **The driver.**
  The kernel module's integration was written from the upstream sources and documentation at a pinned commit and built through DKMS in Debian and Ubuntu containers; [`docs/driver.md`](docs/driver.md) lists the on-target checks to run first.

## Layout

```
driver/        daemon config, provisioning script, DKMS packaging, ALSA name, systemd unit
receiver/      ravenna-rx: source, tests, Makefile (Linux; macOS for trying it out)
sender/        ravenna-tx, a sender for Linux, and the code it shares with the Mac one
               (see docs/linux-sender.md; room correction: docs/room-correction.md)
player/        ravenna-player, a web page that chooses files, plays them into the
               sender's sound card and sets the receivers up (see docs/player.md)
mac/           ravenna-tx for macOS (first step; see docs/mac-sender.md)
tools/         network_check.py: PTP accuracy, packet timing and what a network
               drops, measured on any machine (see docs/network-check.md)
               dac_check.py: the outputs of one DAC or two, measured from a
               recording (see docs/dac-check.md)
               speaker_remap.py: a correction for speakers that are out of
               place, and speaker_positions.py: where they are, from
               measured delays (see docs/room-correction.md)
docs/          driver setup, receiver, mono receiver reference, talker alternative
hardware/      per-tier bills of materials, wiring and device-tree notes
third_party/   submodules: aes67-linux-daemon (brings the kernel module with it),
               ravennakit and libASPL (Mac sender only)
```

## How it relates to existing work

The driver is not new code.
It is Merging Technologies' GPL ALSA RAVENNA/AES67 kernel module and the GPL `aes67-linux-daemon`, both used unmodified, with configuration that provisions one mono stream per channel.
The 8-channel limit often associated with Merging's module is in Merging's closed userspace daemon, which `aes67-linux-daemon` replaces; no fork is needed for 14 or 16 channels.

If you would rather not load a kernel module, `ravenna-tx` sends files without one (see [`docs/linux-sender.md`](docs/linux-sender.md)), and AOEther's own talker produces the same streams: see [`docs/talker-alternative.md`](docs/talker-alternative.md).

## Licence

GPL-3.0, the same as AOEther, for the code and for the documentation alike; see [`LICENSE`](LICENSE).
The submodules keep their own licences: GPL-3.0 for the daemon, GPL for the kernel module, AGPL-3.0 for RAVENNAKIT and MIT for libASPL.
