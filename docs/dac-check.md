<!--
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
-->
# Checking the output: what the network does to what a DAC plays

[`network-check.md`](network-check.md) measures the clock and the packets.
`tools/dac_check.py` measures the other end: the analogue output of a DAC, from a recording of it.
Together they answer two questions with figures: does the timing of packets reach a DAC's output, and do several DACs stay together.

It needs Python 3 and nothing else, and a recorder with two inputs: an audio interface, with any program that writes a WAV file of 16, 24 or 32 bit integers.

```sh
tools/dac_check.py tone tone.wav                 # a 1 kHz tone at -12 dBFS, 11 minutes, to play through the system
tools/dac_check.py one recording.wav             # one DAC: how far the tone's timing wanders
tools/dac_check.py two recording.wav             # two DACs, one on each input: the time between them
```

The tone is played by the sender like any file, and is heard if speakers are connected.
Nothing needs to be: the recorder takes the DACs' line outputs.
The figures in the examples below show the form of a report; they were not measured.

## `two`: do several DACs stay together

Connect one receiver's DAC to the recorder's first input and another's to the second, play the tone to a room that has both, and record ten minutes.

```
recording.wav: channel 2 against channel 1, a tone of 1000 Hz at -12.3 and -11.8 dBFS for 600 s
  channel 2 is later by       +37.0 us on average, from +31.2 us to +44.5 us
  it moves about that by      rms 2.9 us; 1.1 us within 1 s, 4.0 us within 10 s
  and drifts by               +0.2 us a minute
  as a distance               12.7 mm on average, 15.3 mm at most
  their sum first cancels at  13.5 kHz on average, 11.2 kHz at worst
=> held together, moving over 13.3 us; ...
```

- **Later by** is the time between the two outputs.
  Its average contains what the two DACs themselves differ by, since every DAC delays the sound by the length of its own filters.
  With two DACs of different kinds, record again with the DACs exchanged between the receivers: the part that changes its sign is the DACs', and the part that stays is the receivers' and the network's.
- **Moves about that** and **drifts** are what the system does.
  Receivers that are held together show a line that stays; two that are not, as with `--one-dac` on both, show a drift of the difference between their crystals, about a millisecond a minute for 20 ppm.
  Record that case too: it shows that the line of the other cases is the receivers' doing.
- **Their sum first cancels** at the frequency where the same sound from both speakers is half a cycle apart, which is where the time between them can first be heard, for a listener in the middle.
- The recorder's own clock does not count, as both inputs are sampled by it.

The time is known within one cycle of the tone, a millisecond for 1 kHz, and followed from there on.
For receivers that may be further apart, write and measure a lower tone: `--hz 100`.

## `one`: does the timing of packets reach the output

Connect one DAC, play the tone and record.

```
recording.wav, channel 1: a tone of 1000 Hz at -12.3 dBFS for 600 s
  speed against the recorder  -8.41 ppm
  away from a steady tone     rms 0.4 us, 99 in 100 under 1.1 us, most 1.6 us
  largest change              0.3 us within 1 s, 0.9 us within 10 s
=> steady: within 1.6 us, which is what recorders and DACs do by themselves
```

- **Speed against the recorder** is the difference between two clocks: the recorder's and the DAC's, or, for a receiver that keeps its DAC in step, the recorder's and PTP's.
- **Away from a steady tone** is what is left when that is taken out.
  It contains the wander of the recorder's crystal and of the DAC's as they warm up, so measure the same DAC and recorder in every case and compare the cases.

Record the same DAC:

| Case | What it shows |
|---|---|
| on a wire, `--one-dac` | the DAC and the recorder by themselves |
| on a wire with PTP, kept in step | what keeping in step adds |
| on Wi-Fi, kept in step | what a time that is taken from packets adds |
| the last two while the network is busy | whether it grows with the network's trouble |

Measure the packets of each case at the same time, at the receiver: `tools/network_check.py stream`.

This looks at slow changes, from ten a second down, which is where a receiver's correction acts.
Faster ones, such as sidebands some hundred hertz from a tone, are for a spectrum, which programs for measuring audio draw from the same recording.

`--csv FILE` writes the time of every tenth of a second, in microseconds, for a graph.
`--skip S` leaves out the beginning, where a receiver is still finding its place.

## What has been checked

`make -C sender check-dac`: recordings that are made by the test, of two channels a known time apart, steady, wandering and drifting through several cycles, at 16, 24 and 32 bits, and of one channel with a known speed and wander, are measured as they were made.

Not checked: a recording of a real DAC.
