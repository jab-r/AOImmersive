<!--
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
-->
# Headphones

`ravenna-tx` can render a surround or Atmos mix for headphones: each speaker of the album is heard from its direction, as if from the speakers of a room.
It sends two streams, `L` and `R`, which any stereo receiver plays, so receivers do not change.

The rendering is done by the [Open Audio Renderer](https://github.com/AOMediaCodec/oar) of the Alliance for Open Media, the reference renderer of IAMF, which is linked into `ravenna-tx`.
It turns the speakers into third-order Ambisonics and that into two ears, with filters of its own.

**Status: works on a Mac and on Linux, by the checks below. Nobody has judged the sound yet.**
Linux was checked in a container on a Mac; it has not run on a Linux machine of its own or played through a DAC there.

A renderer that works from the objects of an Atmos mix is the better source where there is one, since the sender only ever gets the channels that a decoder has made.
Set that renderer to two channels and play to a stereo room with no `binaural` line; the streams carry it bit for bit.

## Build

Check out the renderer beside this project:

```sh
git clone https://github.com/AOMediaCodec/oar ../oar
make -C sender                  # Linux: finds ../oar
make -C sender OAR=/some/where  # or elsewhere
make -C sender OAR=             # without it
mac/build.sh                    # the Mac: finds ../oar, or where OAR says; OAR= builds without
```

The renderer is built by its own build into `sender/build/oar` or `mac/build/oar`.
That needs cmake 3.28 or later, a compiler for C++20 and, the first time, the network: it fetches Abseil, Eigen, PFFFT and GoogleTest.
`ravenna-tx` itself is still built as C++17, and the renderer's libraries are linked into it, so nothing else has to be installed where it runs.

Without the renderer everything else works, and a room file that asks for it is refused.

The renderer has its own licence, the BSD 3-Clause Clear License, and a patent licence beside it (`LICENSE` and `PATENTS` in its folder).
Read both before giving a `ravenna-tx` that contains it to anyone else.

## Use

A room file for headphones (`sender/rooms/headphones.conf`):

```
layout: stereo
binaural: ambient
headroom: auto
```

```sh
sender/build/ravenna-tx --iface eth0 --room sender/rooms/headphones.conf "/path/to/album folder"
```

- `layout` is what the receiver plays, and must be `stereo`; it may be left out.
- `binaural` names the renderer's filters:

  | | Length at 48 kHz | What the renderer's documentation says |
  |---|---|---|
  | `direct` | 256 samples, 5 ms | the way from each direction to the ears alone: precise places, least colour |
  | `ambient` | 8192 samples, 171 ms | with the reflections of a moderate room; its default |
  | `reverberant` | 8192 samples, 171 ms | with more of the room, for more sense of space |

- `binaural` and `correction` in one room file are refused: headphones have no room to correct.

### Which albums are rendered

An album or a program with **more than two channels** is rendered.
A stereo album is sent as it is, bit for bit, and a mono one goes to both ears by the usual rule.

Every speaker has its place, so the room file's rules for missing speakers are not used:

| Speakers of the album | Where the renderer has them |
|---|---|
| L R, C | 30° left and right, and ahead |
| Lss Rss with Lrs Rrs (7.1) | 90° and 135° |
| Lss Rss alone (5.1) | 110°, the one surround pair of 5.1 |
| Lw Rw | 60° |
| Ltf Rtf, Ltm Rtm, Ltr Rtr | 45° up, at 45°, 90° and 135° |
| LFE | ahead and below, in both ears alike, at the level it has in the album |

The LFE channel is not raised by the 10 dB that a subwoofer would add, and not left out.

Channels are matched by speaker name, as everywhere else.
A file that does not name its speakers is taken as the layout with as many channels, in the order of the streams: 4, 6, 8, 12, 14 or 16 channels as quad, 5.1, 7.1, 7.1.4, 7.1.6 or 9.1.6.
That is how 7.1.6 and 9.1.6 files are read, since a WAV file has no names for the middle heights.
`ravenna-tx` prints the speakers it takes the channels for.

### Live sound

What a program plays into the sender's input (`--input`) is rendered as files are, so the input has to have more channels than two.
**This has not been tried yet**, on either system: the checks below play files.

- **Linux:** a sound card of `install-tx.sh` with a room file for headphones, and a program that plays 7.1.4 into it.
- **Mac:** a loopback device with more channels, such as BlackHole 16ch set to 7.1.4 in Audio MIDI Setup, as `--input`.
  A room of the project's own virtual audio device has as many channels as the room has speakers, so a room for headphones gets stereo from the programs; a device with more channels than streams is not built yet.

Rendering adds one block of delay to live sound, 21 ms at 48 kHz (23 ms at 44.1 kHz), on top of what the input has already.
Files are read ahead, so for them it adds none.

### Level

The renderer can give more than full scale: each ear gets the sum of every speaker, and a speaker's own way to the ear raises some frequencies.
Twelve speakers with the same sound at -6 dB came out 12.7 dB over.

- `headroom: auto` starts an album as it comes out of the renderer; a number starts it that many dB lower.
- Where a peak would clip, the level is turned down by as much as it takes, by the sample that would have clipped, and stays there until a second of silence.
  So nothing clips, and the level only ever goes down while music plays.
- At the end `ravenna-tx` says by how much it turned down.
  With that number as `headroom`, the same album plays at one level from start to end.
- A level file (`--level-file`, the player's control for the headroom of a mix) is followed in place of the room file's number.

The renderer's own limiter is turned off: it would change the level from moment to moment.

## What it does to the samples

- The renderer computes in 32-bit floating point.
  Its two outputs are rounded to 24 bits once, with TPDF dither.
- Its filters are made for 48 kHz and it fits them to the album's rate, so at 96 kHz and above nothing over 24 kHz is passed.
- Tracks join without a gap, and the end of the last filter is played out.
- A room file without `binaural` changes nothing: an album that fits the room is still sent bit for bit.
- DSD is refused, because it can only be sent as it is.
- The test tone (`--tone`) is sent as it is.
- Rendering happens in the thread that reads ahead, so it cannot delay a packet.

## Measured

2027-01-01, `binaural-test` of `make -C sender check` and of `mac/build.sh`, on a Mac (Apple M1 Max, macOS 27.3) and in a Debian 13 container on it (GCC 14.2, aarch64).
The figures are the Mac's.
The container's differ by up to 0.2 dB, because the test's noise is another there: the two C++ libraries draw it differently.

| What | Result |
|---|---|
| 7.1.4, a burst of noise on each speaker, `direct` | left speakers 10 to 16 dB louder in the left ear, their partners as much in the right within 0.01 dB; C and LFE the same in both ears within 0.01 dB |
| 9.1.6, `ambient` | the same, within 0.15 dB, with Lw, Rw, Ltm and Rtm on their sides and the LFE in the middle |
| 5.1 against 7.1 without rears | the fronts the same within 1 LSB; the surrounds elsewhere |
| First sound of a speaker | 80 samples (1.7 ms) after it sounds: the way to the ear, no delay of the renderer |
| An album in two files, the join inside a block | the same as in one file, bit for bit |
| A click in the last frame | played out for 255 samples (5.3 ms) with `direct` and 8191 (170.6 ms) with `ambient`; after that only the dither |
| `headroom` 12 and 24 | 12.000 dB apart |
| Every speaker at -6 dB with the same noise, `headroom: auto` | turned down by 12.7 dB, peak at full scale, no sample clipped; with 12.7 dB from the start the rest of the album is the same within 1 LSB |
| 1 kHz from the left speaker at 44.1, 88.2, 96 and 192 kHz | within 0.01 dB of 48 kHz in both ears; blocks of 21 to 23 ms at every rate |

Processor time, of one core:

| | Mac | The container on it |
|---|---|---|
| 7.1.4, `direct`, 48 kHz | 0.8 % | 3.7 % |
| 9.1.6, `ambient`, 48 kHz | 1.3 % | 8.9 % |
| 9.1.6, `ambient`, 192 kHz | 7.5 % | 42.7 % |

The container's processors are slower at this than the Mac's own: a program that only calls the renderer took three to six times as long there.
A small Linux board has not been measured; `make -C sender check` prints these figures for the machine it runs on.

The streams themselves, in the container, with a pretend PTP clock (`HEADPHONES=ambient sender/test/linux_stream_test.sh`, part of `make -C sender check-stream`):

| Album | Filters | Result |
|---|---|---|
| 16 channels of full-scale noise at 48 kHz, 15 s | `direct` | 1,440,480 samples of the two streams compared with what the renderer gives off line (`audio-dump`): none wrong or missing |
| the same | `ambient` | 1,456,320 samples, none wrong or missing |
| 12 channels at 96 kHz, 10 s | `ambient` | 1,952,640 samples, none wrong or missing |

The same test on the Mac (`HEADPHONES=ambient mac/test/loopback_test.sh`) has not been run: on the day the Mac's stream test did not get past waiting for PTP, without headphones either.

## Not built

- **A room for headphones in the Mac's control page**, whose sound device has the speakers of a layout while the room sends two streams.
- **Filters of one's own**, such as a measured set of head-related impulse responses; the renderer's three sets are the choice.
- **Head tracking**, which the renderer can do and the sender has nothing to feed.
- **Atmos objects.**
  The sender gets the channels that a decoder has already made, never the objects.
