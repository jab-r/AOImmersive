<!--
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
-->
# ravenna-rx — the receiver

`ravenna-rx` is this project's receiver.
One instance joins one Ravenna / AES67 stream, or several mono streams that become the channels of one DAC, and plays it in phase with every other receiver on the same PTP clock, for as long as the stream runs.

The code is in [`../receiver/`](../receiver/).
It is self-contained: it needs only libc and ALSA, or CoreAudio on a Mac, and nothing from AOEther.

**Status:** the PCM resampler, the DSD re-modulator and the servo are tested and measured as algorithms (below).
The receiver compiles without warnings on Debian 12, 13 and unstable and on Ubuntu 22.04 and 24.04 (in containers; arm64, and x86-64 on Ubuntu 24.04).
On one machine it has played through a real USB DAC on PTP time, silence and music; see "What a DAC says about its position".
One listener has heard it, on one stereo DAC; two real DACs have not been compared.
It has played real streams over a wired network and over Wi-Fi into a pretend DAC that notes when each sample would be heard; see "When the hardware falls short".
In a Debian 13 container it has received real RTP streams with ALSA recording instead of playing: one, two, three and eight mono streams came out with every sample in its place (`make check-stream`).
On macOS it has played real streams into a loopback device, bit for bit and in sync, and music into one USB DAC; see "On a Mac".

## Why a receiver has to keep correcting

Three clocks are involved in playing a network stream.

1. **The network clock.**
   A PTPv2 grandmaster distributes time, and every receiver's `CLOCK_TAI` follows it.
2. **The stream's timestamps.**
   The sender stamps every RTP packet with the PTP time, counted in samples, at which its first sample was taken.
   At the 1 ms packet time used here, that is 1000 timestamps per second.
3. **The DAC's sample clock.**
   This decides when samples actually leave the converter.

Timestamps say *when* each sample should play.
They do not make the DAC run at the right rate: a USB DAC or an I2S HAT has its own crystal, which is a few parts per million fast or slow, and nothing on the network can reach it.
At 20 ppm a DAC gains or loses about one sample per second against the stream.
A receiver that only aligned the start would be audibly out of phase with its neighbours within a minute.

So `ravenna-rx` runs a closed loop the whole time:

| Step | What happens |
|---|---|
| Measure | About a thousand times a second: when the next sample handed to ALSA will reach the DAC (the time now, plus the audio already queued), minus when its timestamp says it should (sampling instant plus the link offset). |
| Filter | Readings are averaged over 100 ms and passed through a slow, critically damped servo. Its output settles at the DAC crystal's own offset. |
| Correct | A band-limited interpolator trims the playout rate by that many parts per million. |

Packet arrival jitter does not disturb the reading, because a late packet finds the queue shorter by the same amount.

## What a DAC says about its position

A USB DAC's driver counts what has been played in steps of 1 ms.
Asked once per 1 ms packet, it is always caught at nearly the same point of its step, and that point creeps as the crystals drift.
The answer is then wrong by up to a millisecond in a pattern that takes about half a minute to come round, and the loop would follow it.

So the receiver asks at random moments, which turns the steps into noise, and it uses the steadier of the driver's two figures: the fill of ALSA's buffer, plus the long average of what the driver has already passed on to USB.
The code is in `dac_pos.c`.

Measured on 2026-12-16 with an iFi USB DAC (XMOS) on a fitlet2 (Celeron J3455, kernel 5.15), `ravenna-tx` several switches away, PTP, 48 kHz, stereo silence, three minutes each.
These are the receiver's own readings, not a recording of the output.

| Readings | `--link-offset-ms` | Phase error after the first 40 s | Rate trim |
|---|---|---|---|
| once per packet, as before | 25 | up to 430 µs, in single 100 ms readings | −53 to +130 ppm |
| as now | 10 | never settled | |
| as now | 25 | two runs: at most 33 µs averaged over 10 s, and 11 µs after the first minute; 100 ms readings vary by about 40 µs RMS | −21 to +23 ppm |

**The link offset has to leave the driver something to spare.**
This one keeps 9.6 ms in flight.
With only 10 ms queued ALSA's buffer runs empty all the time and the figures are useless; the receiver says so in its log.
Use 25 ms or more with a USB DAC.

In `make check` a simulated DAC of this kind is held within 12 µs, where one reading per packet gives up to 590 µs.

One thing remains: the count is half a step old on average, so the DAC is heard a constant 0.5 ms or so off.
DACs of one kind cancel; different ones need different link offsets.

### The start

A DAC does not start exactly when it is told to.
This one is 0.3 to 0.6 ms late, and after a change between the 44.1 and 48 kHz families it runs on the wrong crystal for about 0.2 seconds, 9 % too fast or too slow, which puts it 20 ms out.

So after every start the receiver waits until the DAC runs steadily, usually 0.3 seconds and up to 1.3 after a change of family, and then puts the whole error right in one step, by leaving out samples or putting in silence.
From then on it only slews.
`ravenna-tx` sends silence for that long, so the step is not heard.
Where there is none, as when a receiver joins in the middle of a track or starts again after a dropout, it is a short skip.

## When the sample rate changes

Without `--rate` the receiver plays whatever rate the stream has, from 44.1 to 768 kHz, and follows when it changes.
A multicast stream does not say what its rate is, so the receiver compares how fast the timestamps count with the arrival of the packets; 0.2 seconds are enough (`rate_find.c`).
Until then it is silent, also after a pause at the same rate.
With `--from` the sender says the rate.
Then it opens the DAC anew.
If the DAC does not do the rate, the receiver says so and stays silent until the next change.

A sender that does not start with silence loses its first 0.2 seconds and more this way; give `--rate` for such a one.

Measured on 2026-12-16 on the fitlet2 and the DAC above, 25 ms link offset, files of silence at 44.1, 96, 48, 192, 88.2, 384, 176.4, 352.8 and 44.1 kHz in a row: it followed every time without losing anything, and about one second after the last step its phase error was at most 0.15 ms.
The same held for albums one after the other and, four times out of four, for joining in the middle of a track.
Changes of family took the longest, about 2 seconds in all.
Pieces of music at 44.1, 96, 192 and 44.1 kHz in a row played without clicks at the changes, to one listener, who heard one brief dropout elsewhere: 0.12 seconds of packets were missing.

At higher rates the resampler needs more of the processor.
Measured on 2026-12-17 on the fitlet2 (Celeron J3455), one stereo DAC that really ran at each rate, share of one of its four cores: 21 % at 44.1 kHz, 33 % at 192 kHz, 51 % at 384 kHz and 75 % at 768 kHz.

## The correction is interpolation, not sample dropping

The correction stage does what a DAC's oversampling filter does.
It reconstructs the waveform between the input samples with a 128-tap Kaiser-windowed sinc filter and reads it off at instants that slide smoothly against the input grid.
No sample is dropped or repeated, so the output has no step in it.
The one exception is the single step after a start, above.

The arithmetic is double precision.
The result is requantised to 24 bits with TPDF dither.

It is deliberately not a general sample-rate converter: the trim is limited to ±1000 ppm, and it must not be used to convert between rates.

## Measured figures

Sine in, compared against the mathematically exact resampled sine, for trims from 0.5 to 500 ppm.
Error is in dB relative to the tone; the worst trim is shown.

| Sample rate | Worst, 100 Hz – 10 kHz | At 20 kHz |
|---|---|---|
| 44.1 kHz | −160 dB | −147 dB |
| 48 kHz | −161 dB | −149 dB |
| 96 kHz | −173 dB | −161 dB |
| 192 kHz | −173 dB | −175 dB |

- The complete 24-bit path measures −140.3 dBFS of noise.
  Quantising the input to 24 bits and dithering the output accounts for −140.2 dBFS on its own, so the filter adds nothing measurable.
- At a trim of exactly zero the filter is a pure delay, to within 3 × 10⁻¹⁶.
- A simulation of the servo, with ±125 µs of noise on every reading, holds the phase error near 1 µs RMS while the trim moves by about 2 ppm RMS.
  It brings a DAC that is 100 ppm off, or a start that is 3 ms off, to within one sample in about 40 s.

Reproduce all of this, on Linux or macOS, with:

```sh
cd receiver && make check
```

**What these figures are not.**
They come from the algorithms, not from a DAC.
How noisy the phase readings are on a real `snd_usb_audio` or I2S device, and so the real lock time and residual error, has not been measured.

## Several mono streams into one DAC

Both senders here put each speaker in its own mono stream.
A stereo (or larger) DAC plays several of them at once:

```sh
sudo ravenna-rx --iface eth0 --dac hw:CARD=DAC,DEV=0 \
    --group 239.69.1.10,239.69.1.11
```

The first address feeds the DAC's channel 1, the second channel 2, and so on.
Any pair works, not only left and right: one box can play both side surrounds, another a pair of heights.
Giving the same address twice plays one stream on both channels.
`--channels` is not needed; each group is one mono channel.

How the streams are joined:

- **By timestamp.**
  Equal RTP timestamps mean the same PTP instant, so samples are placed by timestamp and every frame sent to the DAC holds the same instant of each stream.
  After that the channels share one DAC clock and one correction, so they cannot drift apart.
- **A lost packet** is silence in that channel only, of exactly the missing length.
- **A stream that stops** is waited for once, for half the link offset (50 ms at most), and then plays as silence while the others carry on.
  When it returns it is back in place within a packet or two.
- **In DSD (`--dop`)** a missing channel gets DSD silence under the other channels' markers, so the DAC stays in DSD mode.

The streams must share one sample rate, one port and one PTP clock.
Linux limits a socket to 20 groups unless `net.ipv4.igmp_max_memberships` is raised.

## DSD

A 1-bit DSD stream cannot be interpolated directly.
On a DAC with its own crystal, keeping DSD in phase therefore takes three steps (`--dop` with the default `--sync resample`):

1. **Decode.** The bits are low-passed to a multi-bit signal at one eighth of the DSD rate (352.8 kHz for DSD64). The filter is flat to about 40 kHz and removes the recording's ultrasonic noise above about 100 kHz.
2. **Interpolate.** The same interpolator as PCM trims the rate.
3. **Re-modulate.** The result is upsampled by eight and turned back into 1-bit DSD by a 7th-order sigma-delta modulator.

What reaches the DAC is DSD at the DAC's own rate.
**It is not the original bitstream.**
Every bit is regenerated, and the modulator's noise is added to the recording's.
This is the same kind of processing HQPlayer and similar tools do, with a simpler modulator.

With `--dop --sync clock` the stream reaches the DAC bit for bit and the DAC's clock is steered instead (see "Steering the DAC clock").
With `--dop --sync none` it is also bit for bit, but nothing is corrected, so a free-running DAC will drift.
With `--one-dac` it is bit for bit too, and the drift is put right in silence; see the next section.

### A receiver that resamples changes its way for DSD

A receiver runs with `--sync resample` unless told otherwise, and resampled DoP is noise.
So when the stream turns to DSD it changes its way by itself, in the pause that the sender makes there, and changes back when the stream turns to PCM:

1. **What the DAC takes is decided first.**
   A DAC with a DSD format gets DSD in it.
   One that is said or known to take DoP gets DoP.
   Said: `--dsd dop`, or **DSD as DoP** under the receiver on a sender's page, which the receiver keeps; `--dsd native` and "no" there say that it does not.
   Known: the receiver has a list of USB DACs, by their vendor and product ids (`receiver/src/dop_dacs.c`), and goes by it when nothing was said.
   Nothing can find out of a DAC whether it takes DoP, and one that does not plays it as noise, so each row of the list says what it rests on: "tried", with this receiver, or "kernel", which is that Linux gives the DAC a DSD format of its own, from which DoP is inferred and not known.
   Ids of makers of chips, which are on boxes of many makers, are not in it as a whole.
   On Linux such a DAC has its own DSD format, which goes first, so the list is mostly for a Mac.
   A DAC that is on the list as inferred gets DoP only while the system leaves the level of its samples alone, which is asked each time DSD begins: a volume below full on the way makes noise of DoP, and the receiver is then silent, says why, and plays once the volume is at full.
   A DAC that was tried gets it as it was tried.
   Any other stays silent, since DoP into a DAC that does not know it is noise; the receiver says why in its log and in what it announces, and a sender's page shows it under the receiver.
2. **Alone with its sender's card, it plays the bits as they are**, at the DAC's own speed, with the drift put right in silence: what `--one-dac` does, for as long as the DSD lasts.
3. **With another receiver of the card, it makes the DSD anew** to keep step with it: what `--dop` does, described above, and not the bits of the recording.
   That takes far more of the processor than anything else here; see "Processor load".

It is alone unless something says otherwise: the sender, in its replies to a receiver that asks it for a copy, or another receiver that is heard announcing the same card.
A receiver with no room (only `--group`) cannot know, and makes the DSD anew.
One that has just started is silent for up to five seconds of DSD until it knows.
If a second receiver comes while it plays bit for bit, it changes at the next silence of two seconds; until then the two drift apart as two `--one-dac` receivers do.
When the second one goes, it plays bit for bit again from the next silence of half a second: three seconds after its sender stops telling it of another, and ten after the other's last announcement.
A sender knows for up to three seconds of a receiver that stopped asking without a word, as one does that is killed or starts itself again, and would tell the one that starts in its place of it; so a receiver believes "another" from its sender only once that has been said for three and a half seconds, and is silent that long at the start of DSD at most.

`--one-dac`, `--dop` and `--sync clock` or `none` are as they were: this is only for the receiver that resamples.

### The sender says what the stream is

A receiver does not have to tell DSD from PCM by the samples: the sender says it.
To a receiver that asks it for a copy it says it in its replies, with the rate; to those that listen to its streams, in a line to everyone on the network a few times a second and at once when it changes (`aoimmersive-format-1`, described in `receiver/src/discover.h`).
It says the kind (PCM, DSD as DoP, or DSD as it is), the rate, a number that goes up at every change, and the timestamp of the first packet of the format.
The timestamp is said and not yet used by a receiver.
The line goes out as a broadcast and to a multicast group, as what receivers say of themselves does.

A receiver goes by that, opens its DAC for what is said, and says so in its log ("the sender says that the stream is DSD").
Samples that are not what the sender says, which are of the moments around a change, are left out: silence in their place, frame for frame, and not DSD played as PCM.
What the sender said of another rate is of before a change and does not count.
Nor does anything that was said while a receiver that listens finds the rate of a stream anew, as after a jump of its timestamps: that is of the rate before, so the samples tell until the DAC is opened, and what is said of the new rate counts from there.

A sender says only what it knows.
A DSD file is DSD, and what a program plays is watched for DoP.
A file of PCM at a rate that DoP has (176.4 kHz and its multiples, 192 kHz and its) may hold DoP, which nobody looked for: of that its replies say nothing, and its line says that it does not know (`"kind":"unknown"`).
That takes back at once what it said before; a line that merely stopped would be believed for two seconds more, and after DSD at the same rate the beginning of such a file was lost to that.
Where nothing is said or known, and with another maker's sender, a receiver looks at the samples as before, and its log says "the sender does not say what the stream is; the samples tell".
At a rate that DoP does not have the stream is never taken for DSD.

A sender says its line only while its packets go out, or are about to, and for a second after the last, which is longer than its pause before another format.
For one second more it says that it does not know, and then nothing: one that has stopped does not go on speaking of what it last played.
A room may be at a second sender, so a receiver that listens keeps only the line of the sender whose streams it listens to, by the group that the line names, and of its room.
Like a message that sets a receiver, a line counts only from a network that the receiver is on, since a receiver is silent for what the line says the stream is not.
Anyone on that network can send one, as anyone there can send to the streams' groups.

Checked on Linux, on one machine with pretend DACs: a receiver in a room plays DSD bit for bit while lines with its card's name and other groups say PCM (`sender/test/format_test.sh`), and a sender's line says that it does not know a second after its last packet and stops after two (`find-card-test`, in the sender's `make check`).
Not tried: a line from beyond the receiver's networks, which needs a second network, and any of this on macOS.

### Leaving DSD

A DAC that plays DoP knows DSD by the markers in the samples, and how it gets out of DSD when they stop is up to the DAC.
One that was tried, an iFi GO link 2 Max on a Mac, does not let go when it is stopped in DoP, nor when it is given digital zero: opened again for PCM at another rate it hissed for some seconds, whatever it was given then, zeros too.
What takes it out of DSD is PCM that is not digital zero, at the rate it has, straight behind DSD.
With digital zero between the two it hissed all the same.

So the receiver does two things for a DAC that it gives DoP.

While nothing comes to play, as in the sender's pause before another format, it does not let the DAC run dry: whenever less than 10 ms is queued, or less than a quarter of the link offset where that is shorter, though not less than 1.5 ms up to half the offset, it puts in as much of the silence of DSD, with the markers carrying on.
What it puts in counts as the stream's: if the same stream goes on, as much of it is left out, and the time holds.
So that much of the queue does not cover packets that come late, for a DAC that is given DoP: 1.5 of the 5 ms of a receiver that listens to the streams, 10 of the 100 of one that asks its sender.
After 3 seconds of that it takes the stream as ended.

Before the DAC is closed, and when the stream has ended, it plays 2.5 seconds of quiet PCM behind what is queued: samples of −1, 0 and +1 of 24 bits, three in four of them 0, which is what the resampler's rounding makes of silence, 144 dB below full scale.
It does so before it opens the DAC at another rate or for PCM, before it goes to another sender, and when it stops.
Not where it opens the DAC again for DSD at the same rate, as when another receiver of the card has come or gone and it changes between the bits as they are and DSD made anew: there the DAC is to stay in DSD, and is closed and opened as before.
Only a receiver that must first wait to know whether it is alone, and is silent in PCM meanwhile, plays the 2.5 seconds then too.
A DAC that has run dry all the same is first given a quarter of a second of the silence of DSD again, and the 2.5 seconds behind that.
The log says which it was.
A DAC with a DSD format of its own is not given DoP, and is closed as before.

Where a stream starts anew within DSD, as after a jump of its timestamps or a DAC that did run dry, the queue is emptied and started again in time.
On macOS the output fills an empty or stopped queue with the silence of DSD while the last frames the DAC got were DoP, so the DAC gets that meanwhile.
On Linux it gets nothing meanwhile, which is not covered.

The sender leaves as much more time after DSD.
The next program begins 5 seconds after DSD has ended, where it is 2.5 seconds after PCM, so that nothing of it is lost while the DAC is brought out of DSD.
With a sender that does not, an older one or another maker's, the beginning of what follows DSD is lost for those 2.5 seconds.
It waits after DSD whatever DACs its receivers have, which is 2.5 seconds of silence more than a room needs whose DACs all have a DSD format.

All of this was found by ear on that one DAC, 2026-12-23.

First with a program that played to it alone, without sender or receiver: five seconds of DoP silence at 176.4 kHz, then what the table says, then the device stopped, set to 48 kHz and given digital zero.

| Before the device was stopped | Heard at 48 kHz |
|---|---|
| nothing | hiss, 4 times of 4 |
| digital zero for 0.5 s, and for 2 s | hiss |
| −1, 0 and +1 for 0.5 s, and for 1 s | hiss |
| −1, 0 and +1 for 2 s, and for 7 s | no hiss, once each |
| no DoP before it at all: PCM at 176.4 kHz, then 48 kHz | no hiss |

In most of those rounds the device took about 3 seconds for its change of rate, since a stopped receiver still held it; in the round with 7 seconds and in the last one it took about 1.2, as it does in the receiver.

Then, still with that program, as in real playing, four times: quiet PCM at 48 kHz, the device stopped and set to 176.4 kHz, DoP silence for 0.76 seconds, which is what the sender's two seconds leave once the DAC has changed its rate, six seconds of a DSD64 file from its start, the 2.5 seconds straight behind the music, the device stopped and set to 48 kHz, quiet noise, a chord.
No hiss in any of the four, neither where the DSD began nor where the PCM after it began; each change of rate took 1.12 to 1.14 seconds.
So the DAC needs no more DSD silence before the music than it gets.
With the program the 2.5 seconds were followed by clean PCM 9 times of 9, behind music and behind DoP silence.

Then in real playing, music from the player through a receiver on that Mac, with PCM clicked while DSD played:

| Between the last DSD and the 2.5 seconds | Heard |
|---|---|
| digital zero for 0.2 to 0.3 s: the queue had run dry in the sender's pause | hiss, 3 changes of 3 |
| the silence of DSD | no hiss: the first 2 changes, and none in the listening after, from a Linux and from a Mac sender |

Not explained: in an early run of five rounds with the program one hiss was heard in one of the two rounds with the least DoP silence before the music, 0.2 and 0.76 seconds, and both were clean when played again; and in real playing one short hiss was heard once where DSD began.

That is one DAC, one listener and one evening: 2.5 seconds is what was clean, not what is known to be the least, and nobody knows yet how other DACs behave.
The receiver that was heard was a trial that did both things in the Mac's output code.
The receiver as it is here, which does them one level above for Linux as well, has not been heard yet, and neither has the fill of the Mac's output as it is here, which is tested without a device (`make check`, dac-idle-test).
What it gives a DAC was checked on Linux against a pretend one: the silence of DSD follows the music through the sender's pause, also with 5 ms queued, the 2.5 seconds follow the last frame of DoP without a gap, none of them carries a marker, and the program after the DSD is whole.
So is a PCM file at 176.4 kHz and one at 192 kHz behind DSD64, to a receiver that listens to the streams: three seconds of three, in one opening of the DAC (`format_test.sh`).
And a receiver whose second in the room goes during DSD is taken out of DSD once, where the DSD ends, and not where it changes over (`auto_dsd_test.sh`).
Not tried: late packets against the smaller part of the queue that is now given up, which needs a network that delays them.

### DSD in the packets

A sender has DSD in its packets as DoP, or as it is ("native"): frames counted at 352.8 kHz with 1 to 32 bytes of each channel, under a payload type of its own; see "DSD" in [`linux-sender.md`](linux-sender.md).
The receiver takes both.
A packet of native DSD is made DoP where it arrives, with the same bits, and from there on everything on this page applies as it does to DoP: `--one-dac` gives the DAC its own DSD format or, with `--dsd dop`, DoP; `--dop` regenerates or passes it on.

- **Which packets are native DSD** is said by their payload type: 99, or `--dsd-payload-type`.
  With `--from` the sender says how many bytes a frame has.
  Without it two packets in a row do: the bytes of the first for each channel, divided by the frames to the second.
- **Asking for it.**
  A receiver says in what it announces of itself, and with `--from` in its requests, that it takes native DSD, and a sender with `--dsd-wire auto` goes by that.
  `--dsd-wire dop` has it say that it takes DoP only.
- **`--payload-type N`** has it take only packets of that type and of the one for DSD.
  Without it every other type is taken for L24, as before, since senders differ in the number they use.
- **With one byte in a frame** (DSD64) a timestamp of the stream is twice that of the DoP, so its 32 bits leave one bit of the DoP's open.
  The receiver settles it by the time of day, to within 1.7 hours, and counts on from there.

### One DAC, bit for bit (`--one-dac`)

A single DAC, stereo or multichannel, has nobody to be in phase with.
It can run at the speed of its own crystal, and no sample has to be changed:

```sh
sudo ravenna-rx --iface eth0 --dac plughw:CARD=Audio,DEV=0 --group 239.69.1.10,239.69.1.11 --one-dac
```

- **Buffer:** sound is played 500 ms after its timestamp (`--link-offset-ms`, at most 1000).
  A DAC that is 10 ppm fast or slow uses up 36 ms of that in an hour.
  USB DACs' drivers have room for 1 MB, which is less than that from DSD256 and 352.8 kHz on; the delay is then half of what there is, for example 93 ms at DSD512.
  Should it ever come to 70 % of the buffer, playout restarts, which is heard.
- **Drift** is put right in silence: zeros, PCM below −114 dB, DSD silence, or no packets at all, for 50 ms or more.
  If the DAC is then more than 1 ms off, that much silence is left out or put in.
  The log says so each time.
- **PCM and DSD** are told apart by the DoP markers, also when one follows the other at the same rate.
  DSD that comes as it is in the packets has been made DoP by then; see "DSD in the packets".
- **DSD** goes to the DAC in a DSD format of its own (`DSD_U32`, `DSD_U16` or `DSD_U8`), so it cannot be mistaken for PCM.
  `plughw:` is taken as `hw:` for this, because ALSA's plugins do not know DSD.
- **Rates:** whatever the DAC and the network take.
  The stream's DoP needs about 8.5 Mbit/s for two channels of DSD64, and twice that for each step up; DSD as it is in the packets needs two thirds of that.
  The limit in the code is DSD2048.

Several DACs, for example one for each speaker of a room, drift apart this way and need `--sync resample` or `--sync clock`.

Raspberry Pi sound HATs such as HiFiBerry's take PCM only.
For DSD, connect a USB DAC that the Linux kernel knows to have a DSD format; `cat /proc/asound/card*/stream0` lists it as `DSD_U32_BE` or similar while it is connected.

`make -C sender check-receiver` sends PCM, DSD64, DSD256 and DSD512 to a pretend DAC, with a clock 1000 ppm off for the first two.
On 2026-12-17 every bit arrived, and the drift was corrected only in the silences.
Since 2026-12-23 it also sends DSD64, DSD128, DSD256, DSD512 and DSD64 of the 48 kHz family as it is in the packets, in the streams and to a receiver with a copy of its own, and a room with a receiver that takes that and one that does not: every bit arrived there too.
Native DSD has not been played to a real DAC, nor been sent to or taken from another maker's equipment.

`sender/test/auto_dsd_test.sh` is for the receiver that resamples, with pretend DACs, PCM then DSD64 then PCM.
On 2026-12-23: alone with a sender it asks, alone in a room, and alone with a DAC that takes DoP, every bit of the DSD arrived and the PCM before and after was played; two receivers of a room, one of them 200 ppm fast, and one that asks beside one that listens, each made the DSD anew without the DAC running out; one with no room did the same; and a DAC without DSD stayed silent.
Not tested: a second receiver that comes while the first plays bit for bit, a real DAC, and macOS.
The same day an iFi USB DAC on a Celeron J3455 played DSD silence at DSD64, DSD128 and DSD256 in its own DSD format, with the receiver using 20 to 30 % of one core.
HQPlayer Embedded 6.1 has also played music to it as DSD256, and one listener heard nothing wrong.
DSD512 has only been tested with the pretend DAC.

### Measured figures, DSD64

Reference DSD is made from a sine, passed through all three steps, and analysed in the 0–20 kHz band.
Levels are relative to DSD full scale; SACD's reference level is −6 dB on this scale and its permitted peak is −3 dB.

| Case | Noise + distortion, 0–20 kHz |
|---|---|
| The modulator alone (what one pass of 7th-order modulation costs) | −121 dB |
| Full path, 1 kHz at −6 dB, trims of 0, +20, −200, +500 ppm | −117 dB |
| Full path, 10 kHz and 19 kHz at −6 dB | −118 dB |
| Full path, 1 kHz at −60 dB | −116 dB |
| Full path, 1 kHz and 19 kHz at −3 dB (SACD peak level) | −115 dB, −119 dB |
| Full path, 1 kHz at −2.5 dB | −114 dB |

- Tone level is preserved to within 0.01 dB, and timing to within a fraction of one DSD bit.
- The modulator overloads between −2.5 dB and −1.9 dB.
  That is above SACD's permitted peak, but a recording that exceeds the specification would distort.
- For scale: a good DSD64 recording's own audio-band noise is around −120 dB, so this path roughly doubles it.
  That is far below audibility, and it is also not nothing.

`make check` reproduces these as `dsd-bench`.
They are measured on DSD made by this project's own modulator, not on commercial recordings, and not through a DAC.

### Processor load

The DSD path is much heavier than PCM, because the modulator runs at 2.8 MHz.
One channel of DSD64 runs at 10 to 12 times real time on one core of an Apple M1 Max.

| Board | One channel of DSD64 | Comment |
|---|---|---|
| Raspberry Pi 5 | Roughly a quarter of one core (estimate) | Mono or stereo should fit; DSD128 is heavier in proportion; DSD256 will not fit on one core. |
| Raspberry Pi 4 | Roughly 60 % of one core (estimate) | Marginal. |
| i.MX 8M Plus | Slower than a Pi 4 | Not suitable; this board is the clock-steered tier and should run `--sync clock`, which does no re-modulation. |

The Pi figures are scaled from the Mac measurement by typical single-core speed ratios, not measured.
`build/dsd-bench` prints the real figure for whatever machine it runs on; run it on the target before relying on this.
The code is plain C with no vector optimisation, so there is room to improve.
PCM sync, by contrast, is negligible on any of these boards.

### Lost packets in DSD

With `--sync resample`, a lost packet is bridged in the decoded domain: the level just before the gap is held and decays toward silence, so the gap begins without a step.
With `--sync clock` or `--sync none`, lost audio is filled with DSD silence under correctly alternating DoP markers, so the DAC stays in DSD mode.

## Steering the DAC clock (`--sync clock`)

Where the DAC's master clock comes from a Skyworks Si5345 (or Si5344 / Si5342), the correction can go to the clock instead of the samples.
The measurement and the servo are the same; the servo's output, in parts per million, is written to the chip over I2C about ten times a second.
The audio then reaches the DAC bit for bit, PCM or DSD, and the processor load is negligible.

How it works, from the chip's reference manual (Rev. D, chapter 8, "DCO with Direct Register Writes"):

- Each output divider divides by a 44-bit numerator over a 32-bit denominator.
- Writing a new numerator and then the divider's update bit changes the output frequency, in the manual's words, "without any glitches", whether the chip is free-running or locked.
- `ravenna-rx` reads the divider at start, scales it so one numerator step is a few hundredths of a part per billion, and from then on writes `base / (1 + correction)`.
- On exit it puts the divider back as it found it.

Requirements:

- The divider must be configured as fractional.
  If it is in integer mode the receiver says so and stops; changing that is part of the chip's configuration.
- No kernel driver may own the chip.
  The receiver uses the plain I2C device interface and refuses to share.
- All of the DAC's clocks (system, bit and frame) must come from outputs on the steered divider.
  One way to wire it is in [`../hardware/tier2-imx8mp/`](../hardware/tier2-imx8mp/README.md), an earlier paper design that was not built.

**Status:** the arithmetic and the register traffic are tested against a simulated register map (`make check`, `si5345-test`).
It has never been run against a real chip, and the chip's jitter with a fractional, moving divider has not been measured.

### The i.MX 8M Plus's own audio clock (`--imx-pll`)

On an NXP i.MX 8M Plus board whose DAC takes its clock from the processor, no extra clock chip is needed: the processor's audio PLL can be steered instead.
Its fine divider can be changed while it runs, without a reset, in steps of 0.058 ppm (PLL 1, 48 kHz family) or 0.042 ppm (PLL 2, 44.1 kHz family).

```sh
sudo ravenna-rx --iface eth0 --dac <alsa-device> --group 239.69.1.1 --sync clock --imx-pll 1
```

- The kernel must have `/sys/kernel/debug/audio_pll_monitor`.
  NXP's and DEBIX's kernels have it; mainline has it in the development tree, but in no release up to 7.2.
- It needs root, because that is a debugging interface.
- The correction is limited to ±500 ppm, which keeps the divider in range.
- The PLL must run at the rate `--rate` needs; if it is the other PLL's rate the receiver says so and stops.
- Every DAC clock must come from that PLL.
  A DAC board with its own crystal cannot be steered this way.
- On exit the PLL goes back to its nominal rate, and at the start too, in case an earlier run was killed.

**Status:** tested against a simulated PLL that follows the source of both kernel versions (`make check`, `imxpll-test`).
It has never been run on an i.MX 8M Plus, and the jitter of its clock has not been measured.

## What was tried: correcting DSD without regenerating it

The DSD path above regenerates every bit, even when the trim is zero.
An alternative was tested and rejected: pass each original bit through, add a small multi-bit correction to it, and re-quantise the sum to one bit with a noise shaper.
With no correction that structure leaves the stream bit for bit unchanged, which is the attraction.

Result (`cd receiver && make build/dsd-passthru-bench && build/dsd-passthru-bench`), re-quantiser alone, no rate change, a −46 dB correction added to a −6 dB tone:

| Noise shaper | Outcome |
|---|---|
| Orders 2, 4, 6 at gentle settings | Stable, but the correction is never applied: no bit ever changes. |
| Order 3 | Correction applied; noise + distortion −72 dB at best. |
| Orders 5 and 7, gentlest setting | Correction applied; noise + distortion −48 to −53 dB. |
| Orders 3 to 7 at the settings a normal modulator uses | Unstable. |

Full re-modulation measures −117 dB, so this is 45 dB or more worse in every usable case, and the rate-change stage was not built.

Why it fails:

- A bit can only be flipped one way.
  When the shaper needs to raise the output and the original bit is already a one, nothing can be done and the error carries over.
  In the runs above this happened about as often as a successful flip.
- Seen from the noise shaper, the original bitstream is a full-scale wideband input.
  High-order 1-bit modulators are only stable for inputs well below full scale, which is why the working path low-passes the stream first.
- Small corrections fall into a dead zone: until the accumulated error exceeds a whole bit, no bit changes at all.

What this leaves:

- No filter can turn a 1-bit stream into a 1-bit stream on its own; anything but a pure delay gives multi-bit values, so a re-quantiser is unavoidable.
- The published work on processing in the sigma-delta domain keeps that re-quantiser and arranges it differently: bitstream adders (O'Leary and Maloberti, "Bit Stream Adder for Oversampling Coded Data", 1990), bitstream FIR filters (Kershaw, "Realization and Implementation of a Sigma-Delta Bitstream FIR Filter", 1995), and multi-bit processing at the DSD rate in workstations.
  Only the existence and outline of these was checked, from citations; the papers were not read.
- No published method for a parts-per-million rate trim in the 1-bit domain was found.
- The way to keep every original bit is to steer the DAC's clock instead (`--sync clock`).

## A lost packet (PCM)

A packet that does not arrive leaves a millisecond without sound.
Played as silence it has an edge at either end, which is heard as a click.
`ravenna-rx` carries the sound on through the gap instead (`src/conceal.c`).

- **How.**
  A linear predictor is fitted to the last 20 ms of each channel that is missing and run on, which continues whatever was sounding, tones best.
  When the stream is back, its first 0.7 ms is cross-faded with the prediction.
  At rates above 48 kHz the predictor works on every second, fourth or eighth sample and the ones between are interpolated.
- **How long.**
  In full for 2 ms, then fading, silent from 10 ms on; the stream then fades in when it is back.
  Only a short gap can be bridged honestly.
- **What it is not.**
  The sound in the gap is a guess, and what was lost stays lost; two copies of every stream (below) get it back.
  The log still counts it: "3.0 ms of audio missing since the last report, 3.0 ms of it bridged".
- **What it leaves alone.**
  Everything that arrived, but for that cross-fade after a gap.
  DSD as DoP is never touched; see "Lost packets in DSD".
- `--no-conceal` plays the gap as silence, as before.

Measured by `conceal-test`, one lost packet of 1 ms against what was really there:

| Sound | Error of the bridge |
|---|---|
| a 1 kHz tone | 85 dB under the tone |
| a chord of five tones with a little noise, 44.1 to 384 kHz | 25 to 32 dB under it |
| the same, 2 ms lost | 12 dB under it |
| noise | as large as the noise: it cannot be predicted, but there is no edge |

Not measured: music, and what a listener hears of it.

## Two copies of every stream (ST 2022-7)

A stream has nothing in it to repair a lost packet, and a lost packet is a gap: about a millisecond of silence, which in DSD is a click.
SMPTE ST 2022-7, "seamless protection switching", is the standard answer: the sender sends every packet twice, the copies take different ways, and the receiver plays whichever arrives.
A packet is then missed only if both copies are lost.

`ravenna-tx --redundant` makes the copies; see [`linux-sender.md`](linux-sender.md).
`ravenna-rx` needs no option for them:

```sh
ravenna-rx --iface eth0 --dac hw:0 --group 239.69.1.10,239.69.1.11
```

- **Finding the copies.**
  The standard only says that the copies have the same RTP header and payload; where they are sent, and how a receiver learns of them, it leaves to a description of the stream, which the Linux sender does not publish yet.
  So the receiver listens where this project's sender puts them, in the group whose second number is one higher (`239.70.1.10` for `239.69.1.10`), and takes what arrives there as a copy once it has seen it carry the SSRC of the stream itself.
  Another stream that happens to be at that address is left alone.
- **Copies elsewhere**, as another maker's sender may have them, are named with `--group2`, one for each of `--group`.
  They are then taken at once, so that a receiver can also start while the first way is down.
- **A second network.**
  `--iface2 IF` listens for the streams and their copies on a second interface as well.
  Copies that come in on `--iface` need no second interface.
- **How far apart.**
  The newest audio is kept back for a moment, so that a copy that takes longer can still fill a gap: 10 ms, which is class A of the standard, or a quarter of the link offset if that is less.
  At the default link offset of 5 ms that is 1.25 ms, enough for two ways through one building.
  `--skew-ms N` asks for more, up to half the link offset: `--link-offset-ms 100 --skew-ms 50` is class B.
  Nothing is played later for it; the audio only waits less long in the DAC's buffer.
- **What the log says.**
  When copies first arrive; every 10 s how many packets each way lost, if any did; when one way stops and when it is back; and at the end the counts of both.
- **`--single`** does not look for copies.

What is not there:

- **The clock is not doubled.**
  The receiver's time comes from PTP on one network.
  If that network fails, the audio goes on from the other, and the DAC drifts from the other receivers until PTP is back.
- **`--from`** has no copies: a receiver on Wi-Fi gets one stream.
- **Announcements.**
  A receiver of another maker learns of copies from the stream's description (SDP), and will not find these without being told their addresses.

### Measured

2026-12-18, Xeon W-2245, Ubuntu 24.04, sender and receiver on one machine, 6 s of two mono streams at 48 kHz, every sample compared:

| Case | Result |
|---|---|
| One way loses 1 % of a stream, the other 3 % of both, never the same packet | nothing missing; 60 and 360 packets counted as lost |
| The same, the receiver run with `--single` | 2880 samples missing, the 1 % |
| Copies 8 ms later | nothing missing |
| Copies 30 ms later | 2880 samples missing; none with `--skew-ms 40` |
| A stream stops for 2 s, its copy does not | nothing missing |
| Another stream at the copies' address | not played |
| Only the copies arrive, at `--group2` | nothing missing |

`make -C receiver check-stream` repeats this.
Two interfaces and two real networks have not been tried, and neither has a DSD stream with copies; the copies are merged before anything looks at what the samples are.

## When the hardware falls short

Less than ideal hardware should cost delay and some precision, not dropouts.
The receiver uses the best time it can get, and every ten seconds says which, and how late the packets are:

```
ravenna-rx: clock: sender (within 1.1 ms); packets arrive 1.1 to 58.8 ms after their timestamps, of 100.0 ms allowed
```

| What the box has | Time from | In phase within | Link offset |
|---|---|---|---|
| Wire, network port with PTP timestamps | `ptp4l` and `phc2sys` | microseconds expected; not yet measured here | 5 ms |
| Wire, no PTP timestamps | `ptp4l -S` and `phc2sys` | tens of microseconds expected; not yet measured here | 5–20 ms |
| Wire, no PTP at all | the stream's own packets | under 0.1 ms measured | 5–20 ms |
| Wi-Fi | asked from the sender (`--from`) | about 1 ms at worst; see below | 100 ms |

**All receivers that play together need the same `--link-offset-ms`.**
One box on Wi-Fi therefore puts 100 ms of delay on the whole room, which does not matter for music but does for film and for playing live.
Channels on one box are always exactly in step with each other.
A millisecond is how much later sound arrives from a speaker 34 cm further away, so keep speakers that form a stereo image (the fronts) on a wire.

### Wi-Fi

Access points send multicast at a low rate, without repeating what was lost.
Measured on one ordinary network, 79 % of the audio packets were lost that way, and the rest came seconds late.
Packets addressed to one box are repeated until they arrive: none of 360,000 were lost, though some came 70 ms late.
PTP is multicast too, and suffers the same.

So a box on Wi-Fi asks the sender for its own copy:

```sh
ravenna-tx --iface eth0 --unicast ALBUM                         # on the sender
ravenna-rx --from sender.local --dac hw:CARD=DAC,DEV=0 \
    --speakers L,R                                              # on the Wi-Fi box
```

`--speakers` takes the names that `ravenna-tx` prints; without it all speakers are played.
If the sender has several sound cards, `--card office` picks one by its name.
The receiver asks the sender for the rest, and if the cards change it stops, so that its service starts it again and finds them anew.
`--group 239.69.1.10,239.69.1.11` can name the channels instead; nothing is received by multicast.
The sender goes on sending multicast to everybody else.
Eight times a second the receiver asks again, and each answer brings the sender's PTP time, as in NTP.
Waiting for a turn on the air makes some answers slow, so each is trusted according to how quick it was.
What cannot be seen is a delay that is always longer one way than the other; the log's "within" is the most that could come to, half of the quickest round trip.

DSD and the higher PCM rates need a good 5 GHz connection: two channels take about 10 Mbit/s as DSD64, 20 at 384 kHz, 36 as DSD256 and 71 as DSD512.

`--from` works over a wire as well, for a box without PTP or a switch that mishandles multicast.
It needs this project's `ravenna-tx`; other makers' senders do not know it.
Anyone on the network can ask, up to 16 receivers.

### A room by its name

A receiver can be told which room it is in and which of its speakers it plays, and nothing else:

```sh
ravenna-rx --room office --dac hw:CARD=DAC,DEV=0 --speakers L,R                 # on Wi-Fi
ravenna-rx --iface eth0 --room office --dac hw:CARD=DAC,DEV=0 --speakers L,R    # wired, with PTP
```

A room is a sound card of a sender, made there with `install-tx.sh --card office`; `--card` is another spelling of `--room`.
The receiver asks everyone on its network who has a room of that name, and every `ravenna-tx --unicast` that hears the question answers with its card: the name, the speakers and the address of each one's stream.
The answer also says where the sender is, so neither its address, which can change, nor a name for it is needed.

- Without `--iface`, from there on it is `--from` with the address found.
  If the sender falls silent for ten seconds the receiver asks everyone again, and if the room answers from another address it stops, so that its service starts it again there.
- With `--iface`, it listens for the streams of those speakers by multicast, on PTP time, as with `--group`; the question only spares giving their addresses.
  It asks once, at its start.
- While no sender has the room, the receiver goes on asking, and says to the network that it waits for it; see below.
  The web player can then make the room.

- The question is sent four times a second until it is answered, as a broadcast and to the multicast group 239.69.0.1, at UDP port 5100, on every interface; a network that drops one of the two usually passes the other.
- It does not cross routers. A sender on another network needs `--from` with its name or address.
- A sender answers only those on the network of its `--iface`.
- A room is its receivers', and more than one sender may have it: the player of a Linux machine and a Mac, say.
  Its receivers are with the sender that plays to it.
  A sender that has had nothing but silence to send for 5 s says so to those who ask, and a receiver that asked the network for its room then goes to another sender of the room as soon as one has something to play; it looks every second, and the change is a new start, of a second or two.
  A sender that plays keeps its receivers: a second one that starts meanwhile is not heard until the first has been silent for those 5 s.
  At its start a receiver waits 1.5 s for a sender of its room that plays before it takes one that does not.
  It also goes to another sender of the room when its own no longer answers.
- Every look asks from the same UDP port, for as long as the receiver runs.
  Until 2027-01-01 each look had a port of its own, and a port is a new flow, at every machine that hears the question, for whatever keeps count of flows there.
  On a Mac with a network content filter (Little Snitch, on the Mac measured) that stopped the music of a sender on it.
  Three receivers on the network, each looking every 1.6 s, made 15.6 new flows a second on that Mac, 92 % of all that began there.
  About every eleven seconds the filter was told of the idle ones being closed, one every 10 ms or so, and for the three quarters of a second that took, a send from that Mac through the filter took 7 to 20 ms where it takes microseconds.
  The sender fell up to half a second behind each time and began again, the packets of a PTP grandmaster on the same Mac were as late, and the receiver's DAC ran out of audio.
  Measured with timers around the sender's sends beside the filter's own log, three slow moments of three at a burst of closings.
  With that Mac's own receiver on this build, and the two others of the network still asking from a new port at every look, a test sender on it had 0 of 42,000 packets late in 42 s, where a fifth had been late by up to half a second, and the grandmaster's packets came within 5 ms, where they had taken up to 267 ms; 8.1 flows a second still began on the Mac.
  So it was the sockets of the receiver on the Mac itself, opened and closed at every look, and not the questions of the others arriving there.
  Music through the room had not been played again when this was written.
  A receiver older than this opens a socket at every look; on a machine without such a filter no harm of it has been seen.
- With `--iface` it is the same: the receiver listens for the streams of the sender it found, goes on asking the network who plays to its room, and goes to another sender of it by the same rule, or when its own has not answered for 3 s.
- A sender on Wi-Fi can have the room of a receiver with `--iface` too, although its streams do not get there: multicast seldom passes an access point.
  When the receiver's sender has had something to play for 3 s and not one packet has come, the receiver starts itself again as it would be without `--iface`, asks that sender for a copy of the streams and plays by the sender's clock, without PTP.
  It says so: "its streams do not get here by multicast; asking it for them instead".
  It stays that way while it is with that sender, and going to another one it starts as it was installed, listening first.
  So the first three seconds or so are not heard when such a sender begins to play to a receiver that was listening.
- A sender older than this says nothing of whether it plays and is taken to play always, so receivers do not leave it; a receiver older than this stays where it first found the room.
- A room's name has letters and digits only and begins with a letter, 15 at most, as `install-tx.sh` makes its sound card of it; the web player makes rooms with small letters and digits only.
  Capitals and small letters are taken as the same when it is looked for.
- A sender of files has no card; `ravenna-tx --card NAME` gives it a room's name to be found by.
- A firewall on the sender has to let UDP port 5100 in, besides the ports from 5104 that `--from` needs.

### Seeing the receivers

Every receiver, by multicast or not, says every two seconds what it is and how it is doing, to the same port and by the same two ways: its machine's name, its DAC, the room and speakers it plays or the addresses of its streams, whether packets arrive, the rate, its clock, and how much audio was missing since it started.
With that it says how it is doing: how often its DAC ran out of audio and how often it began again on the timeline, how much of the missing audio it bridged, the latest that a packet came after its timestamp in the last ten to twenty seconds, and, once it has measured them, how far its DAC is from where it should be, by how much that varied over ten seconds, the correction for the DAC's crystal, and whether it is in step.
A sender's page shows these, see "Setting receivers up from the page" in [player.md](player.md).
One whose room no sender has says so as well, from the moment it starts.
Nothing is sent in answer, and nothing listens unless asked to:

```sh
receiver/build/ravenna-endpoints        # a line each time one is heard
```

The web player shows the same under **Rooms**, sorted by room, with the speakers of each layout that no receiver plays, and the rooms that receivers wait for; see [`player.md`](player.md).
What a receiver plays is decided by its own options; the sender finds the rooms out from the receivers.
The names of the machine and its DAC are thereby told to the whole network.

### When the clock goes away

Playout does not stop for want of a clock.

- **PTP stops, or the system's clock is set** (`--clock auto`, the default without `--from`).
  The receiver cannot see whether anybody steers `CLOCK_TAI`, but it sees the stream: the soonest packets always arrive the same short time after their timestamps.
  If that moves by more than 1 ms, it takes the time from the stream's packets instead, and goes back once the two agree again.
  This also means that an ordinary NTP clock that happens to be within a few milliseconds is accepted at first, so the log says "the system's" and not "PTP".
- **The network holds PTP's packets**, as a busy link does for as long as it is busy.
  `ptp4l` then steers the clock after packets that came milliseconds late: by more in a second than a crystal moves in a day.
  The receiver knows how `CLOCK_TAI` ran by its own crystal while PTP was good, and when `CLOCK_TAI` leaves that course by more than 0.5 ms, or the stream and `CLOCK_TAI` part, it holds the course and lets the crystal carry it on.
  It does not turn to the stream's packets then: the same network is holding those.
  It believes `CLOCK_TAI` again once that runs steadily for five seconds and the stream agrees with it, which is also what happens when the master's time is set and the sender's with it.
  If `CLOCK_TAI` settles and the stream stays against it, or runs evenly for a minute while the stream is against the held time, nothing keeps it on PTP time any more and the stream's packets are followed as above.
  The log says "PTP as it was N s ago, kept by this machine's crystal", and on the return how long that was and how far the held time was from PTP at the end, which is what the crystal made of it.
  While PTP is good `CLOCK_TAI` is used as it is, so a network that keeps PTP well loses nothing by this.
- **The sender no longer answers.**
  Time runs on at the rate learned so far.
- **The sender restarts.**
  The receiver keeps asking, looks the name up again, and joins in.
  If the sample rate has changed it goes on at the new one, unless `--rate` was given: then it stops with exit code 3.

After a dropout the receiver skips ahead to the first audio that can still start on time.

### Measured

2026-12-16, `ravenna-tx` on an Ubuntu 24.04 machine, 48 kHz, two channels.
The receivers played into a pretend DAC with a crystal 10 to 40 ppm off.

| Receiver | Result |
|---|---|
| Wired server, `--from`, against a second receiver there timing by packet arrival | 56 µs apart on average, varying by 7 µs RMS, 71 µs at worst, over 80 s |
| Two receivers on that server, both by packet arrival | 6 µs apart on average, 14 µs at worst |
| In a container on a laptop, over Wi-Fi (802.11ax, 5 GHz), `--from`, about three minutes | nothing lost; packets 1 to 74 ms after their timestamps, of 100 ms allowed |

On Wi-Fi the phase against a wired box has not been measured, because that needs both DACs on one recorder.
A simulation with the delays measured on that network gives 0.02 ms at worst after the first minute, plus the invisible part above, about 1 ms at most.
It has been tried on one network with a good signal; a busy channel or a weak signal will need a larger `--link-offset-ms`, and the log says so when audio goes missing.

## Build

On the receiver box (Debian, Raspberry Pi OS):

```sh
sudo apt install build-essential libasound2-dev linuxptp
cd receiver
make check      # tests; no hardware needed
make check-stream   # the whole receiver against real streams; no sound card needed
sudo make -C ../sender check-phase  # receivers on different clocks against each other; needs libflac-dev
make            # build/ravenna-rx
sudo make install
```

## On a Mac

`ravenna-rx` also builds on macOS, with CoreAudio in place of ALSA: `cd receiver && make`.
It is for trying the receiver on the machine it is written on, and for listening at a desk.
A speaker's receiver is still a Linux box, because only there is there a clock on PTP time.

```sh
receiver/build/ravenna-rx --from sender.local --dac default
receiver/build/ravenna-rx --iface en0 --group 239.69.1.10,239.69.1.11 \
    --dac "BlackHole 2ch" --link-offset-ms 50
```

`--dac` is the name of an output device as Audio MIDI Setup shows it, its UID, or `default`.
A name that does not exist gets the list of those that do.
`--dac auto` is for a receiver that is set up from a sender's page: the device the system plays to, if it is hardware.
If it is not, a USB device is taken, or else another real one: the system of a Mac that is also a sender often plays to one of its rooms (see "Rooms as sound devices" in [`mac-sender.md`](mac-sender.md)), and a receiver that played there would send its room what it plays.
The receiver is then known by that device's name, as it is on Linux.

A room is found by its name there too, and the Mac's receivers are listed with the others; see "A room by its name" and "Seeing the receivers":

```sh
receiver/build/ravenna-rx --room office --dac default --speakers L,R
receiver/build/ravenna-endpoints        # the receivers on this network
```

To keep it running, as `install-rx.sh` does on Linux (see "Run at every boot"):

```sh
mac/install-rx.sh --room desk --dac "GO link 2 Max" --speakers L,R
mac/install-rx.sh             # a new build, with the options as they are
mac/install-rx.sh --remove
```

It is run without `sudo` and makes a launch agent of the user who is logged in, `com.aoimmersive.ravenna-rx`: the receiver starts at login, and starts again when it has stopped, whatever stopped it, at most once in five seconds.
A receiver that was started by hand ends for good when its DAC cannot be started, which happens when a Mac wakes before its USB DAC is ready, and a sender's page cannot start a receiver that is not running.
The script adds `--settings`, so what a page sets is kept, in `~/Library/Application Support/AOImmersive/rx-settings`; the log is `~/Library/Logs/AOImmersive/ravenna-rx.log`, begun anew at each installation.
It refuses while another `ravenna-rx` runs, which would hold the same DAC.

**Status:** installed on one MacBook Pro (macOS 27.2), 2026-12-23, in place of a receiver that had been started by hand: it took the buffer that a page had set from the settings file, and played to a USB DAC; stopped with `kill`, it was running again within nine seconds and played on.
Its first start after the installation found no sender, because Little Snitch held back the packets of a program at a place it had not seen (see below); started once more, `launchctl kickstart -k gui/$(id -u)/com.aoimmersive.ravenna-rx`, it found its room.
Not tested: a login, the start after the Mac wakes, `--remove`, a Mac without Little Snitch, and what macOS asks about the local network of a program that is started this way.

What is different there:

- **No PTP.**
  macOS keeps no clock on PTP time, so the time comes from the sender (`--from`) or from the arrival of the packets, and `--clock ptp` is refused.
  How well that keeps it in phase with other receivers is in "When the hardware falls short".
- **The device is shared with the rest of the system.**
  CoreAudio takes 32-bit float, which holds the stream's 24 bits exactly, but the system's volume applies and the sounds of other programs are mixed in.
  The device is set to the stream's sample rate and left there.
- **The device may have more channels than the stream**; the rest are silent.
  With fewer it is refused.
- **CoreAudio asks for audio some milliseconds before it is heard**, so a link offset below 25 ms is not worth trying.
  The start makes up for that: what should already have been heard when CoreAudio first asks is left out of the queue.
- **No DSD format.**
  DoP is PCM as far as CoreAudio knows, so a Mac's receiver plays DSD only as DoP: with `--dsd dop`, with **DSD as DoP** set to yes for it on a sender's page, or without either for a USB DAC that is on the receiver's list of those taken to play DoP (`receiver/src/dop_dacs.c`; see "A receiver that resamples changes its way for DSD").
  The DAC's ids are read from what CoreAudio says of its model, which was seen on one USB DAC.
  Without that it is silent while the music is DSD and says why, on the page too; see "A receiver that resamples changes its way for DSD".
- **The volume and DoP on a Mac.**
  As far as is known here, macOS does not scale the samples of a USB DAC itself: a DAC that shows it no volume control gets them as they are, and the volume of one that does is carried out in the DAC.
  Whether such a DAC still knows DoP below full volume is its own affair.
  The GO link 2 Max does: with DSD playing, the Mac's volume changes the loudness and it stays music.
  A maker's own driver, or a virtual device, may do otherwise.
  So a DAC that the receiver takes to play DoP only because Linux knows it to play DSD (see the list, above) is given DoP only while it has no volume control, or has it at full and is not muted; else the receiver is silent and says so, and plays when the volume is at full or **DSD as DoP** says yes.
  A DAC that was tried, or that was said to take DoP, gets it at any volume.
- **Other programs break DoP.**
  CoreAudio adds what every program plays into a device, and the receiver does not take the DAC for itself, so a sound of the system or of another program during DSD is a burst of noise.
  A DAC that plays DSD for the receiver should not be the Mac's output for anything else.
- **Played on a Mac:** on 2026-12-23 a DSD64 file (DSF) from the Mac's page went to an iFi GO link 2 Max through the installed receiver, which was silent with the reason in its log until **DSD as DoP** was ticked on the page, and then played "bit for bit at the DAC's own speed".
  The DAC's light showed DSD (cyan, where PCM is green) and the listener heard the music, with the Mac's volume for the DAC at about 30 percent, so this DAC sets the level itself.
  Not tried: a DAC without a volume control of its own, one of the list's inferred rows, another program playing into the DAC meanwhile, DSD128 and above, and a second receiver in the room.
- **No `--sync clock`**, and `--rt-prio` asks for the highest priority an ordinary program gets instead of a fixed one.
- When several programs listen on one port, macOS hands each of them every group; `ravenna-rx` leaves out what it did not ask for.
- **A device that combines several outputs** (a Multi-Output Device of Audio MIDI Setup) plays only into those of its devices that are there.
  A DAC that has since been attached in another USB mode has another name and is not one of them: the receiver then plays, and says nothing is wrong, and the DAC stays silent.
  Tick the DAC again in Audio MIDI Setup, or give the DAC itself to `--dac`.
- **A firewall such as Little Snitch** has to let `ravenna-rx` send to the whole network at UDP port 5100, and a sender on the Mac take what is asked there.
  It also holds back the packets of a program it has not seen before: for the first seconds after each build nothing is found and nothing is said, without an error.
  Start the program again.

Verified on one MacBook Pro (M1 Max, macOS 27.2), 2026-12-18, with the sender of [`mac-sender.md`](mac-sender.md) and its test grandmaster, 20 ppm off the Mac's clock, on the same machine, playing into the BlackHole loopback device:

| What | Result |
|---|---|
| `--from`, 48 kHz stereo, 30 s | started in phase without a correcting step; after 20 s `sync err=+2.7 us, varying by 1.4 us, trim=+20.43 ppm locked` |
| Two mono groups, `--sync none`, 10 s recorded from the loopback | 480 000 of 480 000 frames equal to the file |
| The sender stopped and started again at 96 kHz | followed, and locked again |
| A 16-channel device for two channels | played |
| `--link-offset-ms` 5 and 10 | 25 and 3 to 6 underruns in 14 s; the sender's packets came up to 6 ms after their timestamps |

Then into a USB DAC with headphones (iFi GO link 2 Max, which reports 1.0 ms between CoreAudio and its output), with `--from`:

| What | Result |
|---|---|
| A 440 Hz tone, 45 s | heard; `sync err=+6.4 us, varying by 2.9 us, trim=+17.90 ppm locked` after 30 s |
| A 44.1 kHz file, 10 s | the DAC changed rate and played |
| A 7.1.4 track folded to stereo by the sender, all 7 min 43 s | heard by one listener, who found nothing wrong; nothing lost, no underruns, no restarts; after the first 20 s the ten-second reports were within 30 us at worst, varying by 11 us at most, and near 1 us at the end; no sample of the fold clipped at 4 dB of headroom |

Finding a room by its name, the same day, with a `ravenna-tx --unicast --card testroom` on the same Mac and a Linux sender with two rooms on another machine of the same network:

| What | Result |
|---|---|
| `--room testroom`, without `--iface` | found among the three rooms at once, and played with the sender's time, 10 s without a lost packet |
| `--room testroom --speakers R,L` | the two streams in that order |
| `--iface en0 --room testroom` | found, and its multicast streams played by their arrival |
| `ravenna-endpoints` | the Mac's receiver with its room, speakers, rate and clock, beside a Linux receiver on another machine |
| `find-card-test` of the sender, built for macOS | passes |
| A room that no sender has | the receiver went on asking, named the rooms there are, and said to the network that it waits |
| Two senders of one room on the Mac, taking turns with 20 s of a tone and 10 s of silence between, for three minutes | the receiver went to the one that played each time, a second or less after it began; nothing lost while it stayed |
| The sender it was with stopped | "does not answer", and it went to the other after 3 s |
| The same two senders and a receiver with `--iface en0`, for two minutes | it went to the one that played each time, and to the other when its own was stopped |

Then a room on another machine: `jonsmacbook`, made on an Ubuntu sender on the same network while the Mac's receiver waited for it, on Wi-Fi.
The receiver found it when it appeared and played it into the USB DAC, heard by one listener; packets came 0.6 to 57 ms after their timestamps, of the 100 ms allowed.
It was listened to for a few minutes only.
Into a combined device whose DAC entry was of the DAC's other USB mode it played without a sound, as described above.

On macOS a receiver said `"receiving":false` while packets arrived, because the two clocks it compared are not the same one there; they are now.
The web player of [`player.md`](player.md), which shows the rooms and makes them, was not run on a Mac: it plays into the sound cards of the Linux sender.

Not verified: whether the delay a driver reports is right, which takes a second DAC or a recording to tell; DoP; more than two channels; a run longer than eight minutes; a sender on another machine.
The first run with multicast groups stopped taking packets after two seconds without saying why.
That did not happen again in eleven further runs and is not explained.

## Clock setup

For the best result `ravenna-rx` reads PTP time from `CLOCK_TAI`.
Without it, see "When the hardware falls short".
Run `ptp4l` as a slave on the stream's interface and `phc2sys` to copy the NIC's clock to the system clock:

```sh
sudo ptp4l -i eth0 -s -m &
sudo phc2sys -s eth0 -c CLOCK_REALTIME -w -m &
```

`phc2sys -w` waits for `ptp4l`.
Stop any other program that sets the clock first, such as `systemd-timesyncd` or `chrony`.

`CLOCK_TAI` also depends on the kernel knowing that TAI is 37 s ahead of UTC.
`phc2sys` 3.1.1 does not set this (seen on Linux Mint 21), so check, and set it after every boot if it says 0:

```sh
receiver/set-tai-offset.py show
sudo receiver/set-tai-offset.py
```

With the wrong offset the receiver says that the system's clock is not on PTP time, and goes by the arrival of the packets.

If `ptp4l` reports `timed out while polling for tx timestamp`, it loses the clock for about 20 s each time; `--tx_timestamp_timeout 50` gives the network card more time to answer.
Over several ordinary switches expect PTP itself to jitter by tens of microseconds.
Switches that are boundary or transparent clocks avoid that.

On a board without hardware timestamping add `-S` to `ptp4l` and expect alignment in the tens of microseconds instead of within a sample.

If the clock is not on the sender's PTP time, `ravenna-rx` says so and takes the time from the stream's packets instead.
With `--clock ptp` it uses only `CLOCK_TAI`: it plays anyway without alignment, and restarts in phase once the clock becomes usable.

## Run

```sh
sudo ravenna-rx --iface eth0 --dac hw:CARD=DAC,DEV=0 \
    --group 239.69.1.12 --channels 1 \
    --link-offset-ms 5
```

| Option | Meaning |
|---|---|
| `--iface` | Interface the stream arrives on. |
| `--dac` | ALSA playback device; on macOS see "On a Mac". `auto` takes the only USB sound card, or else the first card that is not a screen's or a sender's; on a Mac, the device the system plays to if that is hardware, else a USB device, see "On a Mac". It must accept packed 24-bit (`S24_3LE`) at the stream's rate and channel count; [`../hardware/tier1-pi/asound.conf`](../hardware/tier1-pi/asound.conf) adapts a DAC that only takes stereo or 32-bit. |
| `--group` | The stream's multicast group, or several separated by commas (see "Several mono streams into one DAC"). The driver's group-per-channel table is in [`driver.md`](driver.md). |
| `--from` | `HOST[:PORT]`: ask the `ravenna-tx --unicast` there for an own copy of the groups, and for the time. Needs no `--iface`, and takes the rate from the sender. |
| `--room`, `--card` | The room to play: a sound card of the sender, by its name. Without `--from` it is looked for on this network; with `--iface` its streams are then listened for, without it the sender is asked for a copy. With `--from`: the card of that sender; without it and `--group`, what is sent at port 5104 is played. |
| `--speakers` | With `--from` or `--room`: the speakers on the DAC's channels, in order, such as `L,R`; `-` is a channel that stays silent, as in `L,R,-,-`. Default: all that are sent, or the first of them if the DAC has fewer channels. See "A room of several receivers". |
| `--clock` | `auto` (default): `CLOCK_TAI` while it agrees with the stream, else the stream's packets. `ptp`: only `CLOCK_TAI`. `sender`: the time asked from the sender, the default with `--from`. |
| `--port` | UDP port, default 5004. |
| `--channels` | Must match the stream. Default: 1. Leave it out with several groups. With `--room`, or `--from` without `--group`, it is instead how many channels the DAC has, for one that does not say: the speakers go on the first, the rest stay silent. |
| `--rate` | Play only this rate. Default: whatever the stream has, see "When the sample rate changes". With `--sync clock` the default is 48000, because the steered clock is set up for one rate. |
| `--link-offset-ms` | How long after its timestamp a sample is played. Default 5, or 100 with `--from`. Use the same value on every receiver that should be in phase, and make it larger than the worst network delay. 25 or more for a USB DAC. |
| `--sync` | `resample` (default) runs the loop described above and corrects the samples. `clock` runs the same loop but corrects the DAC's clock chip instead, leaving the samples untouched; it needs `--si5345` or `--imx-pll`. `none` corrects nothing. |
| `--settings FILE` | Lets a sender's page set the room, the speakers, a name, the link offset and whether it plays as `--one-dac`; they are kept in FILE and then go before the options. With `--dac` and nothing else the receiver waits to be given a room. See "A receiver that is set up from a sender's page". |
| `--one-dac` | For a DAC that has no other to stay in phase with; see "One DAC, bit for bit". Goes without `--sync` and `--dop`; the link offset is then 500 by default. |
| `--dsd` | With `--one-dac`: `native` (default) plays DSD in the DAC's own DSD format, and is silent if it has none. `dop` sends it as DoP; only for a DAC that is known to take it, others play noise. |
| `--si5345` | For `--sync clock`: `BUS,ADDR,N`, the I2C bus device, the 7-bit address and which of the chip's N dividers feeds the audio outputs. Example: `/dev/i2c-1,0x68,0`. |
| `--imx-pll` | For `--sync clock`: `1` or `2`, the i.MX 8M Plus audio PLL that the DAC's clocks come from. Needs root. |
| `--latency-us` | Length of the DAC's buffer (ALSA's, or on macOS the receiver's own). Default twice the link offset, and at least 10000. Must be at least the link offset. |
| `--dop` | The stream is DSD carried as DoP. The carrier rate is 176400 for DSD64, 352800 for DSD128, 705600 for DSD256 and so on. The DAC must accept DoP. |
| `--rt-prio` | Run with real-time priority (1–99). Off by default. |

Every ten seconds it reports the loop:

```
ravenna-rx: sync err=+0.4 us, varying by 47.7 us, trim=+4.98 ppm locked
```

`err` is the mean phase error of those ten seconds, and `varying by` the scatter of its 100 ms readings, most of it the DAC driver's.
`trim` is the correction at that moment; on average it is this DAC's crystal offset, as measured against PTP.
`locked` means that the readings of those ten seconds were within 100 µs RMS.
Expect `acquiring` for the first half minute after a start.

## Run at every boot

```sh
make -C receiver
sudo receiver/install-rx.sh eth0 --dac plughw:CARD=Audio,DEV=0 \
    --group 239.69.1.10,239.69.1.11 --link-offset-ms 25
```

This installs three services that start at boot and start again two seconds after they stop for any reason:

| Service | What it runs |
|---|---|
| `aoimmersive-ptp` | `ptp4l`, following the network's PTP time. |
| `aoimmersive-clock` | `set-tai-offset.py`, then `phc2sys`. |
| `ravenna-rx` | The receiver, with real-time priority but without root's rights. |

The settings are in `/etc/aoimmersive/ravenna-rx.conf`.
`journalctl -fu ravenna-rx` shows the receiver's log.
Run `install-rx.sh` without options after building a new version, and `install-rx.sh --remove` to undo everything.

It also raises the system's limit for incoming packets that wait to be read (`net.core.rmem_max`) from 208 kB to 8 MB.
Wi-Fi delivers in bursts, and with the usual limit some packets of DSD256 were lost on arrival.

Other services that set the clock are switched off, and `--remove` brings them back.
If another program uses the DAC, such as HQPlayer's `networkaudiod`, add `--instead-of networkaudiod` in front.

It needs a network card with a PTP hardware clock.

A box on Wi-Fi, or one without such a card, gets everything from the sender instead:

```sh
sudo receiver/install-rx.sh --from sender.local --dac plughw:CARD=Audio,DEV=0 \
    --one-dac
```

Only `ravenna-rx` is installed then, and the box keeps its usual clock service.
The sender must run with `--unicast`, for example `sudo sender/install-tx.sh eth0 --unicast`.
If it has several sound cards, name the one to play, for example `--card office`.

Over one real Wi-Fi link (802.11ac, one antenna, -65 dBm), stereo at PCM 96 kHz, DSD64 and DSD128 arrived bit for bit in tests of about 20 seconds.
DSD256 did not: 1 to 5 % was lost in short bursts before it reached the receiver.
At the rate of DSD128, 99 % of the packets came within 21 ms of the quickest and the slowest after 64 ms, measured for 50 seconds.
Half an hour later the same link had a bad minute: packets came up to 0.95 seconds late and most of DSD128 was lost, then it was bit for bit again.
So test a link for longer than that before relying on it.
`--one-dac` is for a box with the only DAC in its room; see "One DAC, bit for bit".

## A room's buffer, set from a sender's page

The link offset is each receiver's own setting, and the receivers of a room need the same one.
So that it need not be changed machine by machine, a receiver started with `--room` and `--settings FILE` takes it from the page of a sender (the **Buffer** control, see [player.md](player.md)).

- The receiver says its link offset, and that it can be set, in the line it announces itself with.
- The page answers to where that line came from: `aoimmersive-set-1 {"card":"ROOM","link_offset_ms":N}`, with N from 0.25 to 1000.
  The receiver takes it only for its own room and only from its own network.
- It writes the value to FILE (`link_offset_ms=N`), says so in its log, and starts again with it, which interrupts its sound for a moment.
  A receiver that is still waiting for its room or its sender starts again likewise.
  From then on the value in FILE goes before `--link-offset-ms` and before what `--one-dac` would choose, also after a restart; a `--latency-us` too small for it is raised.
  To go back to the command line, remove FILE.
- `install-rx.sh` gives the service such a file, `/var/lib/aoimmersive-rx/settings`.
  Without `--settings` a receiver cannot be set and says so.
- Receivers that were given different offsets on purpose, for mixed DACs or speaker distance, should run without `--settings`: the page gives every receiver of the room the same value.
- Anyone on the same network can send that message; it changes a delay and nothing else.
  A message with the value the receiver already has does nothing, and none is taken in the first 3 seconds after a start, so a receiver cannot be kept starting again faster than that.

Tested on a Linux PC with a receiver that played to no device: a value for another room was ignored; one for its room was written, the receiver started again with it and announced it; a new start with another `--link-offset-ms` on the command line kept the value of the file.
In `make check`: the message and the announcement (`watch-test`), and the page's side (`player_test.py`).
Since then, with the receivers of [`install-rx.sh`](../receiver/install-rx.sh): on a Compulab fitlet2 the installed service wrote its file and came back with the new value within a second, and on a MacBook Pro the buffer was changed twice while music played, with nothing lost.

## A room of several receivers

A room with more speakers than one DAC has channels is played by several receivers: two boxes of eight channels for 7.1.6, seven stereo boxes, a box for each speaker, or any mix.
Each is in the room by its `--room`, and plays the speakers that are its own.
The sender needs nothing for this: every speaker is a stream of its own, and each receiver takes those it plays.

```sh
ravenna-rx --room theatre --dac hw:CARD=A,DEV=0 --speakers L,R,C,LFE,Lss,Rss,Lrs,Rrs
ravenna-rx --room theatre --dac hw:CARD=B,DEV=0 --speakers Ltf,Rtf,Ltm,Rtm,Ltr,Rtr,-,-
```

- **`-` is a channel of the DAC that stays silent.**
  The list says what is on each channel in order, so `L,-,R` puts the right speaker on the third.
  A device given as `hw:` cannot be opened with fewer channels than it has; the receiver then opens all of them and leaves the rest silent without being told.
  Silence is zeros for PCM and DSD's idle pattern for DSD.
- **A receiver says how many channels its DAC has**, where the device says so: `hw:` and `plughw:` on Linux, any device on a Mac.
  For others, `--channels N` says it.
- **A receiver that was not told its speakers** plays all of the room's if they fit its DAC, as before, and otherwise the first that fit, and says so in its log.
  Two such boxes in a room both play the front speakers until they are told otherwise.
- **The speakers can be set from a sender's page**, for a receiver with `--settings FILE`.
  The page sends to where that receiver's line came from: `aoimmersive-set-1 {"to":"ID","speakers":"L,R,-,-"}`.
  ID is the receiver's own, the `id` of the line it announces itself with: 16 hex digits made of the machine's id and the DAC's name, the same at every start, from which neither can be read.
  A `link_offset_ms` may go in the same message.
  The receiver takes names of letters and digits, 7 at most, none twice, and no more of them than its DAC has channels; it writes `speakers=...` to FILE, says so in its log and starts again with them.
  From then on the list in FILE goes before `--speakers`.
- **A speaker that the room lacks** stays silent when the list came from FILE, and the log names it: a room can have a second sender with a smaller layout, such as a stereo one on a laptop.
  If that sender has none of the receiver's speakers, the receiver goes on asking for one that has.
  With `--speakers` on the command line a missing speaker ends the receiver, as before.
  If the DAC that is there now has fewer channels than the list in FILE, the last of the list are left out.
- **The same link offset on all of them**, see "When the hardware falls short"; the page's Buffer control sets it for the whole room.
- **Not `--one-dac`.**
  A receiver in that mode runs at its DAC's own speed and puts the drift right only in silence, which can be tens of milliseconds between two boxes.
  Each receiver says how it keeps step (`"sync":"resample"`, `"clock"` or `"none"`) in its line, so that a page can warn.
  It also says whether its speakers were said to it (`"given":true`) or are just what there was.
- **A box on Wi-Fi is about 1 ms from a wired one at worst**, see "Wi-Fi": put the speakers of a pair on the same kind of connection, the fronts on a wire.
- A sender gives copies of its streams to 16 receivers that ask for them at most (`--room` without `--iface`, or `--from`); those that listen with `--iface` are not counted.

Tested on a Linux PC, into devices that play nothing:

- `SILENT=1` of [`receiver_test.sh`](../sender/test/receiver_test.sh), asking for copies and listening by multicast: two channels crossed on a DAC of four, the other two silent in every frame, the rest every sample of the file.
- A 7.1.6 room and two receivers of 8 and 6 channels that were told nothing: each played the first speakers that fit; one was then sent the six height speakers, wrote them to its file, started again with them and announced them.
- A file with a speaker that the room does not have, and with more speakers than the DAC has channels.
- In `make check`: the message and the id (`watch-test`), the channels (`find-card-test` in `sender`).

On a MacBook Pro, into a loopback device of 16 channels (BlackHole) that was recorded: a receiver given `-,L,-,R` and the ten other speakers of 7.1.4, then two silent channels, played a file of twelve tones, each on the channel of its speaker at the level of the file, with the four silent channels at zero.

Not tested: two real DACs of eight channels, sound through a silent channel on a real DAC, and DSD with silent channels.

## A receiver that is set up from a sender's page

A box can be sent to somebody who never logs in to it.
It is installed once, before it goes out, and told nothing but to take the DAC it finds:

```sh
sudo receiver/install-rx.sh --shipped       # ravenna-rx --dac auto --settings /var/lib/aoimmersive-rx/settings
```

Plugged in, it says to the network that it is there and in no room, and waits.
The page of a sender lists it under **New receivers**, and from there it is given its room, its speakers and a name; see [player.md](player.md).
All of it is the receiver's own: it keeps it in its file and comes back with it after a restart, whichever sender is there then.

| In the message | In the file | What it is | Without it |
|---|---|---|---|
| `"room":"theatre"` | `room=theatre` | the room it plays; `""` takes it out of its room | it waits for one |
| `"speakers":"L,R,-,-"` | `speakers=L,R,-,-` | see "A room of several receivers"; `""` is none said | the room's speakers, or the first that fit |
| `"link_offset_ms":300` | `link_offset_ms=300` | see "A room's buffer, set from a sender's page" | 100, or 500 with `one_dac` |
| `"label":"front left"` | `label=front left` | what its owner calls it | the machine's name is all there is |
| `"one_dac":true` | `one_dac=1` | play as `--one-dac`: bit for bit, at the DAC's own speed | hold phase by resampling, which a room of several needs |

- The message goes to where the receiver's line came from and names it by its id: `aoimmersive-set-1 {"to":"ID","room":"theatre","speakers":"L,R"}`, with any of the above.
  A room's name is letters and digits, a letter first, 15 at most.
- What is in the file goes before the same option of the command line, so a box installed with `--room` can be moved as well.
- A new room, new speakers, another link offset or `one_dac` start the receiver again, which is heard for a moment; a new name does not.
  Moved to another room without new speakers, it forgets the old ones.
- **Which box is which.**
  `{"to":"ID","identify":true}` has the receiver play a tone of 440 Hz, 30 dB below full scale, for 0.7 s on each channel of its DAC in turn.
  So a row of the same boxes can be told apart, and the outputs of one box as well.
  It does so only while nothing comes from its sender, never into music, and its log says when it did not.
- **The DAC.**
  `--dac auto` is looked up at each start, and the receiver's id is made of the DAC's name, so another DAC on the same box is another receiver to the page.
  With no sound card at all the receiver ends and its service starts it again.
- **Without an interface** the receiver asks the sender for its streams and for the time, on a wire as on Wi-Fi: under 0.1 ms from a receiver on PTP on a wire, about 1 ms at worst on Wi-Fi, see "Measured" above.
  A box that should listen on PTP is still installed with its interface, as before; it can be given its room and speakers from the page all the same.
- **Not covered:** getting the box onto a Wi-Fi network. It is plugged in by cable, or its Wi-Fi is set up by whatever its system has for that.
- **Anyone on the network can send these messages**, as with the buffer, and they now move a receiver to another room or silence it.
  That is no more than anyone there can do by playing to the room, but it is not for a network with strangers on it.
  A receiver without `--settings` takes none of them.

Tested on a Linux PC with a receiver that played into a file: started with its DAC alone it waited and announced itself without a room; it was named, put in a 7.1.6 room with two height speakers and a silent channel between them, changed to `one_dac` with another link offset, and taken out of the room again, each kept in its file and announced.
Asked to sound while it waited, it played the tone at −30.0 dB on each of three channels in turn, the others silent; asked while packets came, it did not.
`--dac auto` took the onboard sound of a PC that also has a graphics card's and three senders' cards.
In `make check`: the messages (`watch-test`).

On a MacBook Pro whose system played to a room of its own sender: `--dac auto` took the USB DAC; a receiver started with `--dac` and `--settings` alone announced itself in no room with its id and its 16 channels, was named, put in a room and given speakers from the Mac's page, each kept in its file; and asked to sound, it played the tone at −30.0 dB on each channel of the loopback device in turn, for those of the 16 that the recording was long enough for.

Not tested: `install-rx.sh --shipped` and its service, `--dac auto` with a USB DAC on Linux, and the tone through a real DAC.

## Behaviour worth knowing

- **Lost packets** are filled with exactly the missing length, so later samples keep their place on the timeline.
  PCM is carried on through the gap for up to 10 ms, and is silence beyond that or with `--no-conceal`; see "A lost packet (PCM)".
- **An underrun is logged when it happens.**
  When the DAC runs out of audio because the packets came later than the link offset allows, the receiver says so at once, with how late the packets had been arriving, and says again when sound is back, with how long that took and how much audio was left out to start in phase.
  The remedy is a larger `--link-offset-ms`; the line says so when the lateness was near or past what is allowed.
  Tested on a Linux PC by holding a test sender back for 150 and 70 ms with 40 ms allowed: both were logged, with 152 and 72 ms of lateness, and sound was back after 89 and 53 ms.
  A receiver that was itself held up does not log this: it restarts on the timeline and says that.
- **A jump too large to slew** (more than 20 ms: the sender restarted, or its timestamps jumped) restarts playout on the timeline instead of chasing it.
- **The filter adds 64 samples of delay** (1.3 ms at 48 kHz).
  It comes out of the link offset, so it does not change when sound is heard.
- **A fixed delay inside the DAC is invisible** to the loop.
  Identical DACs cancel.
  For mixed models, give each speaker its own `--link-offset-ms`; the same option trims for speaker distance.
- **A receiver that hangs starts again by itself.**
  The thread that announces the receiver also watches its loop: when the loop has not turned for 30 seconds while the machine was awake, it logs `the receiver has not turned for 30 s (a call that does not return); starting again` and starts the receiver anew, as for a room that has moved.
  The case it was made for: on a MacBook that had just woken from hibernation, the send of a request to the sender never returned, and the receiver stayed silent for hours while still announcing itself.
  Why macOS did not return from that send is not known; the watch does not depend on it.
  Tested with a receiver built to hang on purpose (it started again and played) and in `make check` (`watch-test`); not seen catching the real fault yet, which needs a sleeping Mac.
- **The audio queue** settles at roughly the link offset minus the network transit time.
  If `--latency-us` is given it must be at least the link offset.

## Limits

- 24-bit (`L24`) streams only: PCM, or DSD carried as DoP.
  No 16-bit streams, and no native (non-DoP) DSD output to ALSA.
- Whether a given sender puts DSD on the wire as DoP has to be checked per sender.
  AOEther's talker does; the kernel-module driver has not been checked.
- IPv4 only.
- One DAC per process, and the stream addresses are given by hand.
  It does not yet listen for SAP announcements or pick a stream by name.
- Copies of the streams (ST 2022-7) are found by their address, not from an announcement.

## Files

| File | Purpose |
|---|---|
| `receiver/src/ravenna_rx.c` | Options, start at the presentation instant, the phase readings. |
| `receiver/src/dac.h`, `dac_alsa.c`, `dac_coreaudio.c` | The sound card as the receiver needs it, on ALSA and on CoreAudio. |
| `receiver/src/dac_pos.c` | How much audio is ahead of the DAC, from what its driver says. |
| `receiver/set-tai-offset.py` | Sets the kernel's TAI offset. |
| `receiver/src/join.c` | Places the packets of one or more streams by timestamp. |
| `receiver/src/copies.c` | Tells a copy of a stream (ST 2022-7) from another stream, and counts what each way loses. |
| `receiver/src/conceal.c` | Carries the sound on through the gap of a lost packet. |
| `receiver/src/rx_socket.c` | The UDP socket and its multicast groups. |
| `receiver/src/rx_clock.c` | The time playout follows: PTP, the sender, or the packets. |
| `receiver/src/find_card.c` | `--card`: finds a sound card of the sender by its name. |
| `receiver/src/discover.c` | Asking everyone on the network, and saying what this receiver is; also used by the sender. |
| `receiver/src/ravenna_endpoints.c` | `ravenna-endpoints`: lists the receivers that say so. |
| `receiver/src/unicast.c` | The messages of `--from`; also used by the sender. |
| `receiver/src/sync_servo.c` | The servo. |
| `receiver/src/asrc.c` | The interpolator. |
| `receiver/src/dsd_sync.c` | DSD decode, re-modulation and DoP framing. |
| `receiver/src/clock_si5345.c` | Si5345 clock steering over I2C. |
| `receiver/src/clock_imxpll.c` | i.MX 8M Plus audio PLL steering. |
| `receiver/src/rtp.c` | RTP header parsing and timestamp-to-PTP-time arithmetic. |
| `receiver/test/join_test.c` | Joining streams under loss, delay, reordering, dropouts and sender restarts. |
| `receiver/test/stream_test.sh`, `stream_tool.c` | `make check-stream`: sends real streams and checks what the receiver hands to ALSA. Linux only. |
| `receiver/test/clock_test.c` | The clock sources on simulated networks, with PTP failing and Wi-Fi delays. |
| `receiver/test/dac_pos_test.c` | The loop against a simulated USB DAC that counts in steps. |
| `receiver/test/fake_dac.c`, `phase_tool.c` | A pretend DAC with its own crystal, and the comparison of when two of them are heard. Used by `sender/test/phase_test.sh`. |
| `receiver/test/sync_bench.c` | The PCM and servo measurements above. |
| `receiver/test/dsd_bench.c` | The DSD measurements above, and the throughput figure. |
| `receiver/test/si5345_test.c` | Clock-steering arithmetic and register traffic, against a simulated chip. |
| `receiver/test/imxpll_test.c` | The same for the i.MX 8M Plus audio PLL. |
| `receiver/test/dsd_passthru_bench.c` | The rejected pass-through experiment described under "What was tried". Not part of `make check`. |
| `receiver/src/rate_find.c` | Finds the stream's sample rate. Test: `receiver/test/rate_find_test.c`. |
| `receiver/test/rtp_ts_test.c` | Timestamp arithmetic across rates and wrap boundaries. |
