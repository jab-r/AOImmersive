<!--
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
-->
# Headphones

`ravenna-tx` can render a surround or Atmos mix for headphones: each speaker of the album is heard from its direction, as if from the speakers of a room.
It sends two streams, `L` and `R`, which any stereo receiver plays, so receivers do not change.

The rendering is done by the [Open Audio Renderer](https://github.com/AOMediaCodec/oar) of the Alliance for Open Media, the reference renderer of IAMF.
It turns the speakers into third-order Ambisonics and that into two ears, with filters of its own.
It comes to `ravenna-tx` through the [Convolver](https://github.com/jab-r/Convolver) project, which holds the processing of the sound for this one: Convolver tells the renderer which speakers an album has, and `ravenna-tx` sets the level and sends the two ears.

**Status: works on a Mac and on Linux, by the checks below, and has been heard from a sender of each.**
The rendering moved into Convolver after those checks, on 2027-01-01: since then it has been built and checked on the Mac only, where what is sent is byte for byte what it was before.
Linux was checked in a container on a Mac and, on 2027-01-01, on a Linux machine of its own (x86-64, Ubuntu 24.04, GCC 13.3, kernel 6.8): `make -C sender check` with the optional parts and without them, and the stream test with `HEADPHONES=ambient` on its wired interface (60,340 packets, no wrong sample, turned down by 18.8 dB for a peak).
An album has been played through it from that Linux machine's page to headphones, once; see "Measured".

A renderer that works from the objects of an Atmos mix is the better source where there is one, since the sender only ever gets the channels that a decoder has made.
Set that renderer to two channels and play to a stereo room with no `binaural` line; the streams carry it bit for bit.

## Build

Check out Convolver beside this project, with the renderer, which is a submodule of it:

```sh
git clone --recurse-submodules https://github.com/jab-r/Convolver ../Convolver
git -C ../Convolver submodule update --init third_party/oar    # or this, in a Convolver that is there already
make -C sender                  # Linux: finds ../Convolver and the renderer in it
make -C sender OAR=/some/where  # another checkout of the renderer, and CONVOLVER=/some/where likewise
make -C sender OAR=             # without the renderer
mac/build.sh                    # the Mac: finds them, or where CONVOLVER and OAR say; OAR= builds without
```

The submodule fixes which commit of the renderer is used: the one that the figures below were made with.
A Convolver whose submodule has not been fetched gives a build without the renderer, and the build says so in a line.
Convolver's Makefile has the renderer built, by the renderer's own build, into `sender/build/oar` or `mac/build/oar`.
A `build/oar` from when the renderer was checked out beside the projects is set up anew by itself, which builds the renderer once more.
That needs cmake 3.28 or later, a compiler for C++20 and, the first time, the network: it fetches Abseil, Eigen, PFFFT and GoogleTest.
`ravenna-tx` itself is still built as C++17, and the renderer's libraries are linked into it, so nothing else has to be installed where it runs.

Without the renderer everything else works, and a room file that asks for it is refused.
Without Convolver (`CONVOLVER=`) there is no rendering for headphones either, whether the renderer is there or not.
A Convolver from before it had the rendering (no `src/headphones.hpp`) is refused by the build, which says so.

The renderer is under the BSD 3-Clause Clear License, which allows it to be part of a GPL program: the Free Software Foundation lists that licence as compatible with version 3 of the GPL.
So a `ravenna-tx` that contains it is passed on under the GPL like any other, with the renderer's copyright notice and disclaimer beside it (`LICENSE` in its folder), which its licence asks of a binary.
That licence grants no patent rights of itself; those come from the Alliance's patent licence beside it (`PATENTS`), which is royalty-free and has conditions of its own.
What the renderer's build fetches and links in has licences of its own: Abseil the Apache License 2.0 and Eigen mostly the MPL 2.0, both on that list as compatible with version 3 of the GPL, and PFFFT a BSD-style licence.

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
- A `ravenna-tx` that was built without the renderer refuses such a room file when it starts.
  The last line of `ravenna-tx --help` says whether it has it.

On a Mac the page writes that room file for a stereo room, at a choice under the room's name; see "Headphones" in [`mac-sender.md`](mac-sender.md).
On Linux the web player's page has the same choice for a stereo room, under the room's name in **Rooms**; see "Surround albums" in [`player.md`](player.md).
There the senders are services that the page does not start, so the page says its choice to the room's sender in a file, and the sender does the rest:

- `--headphones-file FILE` names the file; for a sender of a sound card it is `/run/aoimmersive/headphones-CARD` without being named.
- The file holds `direct`, `ambient` or `reverberant`, and then a stereo room is as if its room file said `binaural`; empty, absent, or with anything else in it, albums are folded down.
- When the file says another choice, the sender says so and ends, and its service starts it anew with that, two seconds later.
  A sender that is run by hand just ends.
- The file is not followed, and the sender says so once, where the choice could not hold: a room that is not stereo, a room file that says `binaural` itself or corrects a room, or a `ravenna-tx` without the renderer.

A room file by hand still does the same without the page: `--room FILE` in `TX_OPTIONS` of the card's settings file, as in [`linux-sender.md`](linux-sender.md).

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

Handed over at the play socket, as the Mac's page hands its files over, a file of 4, 6, 8 or 12 channels that names no speakers is taken in the order of a WAV file instead, the rears before the sides, as the sound of a program is.
That is the sender's rule for all that comes in at its input, for speakers as for headphones; a file that names its speakers is read the same either way.

### Live sound

What a program plays into the sender's input (`--input`) is rendered as files are, so the input has to have more channels than two.
**A program's sound has been rendered once, on Linux**: the web player there played an album of 12 channels into a stereo room's sound card; see "Measured".
On a Mac it has not been tried.
Files that are handed over at the play socket (`--play-socket`), as the Mac's page hands over the library's, come in the same way and are rendered; that is checked, see "Measured".
The Linux player plays its files into the room's sound card instead, so there they are a program's sound.

- **Linux:** a sound card of `install-tx.sh` whose stereo room is set to headphones, on the player's page or with a room file, and a program that plays 7.1.4 into it.
  The card has no names for the channels, so they are taken in the order of a WAV file with as many.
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
On that Linux machine, a PC of 16 cores, `binaural-test` gave 1.7 % of one core for 7.1.4 direct at 48 kHz, 2.6 % for 9.1.6 ambient, and 12.9 % at 192 kHz.
A small Linux board has not been measured; `make -C sender check` prints these figures for the machine it runs on.

The streams themselves, in the container, with a pretend PTP clock (`HEADPHONES=ambient sender/test/linux_stream_test.sh`, part of `make -C sender check-stream`):

| Album | Filters | Result |
|---|---|---|
| 16 channels of full-scale noise at 48 kHz, 15 s | `direct` | 1,440,480 samples of the two streams compared with what the renderer gives off line (`audio-dump`): none wrong or missing |
| the same | `ambient` | 1,456,320 samples, none wrong or missing |
| 12 channels at 96 kHz, 10 s | `ambient` | 1,952,640 samples, none wrong or missing |

The same test on the Mac, with a test grandmaster (`HEADPHONES=ambient mac/test/loopback_test.sh`, and `DOMAIN=114` beside the grandmaster of the Mac's own rooms), the same day.

| How the file came | Result |
|---|---|
| named to `ravenna-tx`, 16 channels, 30 s, `ambient` | 2,896,320 samples compared with what the renderer gives off line, none wrong or missing, no packet late, no restart; turned down by 18.8 dB for a peak |
| handed over at the play socket by `ravenna-play`, as the page does it (`PLAYED=1`), 16 channels, 20 s, `ambient` | 4,779,744 samples with the silence that follows, none wrong or missing, no restart |
| without headphones, for comparison: 16 channels, 30 s | 23,040,000 samples, none wrong or missing, no packet late, no restart |

Earlier that day the same runs had the samples right and the timing wrong: restarts, and senders that did not settle on PTP at all.
That was the Mac and not the renderer: its own receiver was holding up every send of the machine for most of a second in every eleven, see [`receiver.md`](receiver.md), "A room by its name"; the runs above are from after that was put right.

The page's choice (`mac/test/control_test.py`, with stand-ins for the sender and the devices): a stereo room that is set to headphones gets its sender started anew with a room file for those filters, which is kept; other rooms and other filters are refused; a sender without the renderer is offered none.
The real page on that Mac offers the choice for its stereo rooms since it was started with this build.
The choice was made there and an album heard through it: a 12-channel album to a stereo room set to `ambient`, played by that Mac's own receiver, with no restart of the sender (2027-01-01).
The page does not say that an album is being rendered: the sender says which filters it has only when it starts, and the page keeps its last lines.

The choice on the Linux player's page, on a Linux PC (x86-64, Ubuntu 24.04) with the sender and the player installed as services, 2027-01-01, once:

- "For headphones, ambient" was picked under a stereo room on the page.
  The room's sender said that albums were now to be rendered, ended without an error, and was started anew by its service two seconds later, saying that it renders with those filters.
- The page's player then played an album of 12 channels, 7.1.4 at 48 kHz, into the room's sound card.
  The sender took the channels as `L R C LFE Lrs Rrs Lss Rss Ltf Rtf Ltr Rtr` and rendered them: 27,951 packets to the end of what was played, none late, no underrun, no restart.
- The room's receiver was one on a Mac on the same network, with headphones on its DAC.
  It was sent the two streams a second after the sound began, and the owner heard the album through it.
- `player_test.py` has what the page writes for the sender and when.
  `sender/test/headphones_file_test.sh`, part of `make -C sender check-stream`, has what the sender does with it: the two streams of a 7.1.4 album against the renderer's and against the fold's, a sender that ends when the choice changes and not otherwise, and the cases where the file is not followed.
  It passed on that PC, sent on its loopback interface.

Not tried there: the other two filters, the way back to folded down, an album of 16 channels, another rate than 48 kHz, and whether the samples that arrived are the renderer's, which only the tests compare.

## Not built

- **A sound device with more channels than its room has streams**, on a Mac, so that a program's surround sound could be rendered there.
  The page's choice for a stereo room renders the library's albums; a program's sound reaches such a room as stereo.
- **Filters of one's own**, such as a measured set of head-related impulse responses; the renderer's three sets are the choice.
- **Head tracking**, which the renderer can do and the sender has nothing to feed.
- **Atmos objects.**
  The sender gets the channels that a decoder has already made, never the objects.
