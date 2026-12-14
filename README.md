# AOEther-ravenna

A Ravenna / AES67 broadcast driver for Linux, and a reference design for the mono receivers that listen to it.

This is a companion to [AOEther](https://github.com/jab-r/AOEther).
AOEther is the network audio transport; this repo holds two things that are useful alongside it but do not belong inside it:

1. **A Ravenna broadcast driver.**
   A Linux sound card named `ravenna`.
   Each channel an application plays into it is multicast as its own mono AES67 / Ravenna stream.
   See [`docs/driver.md`](docs/driver.md).
2. **A mono receiver reference design.**
   A one-per-speaker endpoint that joins one of those streams, in a start-today tier and a PTP-clock-slaved reference tier.
   See [`docs/mono-receiver.md`](docs/mono-receiver.md).

The target is the same as AOEther's multichannel scope: standard Atmos arrays, 7.1.6 (14 channels) and 9.1.6 (16 channels), in a home listening room.

## Status

Nothing in this repo has been run on Linux hardware yet.
The driver integration was written from the upstream sources and documentation at a pinned commit; [`docs/driver.md`](docs/driver.md) lists the on-target checks to run first.

## Layout

```
driver/        daemon config, provisioning script, ALSA name, systemd unit
docs/          driver setup, mono receiver reference, talker alternative
hardware/      per-tier bills of materials, wiring and device-tree notes
third_party/   aes67-linux-daemon (submodule; brings the kernel module with it)
```

## How it relates to existing work

The driver is not new code.
It is Merging Technologies' GPL ALSA RAVENNA/AES67 kernel module and the GPL `aes67-linux-daemon`, both used unmodified, with configuration that provisions one mono stream per channel.
The 8-channel limit often associated with Merging's module is in Merging's closed userspace daemon, which `aes67-linux-daemon` replaces; no fork is needed for 14 or 16 channels.

If you would rather not load a kernel module, AOEther's own talker produces the same streams: see [`docs/talker-alternative.md`](docs/talker-alternative.md).

## Licence

GPL-3.0, the same as AOEther.
The vendored submodule keeps its own licence (GPL-3.0 for the daemon, GPL for the kernel module).
