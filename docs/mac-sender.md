<!--
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
-->
# The Mac sender

`ravenna-tx` sends WAV, W64, AIFF, FLAC or Apple Lossless (M4A) files, a test tone, or what other programs on the Mac play, as mono Ravenna / AES67 streams, one multicast group per speaker.
The groups and stream names match what `driver/provision.sh` sets up on Linux, so a receiver does not care which sender it hears.

**Status: step 1 of 3. It works on one Mac; it has not been tried on a network.**
Sending is tested on macOS 27 (Apple silicon) against a test PTP grandmaster and a checker on the same machine; see "Measured".
It has seen a real grandmaster (`ptp4l` on a ConnectX-4 Lx), but only over Wi-Fi, where it could not lock; see "Use".
A wired network, and `ravenna-rx` on another machine, have not been tried.
Any Mac program can play to a room: each room is a sound device of the Mac, made by the project's virtual audio device; see "Rooms as sound devices".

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
After DSD it is two and a half seconds more: a DAC that played DoP is brought out of DSD in that time, as "Leaving DSD" in [receiver.md](receiver.md) says.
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

### Rooms as sound devices

The AOImmersive virtual audio device (VAD, a virtual sound card) gives each room a sound device of the Mac, named after the room and with the room's speakers.
It appears in the Sound menu and in every program's list of outputs; what is played to it is sent to the receivers that ask for the room.

```sh
sudo mac/install-vad.sh       # once; the Mac's sound stops for a few seconds
mac/ravenna_control.py        # then open http://localhost:8091
```

The driver is installed once.
Rooms are made and taken away afterwards without a password and without disturbing what plays, on the page, and are there again after a restart; `mac/build/sound-devices rooms "office=7.1.4;den=stereo"` does it by hand.

- A room's device has as many channels as the room has speakers, and says which they are, so a program that mixes for the speakers there are, such as Music with Dolby Atmos, mixes for the room with nothing to set in Audio MIDI Setup.
  A stereo room gets the program's stereo.
- It has no volume and no mute: nothing between the program and the streams changes a sample.
- Its clock is the Mac's, made faster or slower by `ravenna-tx` by up to one part in a hundred, to stay with PTP time.
- The signature that `install-vad.sh` gives the driver is good for this Mac only; giving it to others takes Apple's Developer ID and notarization, which is not done.

It is `mac/vad/vad.cpp`, built on libASPL.
`ravenna-tx --input` takes a room's device by its name or as `AOImmersive:NAME`.

### The page

`mac/ravenna_control.py` is the Mac's web player and keeps a `ravenna-tx` running for each room.
Its page is the one of the Linux web player, with the same program behind it; see [`player.md`](player.md) for what it does.

- **Music** and **Queue**: the folders of sound files, played to the room chosen at "Plays to".
  No folder is taken for granted: they are named under "This Mac", or with `--music FOLDER`, and kept.
  The files go to the room's sender as they are, not through the room's sound device: bit for bit, at their own rate, with as many channels as they have, and folded to the room's speakers with the mix headroom chosen beside it.
- **UPnP apps**: started with `--upnp on`, `ravenna_control.py` makes each room a UPnP renderer that apps on the network play to, as the Linux player does; see "Playing from a UPnP app" in [`player.md`](player.md).
  Their tracks go to the room's sender as the files of the library do.
  That is for the whole network, whatever `--bind` says of the page, and off unless asked for; `--upnp-port` is where the apps are answered, 8092.
  A track from an app takes a room over from this Mac's sound, as music played from the page does.
  If another program has UDP port 1900, where apps search, the page runs without the renderers and says why; if that program lets the port be shared, both hear the searches.
  A track is played while it still arrives, as `player.md` says.
  On a Mac it is the room's `ravenna-tx` that reads the file, and the page asks its `ravenna-play` once, when it starts, whether files are read while they arrive: restart the page after a build, so that the page, its `ravenna-play` and the senders it starts are of one build.
  On a Mac the page has run with this in `control_test.py` only: with stand-ins for the sender and for `ravenna-play`, the test as the app and the media server, a port of its own in place of 1900, and nothing leaving the Mac.
  There a room is found by a search sent to the Mac and by one sent to the group, a track is fetched and handed to the room's sender, and its cover is on the page; with the stand-in a track is handed over when all of it is here.
  Files that still arrive were run on a Mac beneath the page: `audio-file-test` and `dsd-file-test` read them while a thread writes them, and `play-queue-test` plays them through the sender's file queue.
  With the real `ravenna-tx` and `ravenna-play`, once, on a sender of its own that no receiver played: a WAV file of 12 s that came at one and a half times the speed it plays at was begun when 3 s of it were there and played to its end in 11.8 s without the sender running short; one whose bytes stopped for 4 s was waited for and played to its end; of one that came no more the player was stopped, and the next file began 0.07 s later; and the sender, told to stop while a file waited for its bytes, ended in 0.4 s.
  Not run on a Mac: the page with the real `ravenna-play` and a track that arrives, a FLAC, Apple Lossless or DSD file that arrives through the real sender, and what a receiver gets of any of it.
  No real app has played to a Mac, nothing was fetched from a real media server, and a page that the network can reach was not run with it.
- **Rooms**: each with its receivers and the speakers nobody plays.
  A room's name is its receivers' to give, and the page has no field for one: a receiver started with `ravenna-rx --room den --speakers L,R` says so on the network, the page lists the room with the smallest layout that has its receivers' speakers, and makes it with one click: the sound device, and its sender.
  It is not made without the click, so that a stray receiver cannot add sound devices to the Mac.
  Receivers are set up from here as on Linux: those in no room are listed as new, and each is given its room, the speaker on each output of its DAC, a name, and the room's buffer; see "Setting receivers up from the page" in [`player.md`](player.md).
  A new receiver that is put in a room of a new name makes that a room that receivers ask for, which is then made with the click.
  **Buffer** under a room sets it for all the receivers of that room, as on Linux; `control_test.py` has the request through this Mac's page with a stand-in receiver, and it was not tried on a Mac with a real one or in a browser.
  How each receiver is doing stands with it there, as on Linux, and a receiver of a room that is heard no more is named; "This Mac" says the same of each room in a line: its receivers that are in trouble and why, or that there is none.
  Measured on this Mac with a receiver that played a tone into a loopback device: it said its counts from its start, the latest that a packet came once it played, and ten seconds later how far its DAC was from its time, by how much that varied, the correction and that it was in step.
  Not verified on a Mac: either page looked at in a browser with these, a receiver in trouble that is a real one and not the test's, and the figures of a receiver that plays to a real DAC.

Each room has one source, chosen at "Source" beside "Plays to", or beside the room on "This Mac":

- **Library**, which every room has until another is chosen: the music of the page, and nothing while none plays.
- **This Mac's sound**: what its programs play, Apple Music for one. Choosing it makes the room the Mac's sound output and pauses the library there. The Mac's sound goes to one room at a time, so a room that had it has the library again.

Playing music from the page to a room makes the library its source again.
Nothing is restarted for the change and PTP stays locked; receivers follow a change of rate as they do between files.

"This Mac", at the foot of the page, is what Linux has no page for:

- **Its rooms**: whether each room's sender waits for PTP or sends, what it sends at the moment, and its counts of late packets, underruns and restarts.
  A room's sender runs whether or not anything plays to it, so that the room is there for its receivers; the page says "Sending" while something plays.
  For 30 seconds after the last sound it sends silence, which keeps receivers in sync ("Idle: nothing is playing to it"), and then nothing ("Idle: sending nothing until something is played to it"): silence is as many packets as music, 1000 a second for each speaker, to every port of the network.
  What is played after that starts about two seconds later, after the lead-in, and none of it is left out.
  A room that receivers ask for and this Mac does not have is listed here as well, to be made with one click.
  Its source is chosen there as well.
  A stereo room also says what becomes of an album with more speakers than two: **folded down**, by the rules of "Albums with more speakers than the room", or rendered **for headphones** with one of the renderer's three sets of filters; see "Headphones" below.
  A room is removed here, and its sound device with it.
- **Folders of music**: added and removed by their path, in a browser on the Mac itself only, since any folder the Mac can read can be named.
  A folder that is not there, as on a share that is not mounted yet or has gone away, stays chosen and keeps its place; it is left out of **Music** meanwhile and is shown again within a few seconds of being back, without the page being started again.
  `control_test.py` has both, a folder that is missing when the page starts and one that goes and comes back; with a real share it was seen once that the page showed no music when the share was mounted after it had started, which is what this is for, and the cure was not tried with a real share.
- **Network**: the interface and the PTP domain, for all rooms.
  The addresses are not asked for: room N has its streams from 239.69.(100+N).10, apart from those of a Linux sender's rooms, and answers receivers at port 5103+N.
- **Volume of this Mac's sound devices**, since the volume keys reach only the one that the Mac plays to, and a receiver on the same Mac plays through another.

A receiver is shown for a minute after it was last heard, not for 7 s as on Linux: it says that it is there to everyone on the network, and on Wi-Fi most of that does not arrive (2 of 15 from wired receivers, counted over 30 s on a MacBook).
A room's name has small letters and digits, as on Linux.
A room that another sender has as well, a Linux player's for one, is offered all the same: the room is its receivers', and they are with whichever sender plays to it (see "A room by its name" in [`receiver.md`](receiver.md)).
The page shows such a receiver in its room, as being with the other sender for the time.
What the Mac plays to a room's sound device counts as playing only while it is not silence.

It answers only on the Mac itself.
`--bind 0.0.0.0` lets the whole network open it, and with it play music, make rooms and set the volume, since it has no password; `--port N` is its port, and `--tx-option=OPTION` passes another option to every `ravenna-tx`, such as `--tx-option=--ttl --tx-option=1`.
What is chosen is kept in `~/Library/Application Support/AOImmersive`.
It needs only the Python 3 that comes with Xcode's command line tools, and `ravenna-play` and `sound-devices` of `mac/build`.
It does not start itself at login, so the senders run only while it does, and it does not start receivers.
A receiver on the Mac itself is set up from the page if it was started with `--settings FILE`; with `--dac auto` it takes a real sound device and not one of the rooms, see "On a Mac" in [`receiver.md`](receiver.md).

How the files get to the sender: `ravenna-tx --play-socket PATH` listens at a socket for a player, which names the files one at a time and is told where it is in them (`sender/src/play_queue.hpp`).
`mac/build/ravenna-play` is that player for the page, called as the `ravenna-play` of Linux is.
A file is read only as fast as the streams take it, so none of it is lost while the sender still waits for PTP.
It is read up to 8 s ahead of what is sent, and the file that follows is opened while the last seconds of the one before play, so that a folder on the network, over Wi-Fi even, can stall without a gap.
A file that another program still writes, as a track from a UPnP app is (`sender/src/arriving.h`), is waited for where it has not come yet, by the thread that reads ahead and by nobody else: a player that goes, or another that comes, is seen meanwhile and the file is given up at once, also while it is being opened, and so it is when the sender is told to stop.
Without that the wait for its bytes, up to 30 s, held the room: `play-queue-test` has a player that goes, another that comes, and the queue's end, each within a moment where they took the whole wait before.
A wait inside the opening of a file itself, before its kind is known, is not ended that way; the page hands a track over only when that much of it is here.
While a file named as the socket with `.files` after it exists, the sender sends nothing but the player's files, and between them it is as with an input that nobody plays to: silence for 30 seconds, then nothing, while it stays on PTP time and answers receivers; that is how the page's choice of the library reaches it.

### Another loopback device

Without the virtual audio device, programs can play to the streams through [BlackHole](https://github.com/ExistentialAudio/BlackHole), a loopback device: what is played into its output comes out of its input, where `ravenna-tx` takes it.

```sh
mac/build/ravenna-tx --iface en0 --layout 7.1.4 --input "BlackHole 16ch"
```

Choose the device as the Mac's sound output, or in the program.
`--input` takes its name as Audio MIDI Setup shows it, or its UID.
The layout is stereo unless `--layout` or a room file says otherwise.

- **The speakers are those that the device is set to.**
  "Configure Speakers" in Audio MIDI Setup says which channel of the device is which speaker, and programs that render to the speakers there are, as Music does with Dolby Atmos, go by it.
  `ravenna-tx` reads the same setting, takes the channels that have a speaker this project knows, and says which.
  A device that names none is taken as left and right on its first two channels.
  A file's rules apply from there: speakers the room lacks are folded down, with the headroom of "Albums with more speakers than the room".
- **The rate is the one the device is set to**, in Audio MIDI Setup.
  When that is changed, the streams pause and go on at the new rate, as between files.
- **Nothing is resampled.**
  BlackHole has a clock whose speed can be set, by up to one part in a hundred.
  `ravenna-tx` chooses that clock ("Internal Adjustable") and keeps it at PTP's speed, so the program that plays follows PTP as it would follow any sound card.
  When it ends it puts the device's clock back as it was.
  A device without such a clock is refused.
- **Bit for bit, if the program allows.**
  CoreAudio carries 32-bit float, which holds 24 bits as they are, and those are sent unchanged.
  Anything finer, such as a program's own volume control or a rendered mix leaves, is rounded to 24 bits with dither, and `ravenna-tx` says so once.
  BlackHole turns down what goes through it by its own volume; `ravenna-tx` sets that to the top, on both sides, and says so if it was not.
- **It does not know whether a program plays.**
  Unlike the Linux sender's sound card, the device does not say, and gives zeros where nobody plays: so it is listened to all the time, and a program counts as playing from the first sample that is not zero until two seconds of nothing but zeros.
  When no program has played for 30 seconds the sender stops sending until one does (`--idle-stop S`; 0: never), as the Linux sender does.
  A program does not wait for the two seconds of lead-in that follow, as it would at a sound card: what it plays meanwhile is kept, and in a room of the project's device the surplus is used up with nothing left out, by running the device one part in a hundred slower, over about four minutes; until then the room is that much behind the program, which matters with a film and not with music.
  With another device, such as BlackHole, those first seconds are left out instead.
  What waits in the buffer after a pause of the streams is left out in one piece, since the device cannot be slowed enough to use it up.
- **Sound that the program has is 0.2 seconds behind**, besides the receivers' own delay; fine for music, too much for a film's picture.
- macOS asks once whether the program that starts `ravenna-tx`, such as Terminal, may use the microphone, since the device's input is one to it.
  Without that the streams are silent and nothing says why.
- Ltm and Rtm, the middle height pair of 7.1.6 and 9.1.6, cannot be sent from an input yet; where they are the only height speakers, they are sent as the front pair.
- `--card NAME` gives the sender a room's name for receivers to find it by; the device's name is not used for that.

### Headphones

A room file can ask for an album with more speakers than two to be rendered for headphones: see [`headphones.md`](headphones.md).

On the page a stereo room has that choice under its name, at **This Mac**: "Surround albums: folded down", or "for headphones" with the `direct`, `ambient` or `reverberant` filters.
It is offered only where `ravenna-tx` was built with the renderer, which the last line of `ravenna-tx --help` says.

- The choice is kept, in `control.json`, and the room's sender is started anew with a room file that `ravenna-control` writes beside it, `headphones-ambient.conf` for one.
  That takes as long as any start, some seconds and the wait for PTP, and music that the page was playing to the room is paused meanwhile: press play again.
- It is for the **library**: an album of the music page with more speakers than two is rendered, and a stereo album is sent as it is.
- **This Mac's sound** comes to a stereo room as two channels, because its sound device has the room's speakers, so a program's surround sound is not rendered; the program, or macOS, has made stereo of it before.
  A device with more channels than the room has streams is not built; see "Live sound" in [`headphones.md`](headphones.md) for a loopback device in its place.
- The headroom on the music page is where an album starts, and the level goes down from there where a peak would clip, as it does for a fold.

### Room correction

A room file can also name correction filters: see [`room-correction.md`](room-correction.md).
On a Mac it is built and its test passes (`mac/build/correct-test`); it has not played through a DAC.

## How it works

- **PTP and announcements** come from RAVENNAKIT: it follows the grandmaster and announces each stream over Bonjour, with its SDP served over RTSP.
  With `--redundant` the copies are announced as the second leg of each stream (`a=group:DUP primary secondary`), and the packet time and frame count are those of the packets that are sent.
  The SDP carries the TTL of `--ttl` (0 is written as 1) and the PTP domain of `--domain`.
  RAVENNAKIT as it comes writes 15 and 0 whatever they are; `mac/patches/ravennakit-sdp.patch` changes that, and `mac/build.sh` applies it to the submodule's files, which stays at upstream's commit.
  One thing is still as RAVENNAKIT writes it: at 705.6 kHz it announces 360 frames a packet where 384 are sent.
  A sender that is sending nothing because no program plays stays announced, so that a controller can still patch it.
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
  With `--redundant` at 768 kHz and at 44.1 kHz the SDP read back over RTSP had both legs, 0.5 ms / 384 frames and 1.09 ms / 48 frames; with `--ttl 4 --domain 113` it had `/4` and domain 113, and with `--ttl 0`, `/1`; all read on the Mac itself, with no third-party browser or controller.

Sending what plays into a loopback device, on the same Mac, 2026-12-18, with the test grandmaster 20 ppm off the Mac's clock and `ffmpeg` playing a file of noise into BlackHole 2ch (0.6.1):

| What | Result |
|---|---|
| 8 s of 24-bit stereo noise at 48 kHz, the streams taken from the network and compared | 384 000 of 384 000 frames equal to the file, three times |
| The sender waited 25 s for PTP before it sent | the noise came within half a second of being played, not after the ten that had gathered |
| The clock of BlackHole | moved by `ravenna-tx` while it ran, and back to "Internal Fixed" when it ended |
| BlackHole 16ch with the speakers it had | 13 of its 16 channels named and taken into a 7.1.4 room, the wides folded |

Then Music (Apple's, with Dolby Atmos "Always On") playing into BlackHole 16ch, set to 48 kHz and to 7.1.4 in "Configure Speakers", sent with `--layout stereo --level-file` at 3 dB of headroom to `ravenna-rx --room` on the same Mac and a USB DAC with headphones:

| What | Result |
|---|---|
| The speakers of the device | 12 of its 16 channels named and taken: L R C LFE Lrs Rrs Lss Rss Ltf Rtf Ltr Rtr |
| An Atmos track, 10 s of the device's channels recorded beside the sender | sound in all 12, each with a level of its own; the four unnamed channels were silent |
| "Speak to Me" into "Breathe" of the 2023 Atmos mix of The Dark Side of the Moon, 40 s recorded | the top rear pair fell by 16 dB and rose by 38 dB while the front pair rose steadily; left and right differed by 8 dB in the top rears and in the side surrounds at moments; the correlation between top front and top rear was 0.45, between top front and front 0.39 |
| The fold to stereo, by ear | heard by one listener over about seven minutes of two albums |
| Sender and receiver over those seven minutes | no late packet, underrun, restart or send error; the mix was never turned down; the receiver stayed locked, within 2 us at the end |

The virtual audio device, the same day and Mac (macOS 27, Apple silicon), installed by `install-vad.sh`:

| What | Result |
|---|---|
| `vad-test`, the driver loaded without the sound server | rooms made, taken away and kept; 24-bit samples back bit for bit, across the end of its buffer; silence where nothing was played; its clock the Mac's, and 5000 ppm faster when told |
| A room "office" of 7.1.4 made while the sound server ran | a device of 12 channels at once, no password, nothing else interrupted |
| Music with Dolby Atmos playing to it, 5 s of the device recorded | sound in L R C, both pairs of surrounds and the top front pair, each with its own level, with nothing set in Audio MIDI Setup |
| A second room "desk" of stereo beside it | two senders at once on one PTP clock, each locked, no late packet or underrun in the minutes watched |
| `ravenna-rx --room desk` on the same Mac | found the room by its name, played Music to a USB DAC, locked within 20 us |
| The page | made "desk", set the Mac's output to it and showed its receiver; looked at in a headless Chrome, not used by hand in a browser |
| Two files of 24-bit noise handed to `ravenna-tx --play-socket` by `ravenna-play`, the streams compared with the files joined | 768000 of 768000 frames the same in both channels, no gap between the files |
| The same two files with the files read ahead, as they are now | 768000 of 768000 frames the same, no gap |
| A 7.1.4 album from a folder on the network (SMB, over Wi-Fi), which had gaps when files were read only as they were sent | no gap heard with the files read ahead; by ear, not measured |
| A sender with the library as its only source, nothing playing | locked to PTP and sent silence; two files then began within 2 s, 768000 of 768000 frames the same |
| The same before PTP had locked | the file began when the streams did, nothing of it lost |
| Files of the Music folder played from the page to "desk" while Music played to its device | the files were sent in place of Music, at their 44.1 kHz; the receiver and its DAC followed; when the player stopped, Music was sent again at 48 kHz |

Not verified with the virtual audio device: that what a program plays arrives bit for bit through the real sound server, which `vad-test` shows only of the driver by itself; rates of the device other than 48 kHz; files with more channels than two from the page, and their fold; a long queue, pausing, seeking and skipping by hand; FLAC and Apple Lossless from the page; a restart of the Mac; a Mac other than this one; removing a room while a program plays to it; a room of 7.1.6 or 9.1.6, whose channels `ravenna-tx --input` takes in the room's order since a speaker mask has no word for the top middle pair.

So Music gives a loopback device the mix rendered for the speakers it is set to, and sound overhead that moves by itself is not something a 5.1 stream has.
It is rounded to 24 bits with dither, as any rendered mix is.

Not verified: that each channel is the speaker it is taken for, which takes a room with the speakers or a track that names them; whether a track is the Atmos one, other than by what was measured; lossless stereo from Music bit for bit; any program other than Music and `ffmpeg`; more than seven minutes; rates other than 48 kHz with sound; a change of the device's rate while it is sent; a device of several streams; a real grandmaster and receivers on other machines.

## Tests

```sh
mac/build/ptp-track-test      # clock tracker against a simulated crystal
mac/build/audio-file-test sender/test   # every sample value through the WAV, W64, AIFF, FLAC and M4A readers, and files read while they are written
mac/build/dsd-file-test       # the DSF and DSDIFF readers, the same
mac/build/play-queue-test     # the sender's file queue with the test as the player: files that are there, that still arrive, and that arrive no more
mac/build/speakers-test       # file channels reach the right speakers
mac/build/mix-test sender/rooms/example.conf   # room file and fold-down arithmetic
mac/build/find-card-test      # receivers find a sender's rooms, by its address and by asking the network
mac/build/audio-dump list DIR # what would be played, with format and speakers
mac/test/loopback_test.sh     # 16 streams sent and checked on this Mac
mac/test/control_test.py      # the pages' requests, and an app's by UPnP, with stand-ins for the sender, the player's program and the devices
mac/build/vad-test mac/build/AOImmersive.driver/Contents/MacOS/AOImmersive   # the virtual audio device, loaded without installing it
```

The loopback test runs a small PTP grandmaster, `ravenna-tx`, and a checker that compares every sample and measures packet timing against the true PTP time.
Its packets have TTL 0 and nothing is announced, so the network does not see them.
A firewall such as Little Snitch has to allow `ptp-test-master`, `ravenna-tx` and `rtp-check`; until it does, they hang without an error.
`find-card-test` asks the network this Mac is on, at UDP port 5100, with made-up names of rooms; Little Snitch lets nothing of a newly built program through for some seconds, so its first run after a build fails where it asks everyone, and the second passes.

## Licences

`mac/` and `sender/` are GPLv3 like the rest of this repository.
RAVENNAKIT is AGPLv3 and libASPL (for the virtual audio device) is MIT; both are unmodified submodules.
libFLAC is BSD-licensed.
Apple's lossless decoder, in `third_party/alac` with one change, is under the Apache License 2.0, which GPLv3 allows.
GPLv3 section 13 allows the combination; the built `ravenna-tx` as a whole also carries the AGPL's network clause.
Nothing on the Linux side uses RAVENNAKIT.
The code shared with the Linux sender (see [`linux-sender.md`](linux-sender.md)) is in `sender/src`.
