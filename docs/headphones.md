<!--
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
-->
# Headphones: a plan

**Status: a plan. Nothing here is built.**

A renderer that makes its own binaural output is the better way, and needs none of this: it works from the objects of an Atmos mix, which the sender never gets.
Set it to two channels and play to a stereo sound card with no room file; the streams carry that bit for bit.
This plan is only for sources that have no such renderer.

The aim is to hear a surround or Atmos mix on headphones as if from the speakers of a room.
Each speaker's sound goes to both ears, through a pair of filters that describe how sound from that direction reaches the left and the right ear.
Such a pair is a head-related impulse response (HRIR); with the sound of a room included it is a binaural room impulse response (BRIR).

`ravenna-tx` would do the filtering and send two streams, `L` and `R`.
Any stereo receiver plays them, so receivers do not change.

## What is there already

- **The filters' arithmetic.**
  The Convolver library lets every input feed every output through a filter of its own, and its `.cfg` format can describe 12 inputs and 2 outputs.
- **Folding.**
  A room file's rules bring an album's speakers down to those of the room, and the fold-down is multiplied into the filters, so samples are computed and rounded once.
- **Live sound.**
  What a program plays into a sound card of `install-tx.sh` already passes through the room file's filters, as files do.
- **Channel names.**
  A 12-channel program or file is taken as 7.1.4 in WAV order, and channels are matched by speaker name.

## What is missing

- **A room with fewer streams than filtered speakers.**
  Today `correct_make()` in `sender/src/correct.cpp` wants a `.cfg` with one input and one output for every speaker of the room.
  For headphones the inputs are the speakers of a room that is not there, and the outputs are the two ears.
- **Filters.**
  The project ships none, and does not measure or design any.
- **A way to make the `.cfg`** from the files in which HRIR sets are published.

## The room file

```
layout: stereo
binaural: hrir
binaural-layout: 7.1.4
binaural-order: L R C LFE Lrs Rrs Lss Rss Ltf Rtf Ltr Rtr
headroom: 6
```

- `layout` stays what the receivers play: two streams, `L` and `R`.
- `binaural` is a `.cfg` file or a folder of them, beside the room file, as `correction` is.
  The one for the sample rate is used; it must have one input for every speaker of `binaural-layout` and two outputs, the left ear first.
- `binaural-layout` names the speakers that the filters stand for.
  The folding rules apply towards it: a 9.1.6 album is folded into a 7.1.4 set as it would be for a 7.1.4 room.
- `binaural-order` names the speaker of each input, if they are not in WAV order.
- `headroom` covers the fold-down and the filters together, as with a correction.
- `binaural` and `correction` in one room file are refused.
  A correction for the headphones themselves can be worked into the filters by whoever makes them.

A stereo album needs no special case: it is `L` and `R` of the virtual room, which gives the crossfeed that those two speakers would have.

The LFE channel has no direction.
A set with no filter for it leaves the choice to the folding rules, `LFE: L 4 R 4` or `LFE: drop`, as in a room with no subwoofer.

## Steps

1. **Check the library** with a `.cfg` of 12 inputs and 2 outputs: loading, the safe level, and `convolve` on a file.
   Nothing in it looks limited to as many outputs as inputs, but no test covers it.
   Add that test to Convolver's `make check`.
2. **Room file** (`mix.hpp`, `mix.cpp`): the three keys, with the same checks as `correction` and `correction-order`.
3. **Plan** (`make_plan()` in `tx.cpp`): with `binaural`, fold towards the speakers of `binaural-layout` instead of the room's.
4. **Filters** (`correct.cpp`): take the order of the inputs and of the outputs apart.
   `cfg_find()` is asked for the virtual speakers as inputs, and the outputs must be the room's two.
   The rest, working the fold-down into the filters and the level, is the same code.
5. **Tests** in `make -C sender check`: a 7.1.4 album and a 9.1.6 album through a known 12-to-2 set, compared with the same sums done directly; a stereo album; a live feed with the filter.
   `check-stream` with unit impulses, every sample compared at a receiver.
   An album played with a room file that has no `binaural` must stay bit for bit.
6. **A converter**, `tool/hrir-to-cfg`, from the 14-channel WAV that HeSuVi and Impulcifer write to a `.cfg` and the WAV files it names.
   That format has seven ear-level speakers and no heights; its channel order has to be checked against a known file before this is written.
7. **Documentation**: this file becomes the description, `sender/rooms/headphones.conf` is an example, and `linux-sender.md` shows a sound card for headphones:

   ```sh
   sudo sender/install-tx.sh --card headphones eth0 --room /etc/aoimmersive/headphones.conf
   ```

   A program that plays 7.1.4 to `hw:headphones` is then heard binaurally by the receiver of that card.

Steps 1 to 5 are one change, with test filters only.
Steps 6 and 7 follow once real filters have been listened to.

## Open questions

- **Sample rates.**
  Filters are never resampled, and HRIR sets are mostly published at 44.1 or 48 kHz only.
  A program that plays at 96 or 192 kHz would be refused.
  Either the converter of step 6 writes a set for every rate, which is resampling done once and outside the sender, or the rule is given up for these filters.
  The first keeps the rule and is proposed.
- **Heights.**
  A set for 7.1.4 or 9.1.6 needs filters for directions above the head.
  They can be taken from a measured sphere of directions (SOFA files) for the angles of the speakers, which is a second converter and needs a reader for that format.
- **Delay of live sound.**
  The filter adds one block of delay, 1024 samples for a filter of up to 1024 taps and as many samples as the next power of two for longer ones, up to 65,536.
  An HRIR is short, 5 to 20 ms at 48 kHz; a BRIR of half a second adds 0.7 s, which is too much for film sound.
  A smaller block for long filters costs processor time; `make bench` in Convolver can say how much.
- **DSD** cannot be filtered and is refused, as with a correction.

## Not planned

- **Head tracking**, which needs the filters to change with the head's direction many times a second.
- **Measuring** a listener's own ears, and choosing among published sets.
- **Atmos objects.**
  The sender gets the channels that a decoder has already made, never the objects.
