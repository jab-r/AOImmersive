<!--
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
ALL RIGHTS RESERVED
-->
# AOImmersive

A Ravenna / AES67 broadcast driver for Linux, a receiver that stays in phase on the PTP clock, and a reference design for one-per-speaker mono endpoints.

This is a standalone project, formerly called AOEther-ravenna.
It grew out of [AOEther](https://github.com/jab-r/AOEther) and shares its goals, but builds and runs without it.
It holds three things:

1. **A Ravenna broadcast driver.**
   A Linux sound card named `ravenna`.
   Each channel an application plays into it is multicast as its own mono AES67 / Ravenna stream.
   See [`docs/driver.md`](docs/driver.md).
2. **A receiver, `ravenna-rx`.**
   It joins one stream, starts playout at the PTP instant the stream's timestamps call for, and then keeps correcting so that a DAC running on its own crystal stays in phase.
   The correction is band-limited interpolation, the kind a DAC's oversampling filter does; its measured error is below the 24-bit noise floor.
   DSD (as DoP) is handled too: passed through bit for bit where the DAC clock is PTP-steered or there is only one DAC, or decoded, interpolated and re-modulated where it is not.
   See [`docs/receiver.md`](docs/receiver.md).
3. **A mono receiver reference design.**
   Hardware for a one-per-speaker endpoint running that receiver, in a start-today tier and a PTP-clock-slaved reference tier.
   See [`docs/mono-receiver.md`](docs/mono-receiver.md).

The target is the same as AOEther's multichannel scope: standard Atmos arrays, 7.1.6 (14 channels) and 9.1.6 (16 channels), in a home listening room.

## Status

The sender with a network PTPv2 grandmaster has been compiled and run on Ubuntu 24.04 linux with a Mellanox/NVidia card and MacOS 27.2.1.
Both halves have been compiled on Linux, in Debian and Ubuntu containers: the receiver, and the sender's kernel module through DKMS.
The receiver's resampler and servo are tested and measured as algorithms (`cd receiver && make check`), and on PTP time it has kept one real USB DAC in step, with music too; two real DACs have not been compared.
It has received streams over a wired network and over Wi-Fi into a pretend one.
It is meant to keep playing on lesser hardware, with more delay and looser timing rather than dropouts; see "When the hardware falls short" in [`docs/receiver.md`](docs/receiver.md).
The driver integration was written from the upstream sources and documentation at a pinned commit; [`docs/driver.md`](docs/driver.md) lists the on-target checks to run first.

## Layout

```
driver/        daemon config, provisioning script, DKMS packaging, ALSA name, systemd unit
receiver/      ravenna-rx: source, tests, Makefile (Linux; macOS for trying it out)
sender/        ravenna-tx, a sender for Linux, and the code it shares with the Mac one
               (see docs/linux-sender.md; room correction: docs/room-correction.md)
player/        ravenna-player, a web page that chooses files and plays them into the
               sender's sound card (see docs/player.md)
mac/           ravenna-tx for macOS (first step; see docs/mac-sender.md)
tools/         network_check.py: PTP accuracy, packet timing and what a network
               drops, measured on any machine (see docs/network-check.md)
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

GPL-3.0, the same as AOEther.
The submodules keep their own licences: GPL-3.0 for the daemon, GPL for the kernel module, AGPL-3.0 for RAVENNAKIT and MIT for libASPL.
