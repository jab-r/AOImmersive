<!--
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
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
sudo apt install g++ make libflac-dev libasound2-dev libavahi-client-dev
make -C sender
```

`libasound2-dev` is for `--input`, and `libavahi-client-dev` for announcing the streams over Bonjour.
Without either it builds too, and says at the start what it cannot do.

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
So is rendering for headphones: see [`headphones.md`](headphones.md).

### Announcements for Ravenna equipment

The streams are announced the way Ravenna equipment looks for them, as the Mac's are.
`ravenna-rx` needs none of it: it finds senders by itself, or is given the groups that `ravenna-tx` prints.

- **Bonjour.**
  Every stream is a service `_rtsp._tcp` of subtype `_ravenna_session`, named as the stream is.
  The `avahi-daemon` of the machine announces them, on the interface of `--iface` only.
  `avahi-browse -rt _ravenna_session._sub._rtsp._tcp` lists them.
- **RTSP.**
  `DESCRIBE` of `/by-name/NAME` or `/by-id/N` at the service's port gives the stream's SDP: its group, format and PTP clock.
  The port is the first free one from 8554, or `--rtsp-port N`; a firewall has to let it in.
  Who stays connected is sent the new SDP with `ANNOUNCE` when the rate or the grandmaster changes.
  `SETUP` and `PLAY` are refused: the streams are multicast, and a receiver joins their groups.
- **The clock in the SDP** is the grandmaster that `ptp4l` names, which it is asked for every two seconds at `/var/run/ptp4lro`, or `--ptp-socket PATH`.
  That socket is `ptp4l`'s `uds_ro_address` and needs no rights.
  Until `ptp4l` has answered, nothing is announced, and `ravenna-tx` says so: an SDP without the clock would have a receiver play against the wrong one.
- **Names.**
  A stream is `AOImmersive`, the card's name if there is one, its number and its speaker: `AOImmersive ravenna 01 L`.
  `--name PREFIX` replaces all but the number and the speaker.
  Where a name is taken on the network already, by a sender on another machine with a card of the same name, Bonjour's usual ` #2` is added and said in the log.
- **While nothing plays**, with `--input`, the streams stay announced at the last rate, though no packets are sent after `--idle-stop`.
- **Every packet twice:** the SDP has both copies, as two streams of one group `DUP`.
- **As a service**, the senders of `install-tx.sh` run as a user of their own, `aoimmersive-tx`, whom it makes.
  They ran as a user that systemd made up for the time they ran; the system's D-Bus, over which Avahi is asked, turned that one away.
- `--no-announce` turns all of it off.

Tried: a browser on the sending machine found the streams and read their SDP, and two senders with the same names were told apart.
Not tried: any receiver of another maker.

### Sending what other programs play

Programs that can play to a sound card, such as HQPlayer, can play to the streams:

```sh
make -C sender
sudo sender/install-tx.sh eth0
```

This adds a virtual sound card named `ravenna`, and a service that sends what is played into it, now and at every boot.
The service starts again two seconds after it stops for any reason.
The layout is stereo unless `--layout` says otherwise.

Have the program play to `hw:ravenna`, device 0, with 24 bits.

For files that such programs do not take, or a machine without one, [`player.md`](player.md) has a web page that chooses files and plays them into the card.
The same player can make each room a UPnP renderer, for an app on a phone or another computer to play to; see "Playing from a UPnP app" there.

The settings are in `/etc/aoimmersive/ravenna-tx-ravenna.conf`, and `journalctl -fu ravenna-tx@ravenna` shows the log.
Run `install-tx.sh` without options after building a new version; programs can go on using the card, unless its driver is new too.
`install-tx.sh --remove` undoes everything.

The service lets the group `audio` read the PTP clocks, as above.
Give files, such as the one for `--room`, with their full path, and keep them outside home folders, which the service may not be able to read.
`ptp4l` must run already; see "This machine as the grandmaster".

To run the sender by hand instead, install only the card:

```sh
sudo sender/install-tx.sh --card-only
sender/build/ravenna-tx --iface eth0 --layout stereo --input ravenna
```

The card is Linux's own loopback card, `snd-aloop`.
Kernels before 6.10 have one that stops at 192 kHz, so there DKMS builds the one of Linux 6.12, which here goes to 3072 kHz and takes DSD ([`third_party/snd-aloop`](../third_party/snd-aloop/README.md)).
It cannot be used together with the kernel-module driver of [`driver.md`](driver.md), whose sound card has the same name.

#### Several rooms

Each room can have a sound card of its own, with its own sender, layout, room file and rate:

```sh
sudo sender/install-tx.sh --card office eth0 --unicast
sudo sender/install-tx.sh --card atmos eth0 --layout 7.1.4
```

Programs play to a room by playing to its card, here `hw:office` or `hw:atmos`, and different programs can play to different rooms at once.
A name has up to 15 letters and digits.

The script gives each card multicast groups of its own, 239.69.1.10 and up for `ravenna`, 239.69.2.10 and up for the next one, and so on, and with `--unicast` a port from 5104 up.
It prints the groups at the end, for wired receivers; `--group` chooses others.
Receivers on Wi-Fi need only the name: `ravenna-rx --from sender.local --card office`.

Adding or removing a card loads all of them anew, so stop the programs that play to them first; the script says which those are.
Changing the options of one card leaves the other rooms playing.
The settings are in `/etc/aoimmersive/ravenna-tx-NAME.conf`, the services are `ravenna-tx@NAME`, and `install-tx.sh --card NAME --remove` removes one room.

Verified: the script's steps, in a container with stand-ins for systemd and the driver.
Two cards with their senders ran side by side on Ubuntu 24.04.
Not yet verified: both playing at once.

#### HQPlayer Embedded

In the configuration, choose the backend ALSA, the device "ravenna: Streams" and 24 DAC bits.
Set the output mode to PCM, or to SDM for a receiver with `--one-dac`; see "DSD" below.
If the card is not in the list, restart HQPlayer: `sudo systemctl restart hqplayerd`.
On kernels from 6.10 on the card comes from the kernel, and HQPlayer shows two entries "Loopback: Loopback PCM"; take the first.

HQPlayer Embedded 5.13 on Ubuntu 24.04 has played a 96 kHz track this way, upsampled to 384 kHz, through `ravenna-rx` and a USB DAC.

- **Rate:** the streams take the rate of the program, 44.1 kHz to 3072 kHz, and nothing is resampled.
  At a change, also between PCM and DSD, they pause as between files, and what the program plays then is heard 2.5 seconds late but complete.
  After DSD the pause is 5 seconds, since a DAC that played DoP has to be brought out of DSD first; see "Leaving DSD" in [receiver.md](receiver.md).
- **Clock:** a program plays at the speed of the sound card, and `ravenna-tx` keeps the card at the speed of PTP.
  So the program follows the speakers, and no sample is dropped or repeated.
- **Delay:** about 0.2 seconds.
  The pause at a change of rate adds to it, but the sound card then runs 15 % slower until the delay is back to normal, which takes about 15 seconds, and twice that after DSD.
  The streams keep their speed, so this cannot be heard; only the time that the program displays runs slower.
- **Between programs** the streams go on with silence, so that receivers stay in sync, for 30 seconds.
  Then the sender stops sending until a program plays again, and says so: "no program has played for 30 s: sending nothing until one does".
  Silence is as many packets as music, 1000 a second for each speaker, and multicast goes to every port of the network, an access point's too.
  What plays after such a pause starts as the first program after the sender's start does, with the lead-in: about two seconds later than it would have.
  `--idle-stop S` sets the time, and `--idle-stop 0` keeps the streams going for good, as it was before.
- **Start:** the first few milliseconds that a program plays are lost, before `ravenna-tx` has opened the card.
- **Samples** of up to 24 bits arrive bit for bit, if no room file changes them.
  Finer ones, 32-bit or floating point, are rounded with dither; the log says so.
- **Speakers:** sound cards do not name their channels, so the order is that of a WAV file with 1, 2, 4, 6, 8 or 12 channels; other numbers are copied by position.

`make -C sender check-input` plays noise at all ten PCM rates into the card and compares every sample that a receiver gets.
It does the same with DSD, as DoP and in a DSD format, up to DSD1024.

#### DSD

A program can play DSD to the card, as DoP or in one of ALSA's DSD formats.
A sound file that holds DoP is DSD as well, and is treated the same.
It is sent bit for bit, at any rate up to DSD2048, in one of two forms:

- **As it is (native).**
  The stream counts frames at 352.8 kHz whatever the DSD rate (384 kHz for DSD of the 48 kHz family), and a frame has 1 byte of each channel for DSD64, 2 for DSD128, 4 for DSD256 and so on to 32 for DSD2048.
  The bytes are in the order of time, the oldest bit first, under a payload type of their own (`--dsd-payload-type`, 99 unless said otherwise).
  Up to DSD256 this is meant to be what Merging's driver for Linux sends: it was read from that driver's source, and has not been tried against Merging equipment or anyone else's.
- **As DoP**, in the 24-bit samples of an ordinary stream at one sixteenth of the DSD rate.
  It takes half as much again on the network.

The sender says what its streams carry (PCM, DSD as DoP, or DSD as it is), so that the project's receivers need not tell it from the samples: in its replies to receivers that ask it, and in a line to everyone a few times a second; see "The sender says what the stream is" in [`receiver.md`](receiver.md).
It needs `--unicast` for both.
Of a PCM file at a rate that DoP has, which may hold DoP, it says that it does not know, and the line stops a second or two after the last packet.

`--dsd-wire` says which:

| `--dsd-wire` | A receiver with a copy of its own (`--from`, Wi-Fi) | The streams |
|---|---|---|
| `auto` (default) | native if it says it takes it, else DoP | native while every receiver heard listening to them says it takes it; DoP if one does not, or none is heard |
| `native` | the same | native |
| `dop` | DoP | DoP |

The sender's log says which the streams have, and when that changes.
The sender hears the receivers of its room only with `--unicast`, which a card's service has.
A receiver that is given the streams' addresses by hand (`--group`) is not heard as one of the room, and does not count.
In the streams it goes to native only where a stream starts or in the silence before the music, and back to DoP at once when a receiver turns up that does not take it.

- **Receivers** must be `ravenna-rx --one-dac`, or run with `--dop`; see [`receiver.md`](receiver.md).
  Others, also other makers', may play DoP as noise.
- **Receivers from before native DSD** take every packet for PCM, which native DSD would make full-scale noise.
  They drop a packet whose length is not a multiple of three bytes for each channel, so a packet of native DSD always has a power of two of bytes for each channel: such a receiver is silent, and not loud.
  With `auto` it gets DoP and plays.
- **The network** sets the limit that the format does not: a channel of DSD256 is 11 Mbit/s as it is, and one of DSD2048 is 90 Mbit/s in 22000 packets a second, so sixteen of those do not fit a gigabit link.
- **Nothing can be changed on the way.**
  Correction, folding and levels refuse DSD, and the log says so; folding is what happens to a speaker the room lacks, with or without a room file.
  Have the program do the correction before it makes the DSD: HQPlayer has its own room correction for that.
- **Between programs** the streams carry DSD silence, so that the DAC stays in DSD mode.
- **DSD files** (DSF, and DSDIFF `.dff` that is not DST-compressed) can be given to `ravenna-tx` like any sound file, from DSD64 to DSD2048.
  They are DSD from the first packet, and the web player plays them into the card as DoP, which the sender recognises.
  In a folder with the same track in several formats the DSD file is the last choice.

### Receivers on Wi-Fi

A sender of a sound card reads the headroom that a mix gets from `/run/aoimmersive/level-CARD`, if the web player has put it there (`--level-file` names another file); see "Mix headroom" in [`player.md`](player.md).
A sender of a stereo room reads from `/run/aoimmersive/headphones-CARD` whether albums with more speakers are rendered for headphones, and ends to be started anew when the player's page changes that (`--headphones-file` names another file); see [`headphones.md`](headphones.md).

`--unicast` also serves `ravenna-rx --from`: receivers that ask, on UDP port 5104 (`--unicast-port`), get their own copy of the channels they name, and the time.
The multicast streams go out as before.
Such a sender also answers receivers that ask the whole network for its sound card by name, at UDP port 5100, so they need be told only the room: `ravenna-rx --room office`.
A sender of files is found by the name given with `--card NAME`.
`install-tx.sh` leaves a copy of itself and of what it installs in `/usr/local/lib/aoimmersive`, with which the web player's helper can make a room that receivers ask for; see [`player.md`](player.md).
See [`receiver.md`](receiver.md), "When the hardware falls short".

### Every packet twice

`--redundant` sends every packet a second time, as SMPTE ST 2022-7 has it: the copy has the same RTP header and payload and goes to another group.
A receiver that knows of both plays whichever arrives, so a packet is missed only if both copies are lost.

```sh
sudo sender/build/ravenna-tx --iface eth0 --iface2 eth1 --layout stereo --input ravenna
```

- **Where the copies go.**
  To the group whose second number is one higher: with `--group 239.69.1.10` the copy of the first channel goes to `239.70.1.10`.
  `ravenna-rx` looks there without being told; see [`receiver.md`](receiver.md), "Two copies of every stream".
  `--group2 ADDR` puts them elsewhere.
- **Two networks.**
  `--iface2 IF` sends the copies from a second interface, which is what protects against a cable, a port or a switch that fails.
  From one interface the two copies take the same way, and only what is lost by chance in one of them is covered.
  Measured on one network whose link was busy with a file copy: the copies were lost together with the packets they were copies of, 389 on one way and 393 on the other in the worst twenty seconds, and more audio went missing than without them (213 ms in two minutes, against 13 and 20 ms).
  Against a busy link the copies are no help and twice the load.
- **With a sound card of `install-tx.sh`**, add the options to `TX_OPTIONS` in the card's settings file.
- **Twice the load** on the network, 4.6 Mbit/s for stereo at 48 kHz.
- **The clock is not doubled:** PTP runs on the network of `--iface`.
- **Announced** on Linux with both copies; see "Announcements for Ravenna equipment".
  On the Mac the streams are announced without their copies, and receivers of other makers have to be given the addresses of both.

Sent to a `ravenna-rx` on the same machine, the copies alone carried every sample of a file (`REDUNDANT=only`, below).
A second interface has not been tried.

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
sudo make -C sender check-receiver  # ravenna-tx into ravenna-rx; needs libasound2-dev; FROM=1 for --unicast,
                                    # REDUNDANT=1 for --redundant, REDUNDANT=only to play from the copies alone
sudo make -C sender check-phase     # three receivers against each other, one behind a pretend Wi-Fi link
make -C sender check-player         # the web player of player.md, with the sound going into a file
```

`check-stream` gives `ravenna-tx` a pretend PTP clock that runs 20 ppm fast, and compares every sample that arrives.
`check-receiver` records what `ravenna-rx` hands to ALSA and compares it with the file.
`check-phase` makes a network namespace and compares when receivers with different clocks and crystals are heard; the pauses of a virtual machine add several hundred microseconds to its figures, and can fail it.
Both need an interface with an address (`eth0`, or the first argument of the script in `sender/test/`); their packets have TTL 0 and stay on the machine.
Linux by itself sends a multicast packet with TTL 0 out of the interface whenever no program on the machine has joined its group, so `ravenna-tx` joins its own groups when it is given `--ttl 0`, and `check-stream` counts what the interface sends meanwhile.
Until 2027-01-01 it did not join them, and these tests put their streams on the network for as long as no receiver of theirs had joined.
The small packets by which the tests' receivers and senders find each other are not kept back by this: they leave the machine, a few a second, under names of their own.

If the machine stalls, `ravenna-tx` sends what it owes at four times the stream's rate until it has caught up, which a receiver with a buffer longer than the stall does not notice.
After a stall of more than half a second it restarts on the clock and carries on from the same place in the file; that leaves a hole of the stall and 50 ms.
Until 2026-12-23 it restarted after 20 ms, and each restart was a tick in DSD played bit for bit, heard from a Mac's sender about every ten seconds.
The tests count that as a failure, unless `RESTARTS_OK=1` is set, as a virtual machine needs.
