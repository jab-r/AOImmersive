<!--
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
ALL RIGHTS RESERVED
-->
# The Mac sender

`ravenna-tx` sends WAV, W64, AIFF, FLAC or Apple Lossless (M4A) files or a test tone from a Mac as mono Ravenna / AES67 streams, one multicast group per speaker.
The groups and stream names match what `driver/provision.sh` sets up on Linux, so a receiver does not care which sender it hears.

**Status: step 1 of 3. It works on one Mac; it has not been tried on a network.**
Sending is tested on macOS 27 (Apple silicon) against a test PTP grandmaster and a checker on the same machine; see "Measured".
It has seen a real grandmaster (`ptp4l` on a ConnectX-4 Lx), but only over Wi-Fi, where it could not lock; see "Use".
A wired network, and `ravenna-rx` on another machine, have not been tried.
Next come a virtual sound card, so that any Mac app can play into it, and a test through to `ravenna-rx` and a DAC.

## Build

Needs Xcode's command line tools, `cmake`, `ninja` and `pkg-config`.

```sh
mac/build.sh
```

The first run also builds RAVENNAKIT's dependencies, which takes a few minutes.

## Use

```sh
mac/build/ravenna-tx --iface en0 --layout 9.1.6 "/path/to/album folder"   # a 9.1.6 room
mac/build/ravenna-tx --iface en0 song.flac                  # just the file's own speakers
mac/build/ravenna-tx --iface en0 --tone 1000 --layout 9.1.6 # 16 streams, 1 kHz at -20 dBFS
mac/build/ravenna-tx --help
```

A PTPv2 grandmaster must be running on the same network; the Mac only follows.
Sending starts about 15 seconds after the grandmaster is found, once the PTP clock has settled.
Two seconds of silence go first, so that receivers are in sync before the audio starts (`--lead-in`).
Use a wired interface.
Over Wi-Fi, PTP packets took up to 318 ms longer than the fastest one, 159 ms in the median, probably because the access point holds multicast back.
The PTP follower needs under 2 ms and never locked.

Files can be 16-bit or 24-bit WAV or W64, 16-bit to 24-bit AIFF or AIFF-C, or FLAC or Apple Lossless (M4A) of up to 24 bits, at 44.1 or 48 kHz and their multiples up to 768 kHz.
At 705.6 and 768 kHz a packet holds half a millisecond instead of one, because more does not fit an Ethernet packet.
Other sample formats are refused, because they cannot be sent as 24-bit without changing sample values.
A damaged packet in an Apple Lossless file, about 0.1 seconds at 44.1 kHz, becomes silence and is reported at the end of the track.
M4A files with AAC, which is lossy, and copy-protected ones are refused too.
AIFF files of more than three channels have no speaker names here; give a channel count as the layout, which copies by position.
If a folder has the same track in several formats, it plays once, from the first of WAV, AIFF, FLAC and M4A.
Several files, or a folder in name order, play without gaps while they share one sample rate and channel layout.
Where either changes, the streams pause for 2.5 seconds and go on at the new rate; nothing is resampled.
Half a second of that lets receivers play out, and two seconds of silence let them find the new rate and let their DACs settle.
All files are checked before the first one plays, so a missing room correction for one of the rates shows at once.
Receivers must follow the rate, as `ravenna-rx` does; others have to be set by hand.

`--unicast` serves receivers on Wi-Fi, as in the Linux sender; see [`receiver.md`](receiver.md), "When the hardware falls short".
With `--card NAME` it is also a room of that name, which receivers find without its address: `ravenna-rx --room NAME`; see "A room by its name" there.
The Mac has no sound card of the sender to take the name from, so without `--card` it is found only with `--from`.
A firewall such as Little Snitch must let `ravenna-tx` accept packets on UDP port 5104, and on port 5100 for the rooms.

### Speakers

Channels are matched to streams by speaker name, never by position.
A 7.1.4 WAV stores the rear pair before the side pair, while the streams carry the sides first, so copying by position would swap them.
`ravenna-tx` prints which file channel feeds each stream.

Give `--layout` for the room, not for the file, so that each speaker keeps its stream whatever is played.
Speakers the file does not have get silence: a 7.1.4 album in a 9.1.6 room leaves the wides and the middle heights silent.
If the file has a speaker that the room does not, its sound is folded into the speakers the room has; see the next section.
A channel count as the layout (`--layout 12`) copies by position.

### Albums with more speakers than the room

Such an album is folded down: a 7.1.4 album plays in a stereo room, with every channel but the LFE in the two speakers.
Without a room file the rules of `sender/rooms/example.conf` are used, which are built in, with `headroom: auto`.
`ravenna-tx` prints what it folds where, and by how much it turns everything down.

A room file gives the layout and rules of your own, which come before the built-in ones.
Copy `sender/rooms/example.conf`, set `layout:`, and use it with `--room`:

```sh
mac/build/ravenna-tx --iface en0 --room my-room.conf "/path/to/album folder"
```

A rule names a missing speaker and where its sound goes, with alternatives for smaller rooms:

```
Ltr: Lrs -3 | Lss -3 | L -3
```

- Rules apply only to speakers the album has and the room does not.
  An album that fits is still sent bit for bit.
- The levels in the example file are a starting point to adjust by ear, not a standard.
- A folded album is no longer bit-exact: sums are computed in double precision and rounded to 24 bits with TPDF dither.
- `headroom: auto` turns every speaker down by the same amount so that the sum can never clip.
  An album that fits the room is not turned down, so a folded one is quieter than the one before it.
  With the example rules a 7.1.4 album drops 4.7 dB in a 7.1 room, 8.7 dB in 5.1 and 13.1 dB in stereo.
  Real music needs far less: in two minutes of one track from each of seven 7.1.4 albums, nothing exceeded full scale in 7.1 or 5.1, and stereo needed 0.9 dB.
  `headroom: 3` is therefore a reasonable choice if automatic is too quiet; clipped samples are counted and reported at the end.
  With `--level-file FILE`, the automatic headroom is replaced by the number of dB in that file, read as it changes, and then nothing clips: where a peak would, the level is turned down by as much, until a second of silence.
  The web player sets it that way on Linux; see [`player.md`](player.md).
- An Atmos decoder that renders the original to the room's layout can do better than any fold-down, because it still has the objects' positions.

### Room correction

A room file can also name correction filters: see [`room-correction.md`](room-correction.md).
This has not been built on a Mac yet.

## How it works

- **PTP and announcements** come from RAVENNAKIT: it follows the grandmaster and announces each stream over Bonjour, with its SDP served over RTSP.
- **A steadier clock.**
  RAVENNAKIT corrects its clock by the full measured error at each Sync message, so its time jumps by the timestamping noise.
  `ptp_track.c` filters that and learns the Mac's clock rate.
  In simulation, 20 µs RMS of noise becomes under 3 µs RMS.
- **Packets** are sent by `rtp_out.c`, not by RAVENNAKIT.
  RAVENNAKIT's packet sender holds each packet until the next one is written and does not set a DSCP value.
- **Timing.**
  Each packet is sent at the PTP time in its own timestamp, and every channel carries the same timestamp.
  A receiver with the default 5 ms link offset has those 5 ms to absorb the network and the Mac's scheduling.
- **No resampling.**
  The PTP clock decides how fast the file is read, and sample values are only reordered into network byte order.

If the grandmaster's time jumps, or the Mac sleeps, the stream restarts on the new time and the file carries on from where it was.

- **Disk and network shares.**
  A separate thread keeps eight seconds of decoded audio in memory, so a slow share does not disturb the streams.
  If it ever runs dry, silence is sent and counted as `underruns`.

## Measured

Loopback on one Mac (M1 Max, macOS 27), 2026-12-15, with the test grandmaster running up to 50 ppm off the Mac's clock:

| Streams | Rate, file | Samples checked | Wrong or missing |
|---|---|---|---|
| 16 | 48 kHz, 24-bit | 23,040,000 | 0 |
| 16 | 96 kHz, 24-bit | 15,360,000 | 0 |
| 2 | 44.1 kHz, 16-bit | 882,048 | 0 |
| 2 | 176.4 kHz, 24-bit (the DSD64 DoP rate) | 3,528,192 | 0 |
| 2 | 352.8 kHz, 24-bit (the DSD128 DoP rate) | 7,056,384 | 0 |

- **Real music:** one whole track from each of 12 albums (7.1.4 WAV, 7.1 FLAC, 192 kHz quad FLAC) decoded to the same samples as ffmpeg, and so did the first 20 seconds of a 9.4 GB W64.
- **Changes of rate, on Linux:** ten files at all eight rates from 44.1 to 384 kHz, nine of them after a change of rate: `ravenna-rx` followed every time and no sample was wrong or missing, by multicast and with `--unicast`.
  Announcing the new rate from a Mac has not been tried.
- **AIFF and Apple Lossless, on Linux:** one track from each of 60 albums and 499 more from the same library, at 44.1 to 192 kHz.
  542 came out with the same samples as ffmpeg; 9 were damaged, which ffmpeg reported too, 3 were AAC, and 5 could not be opened over the share.
  The Mac build with these formats has not been tried.
- **Real music, sent:** 90 seconds of a 7.1.4 album from a network share into a 9.1.6 layout, across a track change, and 30 seconds of 192 kHz quad FLAC.
  All 90.6 million samples matched a reference that ffmpeg had put in order by channel name, with no underruns.
- **Fold-down:** 60 seconds of a 7.1.4 track into 7.1, 5.1 and stereo matched the same sums done by ffmpeg in double precision, apart from the dither (0.5 LSB RMS, 1.5 LSB at most).
  Sent live into a 7.1 layout, all 11.5 million samples arrived as computed.
- **Sending:** in the 30-second 16-stream run, no packet was sent more than 0.04 ms after its due time.
- **Arrival:** packets reached the checker 0.3 to 0.4 ms after their timestamp in the median, and 28 ms in the worst case, over runs of 10 to 90 seconds.
  Those figures include the PTP follower's error, the Mac's own network stack, Little Snitch and the checker's wake-up time, so they do not predict a real network; that has to be measured with a receiver on another machine.
- **Start:** with Little Snitch running, the first few milliseconds of a new stream were refused ("Resource temporarily unavailable").
  The silent lead-in covers this.
- **Grandmaster jump:** a 300 ms jump caused one restart.
- **Announcements:** the streams appeared in Bonjour and the SDP was served correctly over RTSP.

## Tests

```sh
mac/build/ptp-track-test      # clock tracker against a simulated crystal
mac/build/audio-file-test sender/test   # every sample value through the WAV, W64, AIFF, FLAC and M4A readers
mac/build/speakers-test       # file channels reach the right speakers
mac/build/mix-test sender/rooms/example.conf   # room file and fold-down arithmetic
mac/build/find-card-test      # receivers find a sender's rooms, by its address and by asking the network
mac/build/audio-dump list DIR # what would be played, with format and speakers
mac/test/loopback_test.sh     # 16 streams sent and checked on this Mac
```

The loopback test runs a small PTP grandmaster, `ravenna-tx`, and a checker that compares every sample and measures packet timing against the true PTP time.
Its packets have TTL 0 and nothing is announced, so the network does not see them.
A firewall such as Little Snitch has to allow `ptp-test-master`, `ravenna-tx` and `rtp-check`; until it does, they hang without an error.
`find-card-test` asks the network this Mac is on, at UDP port 5100, with made-up names of rooms; Little Snitch lets nothing of a newly built program through for some seconds, so its first run after a build fails where it asks everyone, and the second passes.

## Licences

`mac/` and `sender/` are GPLv3 like the rest of this repository.
RAVENNAKIT is AGPLv3 and libASPL (for the sound card, not used yet) is MIT; both are unmodified submodules.
libFLAC is BSD-licensed.
Apple's lossless decoder, in `third_party/alac` with one change, is under the Apache License 2.0, which GPLv3 allows.
GPLv3 section 13 allows the combination; the built `ravenna-tx` as a whole also carries the AGPL's network clause.
Nothing on the Linux side uses RAVENNAKIT.
The code shared with the Linux sender (see [`linux-sender.md`](linux-sender.md)) is in `sender/src`.
