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
