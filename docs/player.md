<!--
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
-->
# The web player

`ravenna-player` is a web page on which music is chosen and played, from a phone or any other browser on the network.
It plays sound files into a sound card of [`install-tx.sh`](linux-sender.md), bit for bit and with as many channels as they have, and `ravenna-tx` sends what arrives there.
It is for the files that other players do not take, such as a 7.1.4 mix in twelve channels, and for a machine that has no player of its own.
On a Mac the same page and program are run by `mac/ravenna_control.py`, with the Mac's rooms in place of the sound cards; see "The page" in [`mac-sender.md`](mac-sender.md).

```
browser ── web page ──> ravenna-player ── ravenna-play ──> sound card ──> ravenna-tx ──> streams
                             │
                        folders of music
```

See [What has been checked](#what-has-been-checked) for what has and has not been tried.

## Install

It needs Python 3.8 or later and nothing else besides what the sender needs.
Build the sender, which builds `ravenna-play` with it, make the sound card if it is not there yet, and install the player with the folders of music:

```sh
make -C sender
sudo sender/install-tx.sh eth0 --layout 7.1.4      # once; see linux-sender.md
sudo player/install-player.sh /srv/music "/srv/More Music"
```

The page is then at `http://NAME-OF-THE-MACHINE:8090`, now and after every boot.

| Option | Meaning | Default |
|---|---|---|
| `--card NAME` | the sound card to play into, until another is chosen on the page | `ravenna` |
| `--port N` | of the web page | 8090 |
| `--user NAME` | the account the player runs as, which must be able to read the music | the one that calls `sudo` |
| `--create-rooms` | let the page make a room that receivers wait for; see [The helper that makes rooms](#the-helper-that-makes-rooms) | off |
| `--upnp` | make each room a UPnP renderer that apps on the network play to; see [Playing from a UPnP app](#playing-from-a-upnp-app) | off |

The settings are in `/etc/aoimmersive/ravenna-player.conf`, an option of `ravenna-player` and its value on each line.
`sudo player/install-player.sh` without folders installs a newer build and keeps them, and `--remove` undoes the installation.
`journalctl -u ravenna-player` shows what the player does.

To try it without installing, on a machine that has the card:

```sh
player/ravenna_player.py --music /srv/music
```

## The page

**Music** shows the folders as they are on the disk, and the search field finds folders and tracks by the words of their names and of the folders they are in.
**Rescan** reads the folders again, for music that was added, changed or taken away since the player started; the button says "Reading…" until it is done.

**Folders of music**, under the folders on the first page of **Music**, lists where the music is and takes more: the path of a folder as the player's machine has it, and **Add**.
The folders of the install (`--music`) stay as they are; those added on the page are kept for the next start, also while one is not there, such as a disk that is not plugged in.
A folder can be any that the player's account can read, and the page has no password: whoever can open it can so list the sound files of all that the account can read.
`--choose-music here` in the player's settings (`/etc/aoimmersive/ravenna-player.conf`) leaves adding and removing to a browser on the machine itself.
A folder with tracks in it is shown as an album, with **Play**, **Play next** and **Add to queue**.
Choosing a track plays the album from that track on; the **+** beside it adds only that track to the end of the queue.

**Queue** shows what will be played, in order.
A track is played by choosing it, moved with the arrows and taken out with **×**.

The bar at the bottom has what is playing, previous, play or pause, next, and the place in the track, which can be dragged.
Previous goes to the start of the track first, and to the track before it within the first three seconds.

**Rooms** shows each room with the receivers that play it: the machine and its DAC, the speakers, whether packets arrive and at which rate, its clock, and how much audio has been missing.
A room is a sound card of this machine with its sender.
Under a room whose layout is known it shows the room by its speakers: for each one the receiver that plays it and on which of its outputs, "nobody", or two names in red when it is played twice.
Receivers say this of themselves every two seconds, to everyone on their network; one that has not been heard for seven seconds is taken off the list.
See "A room by its name" and "Seeing the receivers" in [`receiver.md`](receiver.md).

A receiver is put in a room when it is installed, with `--room NAME --speakers L,R`, or from this page, see below.
If no sender has a room of that name, the receiver waits, and the room appears here as "not on this sender yet", with the receivers that wait for it and the smallest layout that has their speakers.
What the page offers then depends on how the player was installed:

- Without more, it shows the command that makes the room on the sender.
- With `install-player.sh --create-rooms`, it has a button, **Create this room**.
  It asks before it does so, because the music stops in every room for a moment: the sound cards all come from one driver, which is loaded anew to add one.
  If a program other than this player has one of the cards open, nothing is changed and the page says which program.
  That includes one that plays nothing and only keeps the cards listed, as HQPlayer's `hqplayerd` does: stop it, make the room, and start it again.

### The helper that makes rooms

Making a room adds a sound card and a service, which needs root's rights, and the player has none.
`--create-rooms` therefore installs a helper beside it: `room-helper`, which systemd starts as root for each request at a socket that only the player's account can open.
It can be asked one thing, to make a room of a given name and layout, on the network of the rooms there are.
The name can have small letters and digits only, the layout must be one of the seven, and the room must not be there yet.
The player in turn asks only for a room that a receiver is waiting for at that moment.
The helper runs a copy of `install-tx.sh` that only root can change, which `install-tx.sh` leaves in `/usr/local/lib/aoimmersive` each time it is run; run it once after an update, so that the copy is the new one.

Since the page has no password, anyone on the network who can reach it can make a room that a receiver asks for, 16 at most, and a receiver's request can be forged by anyone on the network.
Rooms are removed with `sudo sender/install-tx.sh --card NAME --remove`, not from the page.

#### Setting receivers up from the page

A receiver installed with `install-rx.sh`, or started with `--settings`, takes its room, its speakers and a name from this page, so nobody has to log in to it; one installed with `install-rx.sh --shipped` was told nothing else.
Everything set here is the receiver's own and is kept there: the page remembers nothing, and another sender's page shows the same.
See "A receiver that is set up from a sender's page" and "A room of several receivers" in [`receiver.md`](receiver.md).

- **New receivers**, at the top, are those on the network that are in no room.
  **Sound** has a box play a quiet tone on each of its outputs in turn, a second each, which tells a row of the same boxes apart and the outputs of one box as well; it asks first, and a receiver does it only while no music comes to it.
  **Name** gives it a name of its own, such as "front left".
  **Room** puts it in one of the rooms, or in a new one whose name is asked for.
  A room of a new name is then one that receivers wait for, and is made as above.
- **A receiver in a room** has a choice for each output of its DAC: one of the room's speakers, or "—" for an output that stays silent.
  **Apply** sends it, and the receiver starts again with it, which is heard for a moment in that box.
  A speaker chosen for a second output of the same box leaves the first.
- **Fill in** is there while receivers of the room have not been given speakers; until then each plays the first speakers of the room that fit its DAC.
  It proposes speakers for all of them, in the order of the layout: first to the boxes that keep PTP time, so that the front speakers are on those; a box with two outputs or more gets whole pairs, such as L and R or the two top front, while there are any; boxes with one output take what is left.
  What a receiver has been given already stays.
  It is not there when the receivers already play just what would be proposed, as a box does that has its room to itself.
  The proposal can be changed output by output, and **Apply all** sends it.
  Two boxes of eight in 7.1.6 come out as the eight speakers at ear height on one and the six above on the other, with two outputs silent.
- **Room** on a receiver moves it to another room or takes it out of its room.
  A receiver that joins others is given their buffer, and all of them are set to keep step with each other.
- **bit for bit** is there for a receiver that is alone in its room: it then plays every sample as it is, at its DAC's own speed (`--one-dac`).
- **DSD as DoP** is whether the receiver's DAC is given DSD as DoP, for a DAC that has no DSD format of its own, as on a Mac.
  "As the DAC is known" goes by the receiver's list of DACs and says what that gives: yes, because it was tried or because Linux's list has the DAC, or no.
  "Yes" and "no" go before the list, and the receiver keeps them.
  Nothing can find this out of a DAC, and one that does not take DoP plays it as noise: say yes only for a DAC whose maker says so, and the page asks before it does.
  Without DoP such a DAC stays silent for DSD, and the receiver's line says why.
- **Warnings** stand in red under a room of several receivers: a speaker that two of them play; a receiver that plays at its DAC's own speed, which drifts from the others; receivers with different buffers; and pairs of speakers on different boxes that do not both keep PTP time, which can be about 1 ms apart.
  The last is how a room of boxes on Wi-Fi is, and a reason to have the front speakers on one box or on a wire.
- **Buffer** under a room sets how long its receivers hold the sound before they play it, for all of them at once: the same setting as **Buffer** beside **Plays to**, here for every room, also one that is not playing or not on this sender yet.
  It shows "differs" when the receivers of the room do not agree, and asks before it interrupts a room that is playing.
- **How each receiver is doing** stands under it, and a dot before its name: filled while it plays without trouble, a red ring when something is amiss, red when it is bad, and empty while it waits for the sender.
  In words it says what went wrong in the last ten minutes: audio that did not arrive and how much of it was bridged, a DAC that ran out of audio, a receiver that lost its place on the timeline or that keeps starting again (five times or more: a few are how it takes a new build, new settings or another sender of its room), packets that come within a quarter of the buffer's end, a PTP clock that is heard no more, a receiver that is silent because the music is DSD and its DAC takes none, and a DAC that is a millisecond or more from where it should be and not in step.
  It also says what a receiver does with DSD at the moment: played bit for bit, or made anew to keep step with the room's other receivers.
  Opened, it shows the figures: each count for the last ten minutes and since the receiver started, the latest that a packet came after its time against the buffer, how far the DAC is from its time and by how much that varies, and the correction for the DAC's crystal in ppm.
  The receiver says these itself, every two seconds; the page keeps ten minutes of them while it runs, and nothing after that.
  A receiver older than this says only how much audio was missing, and no more is shown for it.
- **A receiver of a room that is heard no more** is named in red under its room, with how long ago, for an hour or until **Forget it** is pressed.
  The page knows it only from having heard it since the page started.
- A room that receivers wait for and that names no speakers is offered with the largest layout that their outputs can play: two boxes of eight are offered 9.1.6, and 7.1.6 can be chosen.
- A receiver that the page cannot set (started without `--settings`, or older than this) is listed as before, without these controls.
- The page has no password: whoever can open it can move receivers between rooms, as they can choose the music.

**Plays to** below that chooses the sound card, and so the room.
Each card is shown with the layout of its sender and the receivers that have been heard to play it, with their speakers, such as "office · stereo — desk (L, R)".
A receiver belongs to the card that its own options name, so the choice is among cards, not among single receivers.
The music goes on in the other room from the same place, and the choice is kept for the next start.

**Mix headroom** beside it sets how loud a file with more speakers than the room plays.
Such a file is mixed into the speakers there are, and the room's sender turns the sum down so that it cannot clip.
The automatic amount is what every channel at full scale at once would need, 13.1 dB for 7.1.4 in stereo, which music does not come near: fifteen 7.1.4 tracks from as many albums needed between none and 3.9 dB.
So the player asks for 3 dB until another is chosen: 9, 6, 3 or 0 dB, or automatic.

- Less headroom is louder by as much, and nothing can clip with any of them: where a peak would, the sender turns the level down by just as much from that sample on, and leaves it there until a second of silence.
  With 0 dB that happened in ten of the fifteen tracks, by 3.9 dB at most; with 3 dB in three of them, by under 1 dB.
  The sender says so: `journalctl -u ravenna-tx@CARD`.
- It is kept for each room, and holds for whatever plays into its card, not only what this page plays.
- It changes nothing for a file that fits the room, which stays a plain copy, nor for a room whose room file sets `headroom` to a number or has a correction.
- The player says it to each sender in a file, `/run/aoimmersive/level-CARD`, so the setting is there only when the player runs as a service on the sender's machine.

**Buffer** beside it sets how long the receivers of the room hold the sound before they play it: 50 ms to 1 s.
This is the receivers' link offset, see "A room's buffer, set from a sender's page" in [receiver.md](receiver.md).

- Longer rides out a slow or busy network, such as Wi-Fi, where packets come late in bursts; play, pause and seek then answer later by as much.
- The setting belongs to each receiver, which keeps it; the page only tells the receivers of the room and remembers nothing.
  So a receiver that was off when it was changed keeps its old value, and the control shows "differs" until it is set again.
- Changing it interrupts the sound of that room for a moment, while its receivers start again with the new value.
- It is there only when a receiver of the room takes its buffer from a page: one installed by `install-rx.sh`, or started with `--settings`.
  The Rooms tab shows the buffer of each receiver, and sets it for any room.
- Equipment of other makers has its own setting and does not hear this one.

**Surround albums**, under a stereo room in **Rooms**, says what becomes of an album with more speakers than two in that room: **folded down**, or **for headphones** with the direct, ambient or reverberant filters.
For headphones such an album is rendered for two ears, and a stereo album is sent as it is; see [`headphones.md`](headphones.md) for what the filters are and what the rendering costs.
It is the choice that a Mac's page has for its rooms, and does the same.

- Changing it starts the room's sender anew, which takes some seconds; if the player plays to that room, it is paused first.
- It is kept for each room, and holds for whatever plays into its card, not only what this page plays.
- It is there only for a stereo room whose sender has no room file of its own, and only when the machine's `ravenna-tx` was built with the renderer and takes the choice from the player: its `--help` names `--headphones-file` and ends with `headphones yes`.
  The player asks the `ravenna-tx` that `install-tx.sh` installed, and again when another is installed.
- The player says it to the room's sender in a file, `/run/aoimmersive/headphones-CARD`, which holds the name of the filters, or nothing for folded down; so, like the headroom, it is there only when the player runs as a service on the sender's machine.
- **Mix headroom** holds for an album that is rendered too: it starts that many dB lower, and is turned down further where a peak would clip; see "Level" in [`headphones.md`](headphones.md).

Title, artist, album and track number come from the tags of FLAC and Apple Lossless files, and from the ID3 tag of a DSD file (DSF, or DSDIFF with an `ID3 ` chunk).
A picture in such a tag is used for the folder where the folder has none of its own.
Other files have their name for a title, a number at its start for a track number, and their folder for an album.
The picture of an album is an image file in its folder, `cover`, `folder`, `front` or `album` before any other, or else the picture inside its first FLAC or Apple Lossless file.

## What it plays

WAV, W64, AIFF, FLAC and Apple Lossless (`.m4a`) files of 16 to 24 bits, at any rate and with any number of channels that the card takes.
Files of 32 bits or in floating point are shown but cannot be played, because they cannot be sent as 24 bits without changing values; the page says so beside them.
DSD files (`.dsf`, and `.dff` that is not DST-compressed) are played into the card as DoP, which the sender recognises as DSD and sends bit for bit; the page shows them as DSD64, DSD128 and so on.
They need the card to take the rate of their DoP, 176.4 kHz for DSD64 and twice that for each step up, and a room without correction, folding or a level; see "DSD" in [`linux-sender.md`](linux-sender.md).
Cue sheets are not read.

Tracks of the same rate and number of channels follow each other without a gap.
Between tracks that differ, the card is closed and opened again, and the sender follows as it does for any program.

Every file plays in every room.
The sender gives each channel to the speaker it is meant for: a stereo file in a 7.1.4 room plays from the left and right speakers alone, bit for bit.
A file with speakers that the room lacks is folded down, so a 7.1.4 file in a stereo room has every channel but the LFE in the two speakers, quieter by 13 dB so that their sum cannot clip; see "Albums with more speakers than the room" in [`mac-sender.md`](mac-sender.md).
A file that does not name its speakers is taken to have the usual ones for its number of channels.

If no sender takes the sound of the card, the page says so after three seconds; the time counts on all the same, since the card takes the sound whether or not it is sent.

There is no volume control, since that would change the samples.
Pause stops playing into the card and remembers the place; the sender then sends silence, as it does whenever no program plays.

Only one program can play into a card at a time.
If another one has it, the page says "Device or resource busy" and pauses where it was.

## Playing from a UPnP app

With `--upnp on` each room is also a UPnP renderer, so that an app on a phone or a computer can play to it: a UPnP or DLNA control point, such as BubbleUPnP, mconnect or JRiver, which calls it a renderer or a player.
It is off until it is asked for, because whoever is on the network can then play to the rooms:

```sh
sudo player/install-player.sh --upnp        # --no-upnp turns it off again
```

An app lists each room as "NAME (AOImmersive on MACHINE)".
It names a track by its address on a media server; the player fetches the track into a file of its own and plays that file as it plays one of the library, through `ravenna-play`, bit for bit.
So it plays the files of [What it plays](#what-it-plays) and nothing else.
An MP3 or AAC track, or a radio station, is not played, and the app is told that an error occurred; the player's log says why.
An app or a media server that can convert what it sends should be set to send FLAC or WAV.

- **One queue.**
  A track from an app goes into the queue of the page, which shows it as "from a UPnP app" with its cover, and can pause it, seek in it and stop it; the app is told of each.
  Playing to a room makes it the room that the page plays to.
  What the page starts takes the place of what an app started, and the other way round, as between two browsers.
- **Albums without gaps.**
  While a track plays, an app names the one that follows, if it is made for gapless playing.
  That one is fetched meanwhile and put behind the playing one, and tracks of the same rate and channels then follow each other without a gap, as from the library.
  One that has not arrived when the track before it ends is played once it has.
- **The wait before a track.**
  A track is played while it still arrives: once its start and about three seconds of its sound are here, if it arrives at least as fast as it plays.
  The app is told meanwhile that the renderer is getting ready.
  One that arrives more slowly than it plays, as a large DSD file may over Wi-Fi, is begun when enough of it is here for the rest to come before it is needed: the wait is at the start, not a gap in the music.
  That is reckoned from the track's length, which a media server says for a file; a slow track whose length it does not say is waited for whole.
  So is a file that says what it is at its end, as some Apple Lossless files do, and a WAV file whose length the server does not say.
  If the media server stops sending in the middle, the track is played as far as it came, and the app is told that an error occurred.
  Seeking to a place that is not here yet waits for it.
  The player and `ravenna-play` have to be of one build for this, which `install-player.sh` sees to; with an older `ravenna-play` the player says so when it starts, and plays each track when all of it is here.
- **No volume.**
  The renderer has no volume control, since that would change the samples.
- **Where the tracks are kept.**
  In the folder of the player's cache, `/var/cache/aoimmersive-player` for the installed service: the track that plays or was named last, and the one that follows.
  They are removed when another is named and when the player stops.
  Beside a track that still arrives there is a file named as it with `.arriving` after it, which tells `ravenna-play` and the sender to wait for the rest; [`arriving.h`](../sender/src/arriving.h) has what it holds.
  A track larger than what that disk has free, less 1 GiB, is refused, and so is one of more than 4 GiB whose length the server does not say.
- **The network.**
  Apps find the renderers by SSDP at UDP port 1900 and speak to them at TCP port 8092 (`--upnp-port`); a firewall on the machine has to let both in.
  They are answered on every network of the machine, or on that of `--bind ADDRESS` alone.

Not there: OpenHome, which the apps of Linn and Lumin speak, and streams of raw PCM (`audio/L16`, `audio/L24`).

## Who can use it

The page has no password: whoever can reach the port can choose the music, and can see the names of the files in the folders given to it.
It reads no file outside those folders, and changes none.
Keep it to a network of your own, and to one address of the machine with `--bind ADDRESS` if the machine has several networks.

With `--upnp on` whoever is on the network can also play to the rooms, without the page: UPnP has no password either.
Such a one names an address, and the player fetches what is there: any `http` or `https` address that the machine can reach, but nothing else, and no file of the machine.
What it fetches it keeps only to play it, and shows to nobody.
A page from elsewhere on the web cannot give the renderers commands through a visitor's browser: they take them only as XML, which such a page cannot send unasked.

A browser must reach it by an address, by a name without a dot, or by a name that ends in `.local`, `.lan` or `.home.arpa`; other names are refused unless given with `--name`.
That, and taking commands only as JSON, keeps a page from elsewhere on the web from giving it commands through a visitor's browser.

## Options of `ravenna-player`

| Option | Meaning | Default |
|---|---|---|
| `--music FOLDER` | a folder of sound files; may be given several times | required |
| `--card NAME` | the sound card to play into, until another is chosen on the page | `ravenna` |
| `--device PCM` | an ALSA device to play into, instead of the cards; the page then offers no choice | |
| `--port N` | of the web page | 8090 |
| `--bind ADDRESS` | answer only at this address of the machine | all |
| `--name NAME` | another name that browsers reach this machine by | |
| `--play PROGRAM` | `ravenna-play`, if it is not beside the player or on the path | |
| `--tx PROGRAM` | the `ravenna-tx` that sends the cards, which is asked whether it renders for headphones | `/usr/local/bin/ravenna-tx`, or the one beside `ravenna-play` |
| `--cache FILE` | where to keep what the files were found to be | `~/.cache/aoimmersive/player.json` |
| `--upnp on` | each room is a UPnP renderer; see [Playing from a UPnP app](#playing-from-a-upnp-app) | `off` |
| `--upnp-port N` | where the renderers answer the apps | 8092 |
| `@FILE` | read options from a file, one on each line | |

What a file holds is read when its folder is first opened, and kept in the cache until the file changes; a folder of large files on a network disk takes a few seconds the first time.

## `ravenna-play`

The program that does the playing can be used by hand as well:

```sh
sender/build/ravenna-play --device hw:CARD=ravenna,DEV=0 one.wav two.flac
sender/build/ravenna-play --device hw:CARD=ravenna,DEV=0 --start 90 one.wav
sender/build/ravenna-play --info one.wav
```

It keeps half a second of sound ahead in the card, and says at the end how often the files came too slowly for that.
A file that another program still writes, and says so as [`arriving.h`](../sender/src/arriving.h) has it, is played as far as it has come, and waited for where it has not.
The comment at the top of [`ravenna_play.c`](../sender/linux/ravenna_play.c) has what it prints and how the player hands it one file after the other.

## What the page asks

The page speaks to the player in JSON, and another remote control can do the same.

| Request | Body | Does |
|---|---|---|
| `GET /api/state?have=N` | | what plays, the place in seconds, the cards with their receivers, and the queue if it is not version N |
| `GET /api/browse?path=P` | | the folders and tracks of a folder; `P` is empty for the list of music folders |
| `GET /api/find?q=WORDS` | | folders and tracks, 200 at most |
| `GET /api/cover?path=P` | | the picture of a folder or of a track's folder |
| `GET /api/art?id=N` | | the cover of a track of the queue that a UPnP app named, handed on from its media server |
| `GET /api/rooms` | | the rooms with the receivers heard on the network, what is amiss in each and the speakers proposed for receivers that have none, the rooms that receivers wait for, the receivers in no room, and the receivers of other senders; `renders` and `filters` say whether a stereo room can be one for headphones, and each room's `headphones` is its filters, `""` for folded down, or `null` where there is no such choice |
| `POST /api/room` | `name`, `layout` | make a room that a receiver waits for, if the helper is installed |
| `POST /api/receiver` | `id`, and any of `room`, `speakers` (a list, one for each output, `"-"` for a silent one), `label`, `one_dac` | tell a receiver what is its own from now on; `id` is the one it announces |
| `POST /api/identify` | `id` | have a receiver play a tone on each of its outputs in turn |
| `POST /api/forget` | `id` | name a receiver that is heard no more no longer |
| `POST /api/add` | `paths`, `how`: `now`, `next` or `end`, `start` | queue files or whole folders; `now` replaces the queue and plays, from the track `start` if given |
| `POST /api/play` | `id`, or nothing | play a track of the queue, or go on |
| `POST /api/pause`, `stop`, `next`, `previous` | | |
| `POST /api/seek` | `seconds` | |
| `POST /api/card` | `name` | play into another card, from the same place |
| `POST /api/buffer` | `ms`, and `room` or nothing | the buffer of the receivers of that room, or of the card that plays: 50, 100, 200, 300, 500, 750 or 1000 |
| `POST /api/level` | `db` | the headroom of a mix into the card that plays: 9, 6, 3, 0, or `null` for the automatic one |
| `POST /api/headphones` | `name`, `filters` | what becomes of an album with more speakers than two in the stereo room `name`: `direct`, `ambient` or `reverberant` for headphones, `""` for folded down |
| `POST /api/move` | `id`, `to` | put a track of the queue at another place |
| `POST /api/remove` | `id` | |
| `POST /api/clear` | | empty the queue |
| `POST /api/rescan` | | read the folders and files again |

A path begins with the number of the music folder, as in `0/Artist/Album/01 Song.flac`.

## What has been checked

On one machine, Ubuntu 24.04:

- `make -C sender check-player`: the player on a folder of files made for the test, asked what the page asks, with the sound going into a file instead of a card.
  Two twelve-channel tracks arrive there whole, in order and without a gap, bit for bit.
  It also covers the queue, pause, seek, a track of another rate, files and requests that must be refused, a DSF file with its tag and picture, and FLAC tags and pictures if the `flac` program is there.
- `make -C sender check-player` also runs `upnp_test.py`: the player with `--upnp on`, and the test as the app and the media server, on ports of its own on the one machine.
  The renderer is found by a search, read, and subscribed to.
  A WAV, a FLAC, an Apple Lossless and a DSF file arrive in the file that stands for the card bit for bit, as `ravenna-play` gives them from the disk, and two tracks of one kind without a gap.
  It also covers a track that arrives too late to follow, another address while one plays, pause, seek and stop, the page taking over from the app and the app from the page, the events an app is sent, and renderers that follow the rooms.
  Refused, as they must be: an MP3, a file that is not there, one that arrives in part, a server that stops sending, an address that is not of the web, and requests that declare entities, are too long, or come as a web page would send them.
  Tracks that still arrive, from a media server that sends them no faster than they play: a WAV, a FLAC and a DSF file are played meanwhile and are whole at the end, bit for bit, and so is a track that follows another.
  One that comes half as fast as it plays is begun when half of it is here; one that is stopped while it arrives stops at once; one whose server stops sending is played as far as it came, the app is told, and the next track plays.
  With a `ravenna-play` that does not wait for such files, a track is handed on only when all of it is here.
- `make -C sender check` has the readers of such files: `audio-file-test` and `dsd-file-test` read WAV, W64, AIFF, FLAC, Apple Lossless, DSF and DSDIFF files while another thread still writes them, from their start and from a place that is not there yet, with and without their length said, and every sample is right.
  A file that arrives no more, one that is cut short, and one that is given up end the reading within a moment.
  By hand on the same Linux PC: the page with a track from an app, in a headless Firefox, showed "from a UPnP app" in the queue and in the bar, and the cover from the media server.
  A search at the real port 1900 was answered, sent from the machine itself and with nothing leaving it.
  With `--bind 0.0.0.0`, with a name of the machine and with `localhost`, the renderer was found each time, in a container without a network.
  `install-player.sh` with `--upnp`, `--no-upnp` and neither was run in a container with a stand-in for `systemctl`, and wrote and kept the option as said above.
- `make -C sender check`: leaving out the start of a file, which seek and pause rest on, gives the right samples for every kind of file.
- `ravenna-play` into the real card with silent files: stereo at 48 kHz and then 96 kHz played in the time they last, and the sender followed both.
- `make -C sender check`: the fold-down without a room file is the same as with the example room file, for every layout in every other.
- Choosing a card, with silent files on a machine with two: the player moved to the other card, reported one that another program held, and warned of a card that no sender took the sound of.
- The page was looked at in Firefox, at the width of a desk and of a phone, on a library of 7.1.4 WAV and 7.1 FLAC files on a network disk.
- `install-player.sh` in a container, with a stand-in for `systemctl`.
- Setting receivers up, on a Linux PC with a 7.1.6 test room and receivers that played into nothing, started with a DAC and a settings file alone.
  Two of eight channels, then one of eight with two of two and one of one, then fourteen of one channel: each was listed as new, named and put in the room, and took the speakers the page proposed; every speaker of the room was then played once, by receivers that were all receiving.
  One was moved to a room of its own, set to bit for bit, moved back (it was set to keep step again and given the room's buffer) and taken out of its room.
  The Rooms tab was looked at in Firefox in each state, and Fill in, a changed output and Apply all were pressed there by a script.
  `player_test.py` has the proposals, the warnings, the message to a receiver and the requests that must be refused.
- How a receiver is doing, on a Linux PC with a test room and receivers that played into nothing.
  Such a DAC keeps no time, so the receiver lost its place again and again: the page said so, counted it for the last minute and since the start, and showed the receiver as bad; this was looked at in Firefox.
  A receiver that was stopped was named under its room as heard no more.
  `player_test.py` has what is said for each kind of trouble, the counts across a receiver's new start, a receiver of before, and the receivers that are missed.
- The buffer of a room from the Rooms tab, on a Linux PC with a test room of two receivers that played into nothing: asked for the room by name, both started again with the new value and kept it, and the tab showed it; looked at in Firefox.
  `player_test.py` has the messages: to each receiver by its id, to one of before by its room, to one that names no room, and to nobody in a room without receivers.
- The choice for headphones, with a stand-in for the sender's `--help`: `player_test.py` has what is written for the sender and when, what is kept, the player paused where it plays to the room, a sender that is installed later, and the requests that must be refused.
  The whole test passes on a Linux PC; on a Mac that part does, and the rest does not run there, a Mac having no `ravenna-play` that plays into a file.
- The same choice on that Linux PC, with the player and the senders installed as services, once: picked under a stereo room in a browser, followed by the room's sender, and an album of 12 channels heard through it on headphones; see "Measured" in [`headphones.md`](headphones.md).

Not checked:

- The choice for headphones beyond that one trial: the direct and reverberant filters, the way back to folded down, and a room whose receiver is not a Mac's.
- Any UPnP app: nothing but the test has played to the renderers, and no sound has gone through them to a room.
  Nor the installed service with `--upnp`, a machine on several networks, or a firewall.
- A track that arrives slowly over a real network, and whether a sound card then runs dry: the tests send to a file, on the one machine.
  Reading a file while it arrives was built and run on Linux only; on macOS the same is done with another call of its C library.
- The buffer control of the Rooms tab changed by hand in a browser; its request was sent by a script.
- How a receiver is doing as said by one that plays to a real DAC: the figures of a receiver without trouble, in step, were not seen on the page.
- Music through it to speakers has not been confirmed by ear.
- A folded file from the player through a sender to speakers, and stereo into a card whose sender has a larger layout; the tests cover the sums, not the way through the card.
- The Rooms list with receivers on other machines; it was tried with a receiver on the same one.
- Setting up a real receiver on another machine from the page, sound through it, and the Sound, Name and Room controls pressed by hand in a browser; their requests were sent by a script.
- Naming a program of another account that holds a card without playing; it was tried with one of the same account.
- The installed service on a real machine, and a machine other than the one the players of other kinds run on.
- Apple Lossless tags and pictures, and browsers other than Firefox.
- A library of many thousands of albums; the search reads every folder's names once at the start.
