<!--
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
-->
# Room correction

`ravenna-tx` can run every speaker through a correction filter before its stream is sent.
The filters come from a measurement program, as WAV impulse responses with a `.cfg` file.
The filtering is done by the [Convolver](https://github.com/jab-r/Convolver) project, whose `docs/filters.md` describes the files.

**Status: works on Linux, with test filters.**
It has not been tried with filters from a real measurement program, through a DAC, or on a Mac, where it has not been built either.

## Build

Check out Convolver beside this project and build as usual:

```sh
make -C sender                        # finds ../Convolver
make -C sender CONVOLVER=/some/where  # or elsewhere
make -C sender CONVOLVER=             # without room correction
```

Without it everything else works, and a room file that asks for a correction is refused.

## Use

In the room file (see `sender/rooms/example.conf`):

```
layout: 7.1.4
headroom: auto
correction: filters
```

`correction` is a `.cfg` file or a folder of them, beside the room file.
The one for the album's sample rate is used, and it must have one input and one output for every speaker of the room.
If there is none for that rate the album is refused, because filters are never resampled.
A playlist with several rates needs a filter for each, which is checked before anything plays.

### Which channel is which

A `.cfg` file only numbers its channels.
They are taken to be in the order of a WAV file, which has the rears **before** the sides:

| Channel | 0 | 1 | 2 | 3 | 4 | 5 | 6 | 7 | 8 | 9 | 10 | 11 |
|---|---|---|---|---|---|---|---|---|---|---|---|---|
| 7.1.4 | L | R | C | LFE | Lrs | Rrs | Lss | Rss | Ltf | Rtf | Ltr | Rtr |

If yours are in another order, say so with `correction-order` and the speaker names.
9.1.6 and 7.1.6 always need that line, because WAV has no place for the middle heights.
`ravenna-tx` prints the order it uses.
Check it: a wrong order gives speakers each other's correction, and nothing can detect that.

### Level

With a correction, `headroom` covers the filters and any fold-down together, and applies to every album.
`auto` turns all speakers down just enough that no signal could ever clip, which with long filters is usually far more than music needs.
A number, such as `headroom: 6`, is a fixed reduction in dB; clipped samples are counted and reported at the end.

## Speakers that are not where they should be

A filter for one speaker corrects its distance, level and tone, but not the direction its sound comes from.
`tools/speaker_remap.py` writes a correction that shares a channel among the two or three speakers around the place where it should be heard, so that at the seat it is heard from there.

**Status: computed and checked, not heard.**
What it writes was played through Convolver and through the sender's correction, and every speaker got each channel at the level and delay intended.
No room has been set up with it, so how well the placed sounds hold has not been judged by ear.

### Use

Write down where each speaker is, seen from the seat, in a file:

```
# degrees to the right (left is negative), degrees up, metres
L:   -22  0  3.10
R:    31  2  2.95
C:     1  0  3.00
# or metres to the right, forward and up
Lss: at -1.90 0.50 0.10
```

Every speaker of the room needs a line, except the subwoofer, which has no direction; a line for `LFE` only gives its distance.
Then:

```sh
tools/speaker_remap.py --room room.conf --out remap positions.txt
```

It prints, for each channel, where it should be heard, how far off its speaker is and what is done, and writes the folder `remap` with a `.cfg` for each sample rate.
Name that folder in the room file as `correction: remap`.
For 9.1.6 and 7.1.6 it also prints the `correction-order` line that the room file needs.

- **A speaker that is near enough keeps its channel alone**: within 3 degrees in front, 10 degrees elsewhere. `--front` and `--elsewhere` change that.
- **Distances become delays**, so that all speakers are heard at the same time, if every speaker has one.
  Without that, a sound shared by two speakers is heard from the nearer one. `--no-delays` leaves them out.
- **Correction filters you already have are kept** with `--filters FOLDER`: each speaker keeps its own filter and delay, and is given the new mix of channels.
  That needs filters with one for each speaker, from its own channel; the distances are then not used, since such filters do the timing.
- **A speaker that is given several channels can clip**, so `headroom: auto` turns every speaker down, by the amount the tool prints, and then no channel is bit for bit.
  With `headroom: 0` a speaker that is given its own channel only is still sent bit for bit, and clipped samples are counted.
- **Levels are taken to be equal.** Speakers that differ in level need a correction that evens them first.

### Where the channels belong

| | L, R | C | Lw, Rw | Lss, Rss | Lrs, Rrs | Ltf, Rtf | Ltm, Rtm | Ltr, Rtr |
|---|---|---|---|---|---|---|---|---|
| To the side | 30 | 0 | 60 | 90 | 140 | 45 | 90 | 135 |
| Up | 0 | 0 | 0 | 0 | 0 | 35 | 45 | 35 |

In a room without rear speakers, Lss and Rss belong at 110.
These are our reading of the usual recommendations, which give ranges and not single angles.
For another place, add a line such as `intended Ltf: -40 40` to the positions.

### What it cannot do

- **Only between speakers.** A sound cannot be put where no speakers are around it: with nothing behind or above the seat there is no rear or height.
  Such a channel stays on its own speaker, and the tool says so.
- **One seat.** The place is right at the seat the positions were taken from. Elsewhere a shared sound moves towards the nearer speaker.
- **A shared sound is not a speaker.** It is less sharp than one, and beside the seat, where each ear hears one speaker more than the other, it is less steady than in front.
- **Positions are yours to measure.** Nothing here finds them from a microphone yet.

`make -C sender check-remap` runs the tool against rooms whose answers are known.

## What it does to the samples

- A corrected speaker is computed in double precision and rounded to 24 bits once, with TPDF dither. A fold-down is part of the same sum.
- Without `correction` nothing changes: an album that fits the room is still sent bit for bit.
- Tracks join without a gap, and the end of the last filter is played out.
- DSD (DoP) is refused, because filtering would turn it into noise.
  A player that makes the DSD, such as HQPlayer, can do the correction before.
- The test tone (`--tone`) is sent without correction.
- Filtering happens in the thread that reads files ahead, so it cannot delay a packet.

## Measured

2026-12-16, Xeon W-2245, Ubuntu 24.04, streams sent and received on the same machine with a pretend PTP clock:

| Streams | Filters | Result |
|---|---|---|
| 16 at 48 kHz, 15 s | unit impulses | 11,520,000 samples checked, none wrong or missing |
| 16 at 96 kHz, 20 s | 131,072 taps (1.4 s) each | no late packets, no underruns; samples not checked |

`make -C sender check` compares a 7.1.4 album, folded into 5.1 and filtered, with the same sums done directly: only the dither differs (0.5 LSB RMS, 1.5 LSB at most).
To repeat the first row, write a room file with unit impulses and give it to `sender/test/linux_stream_test.sh` as `ROOM=FILE`.
