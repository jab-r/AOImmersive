<!--
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
ALL RIGHTS RESERVED
-->
# The Linux sender

`ravenna-tx` for Linux sends WAV, W64, AIFF, FLAC or Apple Lossless (M4A) files or a test tone as mono Ravenna / AES67 streams, one multicast group per speaker.
It is the Mac sender with a different clock: reading files, matching speakers, room files, the fold-down and the packets are the same code in `sender/src`, described in [`mac-sender.md`](mac-sender.md).
Only what differs on Linux is described here.

**Status: works between two real machines; not yet played through a DAC.**
Two channels have been sent over a wired network from a ConnectX-5 whose clock was the PTP grandmaster, and every sample arrived; see "Measured".
No receiver has followed that clock yet.

## Build

```sh
sudo apt install g++ make libflac-dev
make -C sender
```

## The clock

PTP is left to `linuxptp`.
`ptp4l` keeps a clock on PTP time, or is itself the grandmaster on that clock, and `ravenna-tx` reads the clock.

- **A network card with a PTP hardware clock** (`ethtool -T IFACE` shows a "PTP Hardware Clock" number): nothing to set.
  `ravenna-tx` finds the clock of the interface it sends on.
- **Another card's clock:** `--ptp-clock /dev/ptp2`.
- **No hardware clock:** run `ptp4l -S`, which keeps the system clock on PTP time, and use `--ptp-clock system`.

Because the clock is read directly, `ptp4l` can be the grandmaster on the same machine and the same port.
A sender with a PTP follower of its own, such as the Merging kernel module, cannot do that: `ptp4l`'s packets are not looped back to it.

### This machine as the grandmaster

On a machine whose network card has a PTP hardware clock:

```sh
sudo apt install linuxptp ethtool
sudo sender/ptp-master/install.sh eth0
```

This installs a service that puts the card's clock on PTP's time scale (TAI) and runs `ptp4l` as the grandmaster, now and at every boot.
The settings are in `/etc/aoimmersive/aes67-master.conf`.
There should be one intended grandmaster on the network; if there are several, the lowest `priority1` wins (here 100).
`journalctl -u 'aoimmersive-ptp-master@*'` shows what it is doing, and `install.sh --remove eth0` undoes the installation.

The card's clock runs freely: it is set at boot from the system clock and not corrected after that.
The speakers stay together, because they all follow it, but it can drift from the time of day by a second or two each day, and receivers that set their system clock from PTP drift with it.
Restarting the service corrects the clock if it is more than a second off; that is a jump, so the music is interrupted.
Do not run `phc2sys` on this machine as well, because it would move one of the two clocks.

`ravenna-tx` cannot tell whether `ptp4l` is running.
If it is not, the streams still go out, on a clock that no receiver shares.

PTP devices can normally be read only by root.
Either run `ravenna-tx` with `sudo`, or let a group read them:

```sh
echo 'SUBSYSTEM=="ptp", GROUP="audio", MODE="0640"' | sudo tee /etc/udev/rules.d/60-ptp-audio.rules
sudo udevadm control --reload && sudo udevadm trigger --subsystem-match=ptp
sudo setcap cap_sys_nice,cap_ipc_lock+ep sender/build/ravenna-tx   # real-time priority
```

On kernels that do not check, a program that can read a PTP device can also set it, so give the group only to accounts you trust.

## Use

```sh
sudo sender/build/ravenna-tx --iface eth0 --layout 9.1.6 "/path/to/album folder"
sudo sender/build/ravenna-tx --iface eth0 --tone 1000 --layout 9.1.6
sender/build/ravenna-tx --help
```

Sending starts about a second after the clock is first read.

Room correction filters are set up in the room file: see [`room-correction.md`](room-correction.md).

The streams are not announced yet, because RAVENNAKIT's announcements work only on macOS and Windows.
`ravenna-rx` does not need them: give it the groups that `ravenna-tx` prints.

### Receivers on Wi-Fi

`--unicast` also serves `ravenna-rx --from`: receivers that ask, on UDP port 5104 (`--unicast-port`), get their own copy of the channels they name, and the time.
The multicast streams go out as before.
See [`receiver.md`](receiver.md), "When the hardware falls short".

## Measured

### On real machines

2026-12-15: from a Xeon W-2245 (Ubuntu 24.04, ConnectX-5 Ex) to a second machine (Ubuntu 22.04, ConnectX-4 Lx) through the house switch.
`ptp4l` was the grandmaster on the port that also sent the audio.

- **Samples:** 60 seconds of 2 channels at 48 kHz, 24-bit: 5,760,000 samples, none wrong or missing, no restarts.
- **Sending:** in the first 39 seconds no packet left more than 0.16 ms after its due time.
- **Arrival:** packets were 1.000 ms apart in the median and 1.38 ms at most, measured by an ordinary program without real-time priority.
- **Clock:** during the run the sending machine's own clock changed speed by 50 ppm against the PTP clock, probably an NTP correction.
  The sender followed it without a late packet.
- **Not tested:** 16 channels, a receiver that follows the PTP clock, and a DAC.

### In containers

In Ubuntu 22.04 and Debian 13 containers (arm64, Docker Desktop on a Mac), 2026-12-15, 22 runs on each:

| Test | Streams and rates | Samples checked, per system | Wrong or missing |
|---|---|---|---|
| `ravenna-tx` alone | 16 at 48 and 96 kHz; 2 at 44.1 and 352.8 kHz | 91.6 million | 0 |
| `ravenna-tx` into `ravenna-rx` | 2 and 8 at 48 kHz; 2 at 192 kHz | 26.5 million | 0 |

- **Clock jump:** a 300 ms jump of the pretend PTP clock was followed by a restart, with no sample lost.
- **Timing cannot be judged there.**
  Docker's virtual machine stalls: with nothing of ours running, `cyclictest` saw wake-ups up to 33 ms late, two or three of them over 20 ms in each 30 seconds.
  `ravenna-tx` restarted one or more times in 6 of the 22 runs on Ubuntu and 15 of the 22 on Debian, the clock-jump run included.
  Each restart is a short silence for the listener.

## Tests

```sh
make -C sender check             # no network needed
sudo make -C sender check-stream    # 16 streams sent and checked on this machine
sudo make -C sender check-receiver  # ravenna-tx into ravenna-rx; needs libasound2-dev; FROM=1 for --unicast
sudo make -C sender check-phase     # three receivers against each other, one behind a pretend Wi-Fi link
```

`check-stream` gives `ravenna-tx` a pretend PTP clock that runs 20 ppm fast, and compares every sample that arrives.
`check-receiver` records what `ravenna-rx` hands to ALSA and compares it with the file.
`check-phase` makes a network namespace and compares when receivers with different clocks and crystals are heard; the pauses of a virtual machine add several hundred microseconds to its figures, and can fail it.
Both need an interface with an address (`eth0`, or the first argument of the script in `sender/test/`); their packets have TTL 0 and stay on the machine.

If the machine stalls for more than 20 ms, `ravenna-tx` restarts on the clock and carries on from the same place in the file.
The tests count that as a failure, unless `RESTARTS_OK=1` is set, as a virtual machine needs.
