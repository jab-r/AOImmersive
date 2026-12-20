<!--
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
-->
# Checking the network: clock accuracy and packet timing

`tools/network_check.py` measures what a network does to the two things this system lives on: the clock that PTP gives every machine, and the time at which packets arrive.
It needs Python 3 and nothing else, no root, and it sends no sound and changes nothing.
Copy the one file to any machine of the system and run it there.

```sh
tools/network_check.py ptp                      # this machine's clock against the PTP master, for a minute
tools/network_check.py ptp --minutes 60         # the same for the last hour, from the journal
tools/network_check.py stream 239.69.1.10       # the packets of one stream, as they arrive here
tools/network_check.py hear                     # how much of what receivers say to everyone gets here
tools/network_check.py ping 10.0.0.1 den     # the time to other machines and back
```

Measure while music plays, and again while the network is busy with what it usually carries: a backup, a film, a large download over Wi-Fi.
A network that is fine when idle says little.

## `ptp`: how good is the clock

On a Linux machine that follows a PTP master (a receiver with `--iface`, or a sender that is not the master itself) `ptp4l` says once a second how far it is from the master, and `phc2sys` how far the system's clock is from the network card's.
`ptp` reads both from the journal: for the next minute, or with `--minutes N` or `--since WHEN` what is already there.

```
aoimmersive-ptp, the network card's clock against the PTP master's: 60 readings
  off by (rms)             median 38 ns, 95 in 100 under 61 ns, worst 85 ns
  largest single error     212 ns, the time sound takes for 0.07 mm
  path delay               median 4.1 us, from 4.0 us to 4.2 us
  clock corrected by       -5.21 to -5.08 ppm
```

- **Off by** is the error itself.
  Two speakers whose clocks differ by 100 µs sound as if one stood 3.4 cm further away.
  Network cards that timestamp in hardware, on a quiet wired network, keep it well under a microsecond; timestamps taken in software, tens of microseconds.
- **Path delay** is the time a packet takes from the master to here, as PTP measures it.
  PTP assumes that it is the same in both directions and does not change, so a path delay that moves about is the usual reason for a clock that is off.
  A spread of more than a few microseconds on a wired network says that packets wait somewhere: in a switch, or behind other traffic.
- **Clock corrected by** is the frequency `ptp4l` sets.
  A crystal is off by some ppm and stays there.
  A range of hundreds of ppm means that the servo is chasing errors of the network, not of the crystal.
- **Readings over 1 ms** and **changes of state or master** should not be there at all.

Each report ends with a line that begins `=>` and says in words what the figures amount to.

The machine that is the master has nothing to be off from, and is told so.
On a Mac there is no `ptp4l`; a log saved elsewhere can be read with `--file`.

## `stream`: how the packets arrive

`stream GROUP` joins the multicast group of one stream (the sender's log and the player's page name them; port 5004 unless `--port`) and reports on its packets for 20 seconds.
With an address that is not multicast it takes whatever comes to the port instead.
Give `--iface` on a machine with more than one network.

```
from 10.0.0.2 (stream 5ac01e77): 20003 packets in 20.0 s, 1000 a second, 48 frames each at 48000 Hz
  lost 0, came twice 0, out of order 0
  time between packets     median 1.000 ms, 999 in 1000 under 1.31 ms, longest 1.52 ms
  gaps over 5 ms          0
  against an even pace     up to 0.21 ms early and 0.48 ms late; jitter 0.031 ms
  sender's clock           +13.2 ppm against this machine's
```

- **Lost** packets are sound that is gone, unless the stream is sent twice (`--redundant`).
  **Came twice** is expected then, and with a room that is sent both to everyone and to this machine.
- **Time between packets** should be the packet time, 1 ms here.
  A median far below it with a long tail (0.1 ms and 25 ms, say) means that packets are held somewhere and released in clumps.
- **Gaps over 5 ms** is how often that happened; `--gap MS` sets the length.
  A receiver rides out gaps shorter than its `--latency`, so gaps are not dropouts, but they are what makes PTP worse on the same path.
- **Against an even pace** takes the straight line through all arrivals as the pace and says how far packets were from it; **jitter** is the running figure of RFC 3550.
- **Sender's clock** is the slope of that line: how fast the sender counts samples by this machine's clock.
  Between two machines on PTP it should be within about 1 ppm; it is what a receiver in request mode has to correct for.

On Linux the kernel says when each packet came.
Elsewhere the program takes the time itself, good to about 0.1 ms.

A sender stops sending 30 seconds after the last program stopped (`--idle-stop`), so play something first.

## `hear`: what is left of what is said to everyone

Receivers say what they are every two seconds, to the broadcast address and to a multicast group; senders find them by that, and receivers find senders by a question sent the same way.
`hear` counts for 30 seconds how many of those announcements arrive.

```
den at 10.0.0.40, room den, clock PTP, receiving at 48000 Hz
  announcements heard      30 of about 30 sent (100%); longest silence 2.0 s
  sound it says it missed  0 ms in this time
```

On a wired machine it should be all of them.
On Wi-Fi, an access point sends everything that is addressed to everyone, multicast included, at a low rate that every device can follow, and streams that no wireless device asked for can fill the air.
See "What the figures have shown" below.

## `ping`: the time to other machines

`ping HOST...` pings each machine 40 times every ten seconds and prints average, worst and lost for each, for a minute or `--seconds N`.
On a wired network it is well under a millisecond and steady.

When it is not, ping between other pairs of machines.
The pairs that stay fast are on the same side of whatever is slow, and the pairs that are slow have it between them: a link between two switches, as a rule.

## What the figures have shown

Two faults found with these measurements on a home network, both of the network and not of this software, and both without a single lost packet:

- **Multicast that nobody on Wi-Fi asked for fills the air.**
  A switch without IGMP snooping sends every multicast stream to every port, the access point's too.
  With 2,000 packets a second of it on the wire, a laptop on Wi-Fi heard about one in five of the receivers' announcements, against all of them when the sender was idle, and its own pings went from 4 to 7 ms.
  Machines on Wi-Fi then do not find rooms, nor are they found.
  The cure is in the network: IGMP snooping with a querier, or a separate network for the wired audio.
  The sender does its part by sending nothing 30 seconds after the last program.
- **One link that holds packets delays everything that crosses it.**
  While a machine on Wi-Fi read a large file from a wired file server at 9 MB/s, every wired path that shared one link with that download slowed down: pings went from 0.4 to 28 ms, a stream's packets arrived in clumps up to 37 ms apart (299 gaps over 5 ms in ten seconds, none lost), and PTP on a receiver went from tens of microseconds to 15 ms.
  It began and ended with the download to the second, with and without audio on the wire, and no sender or receiver of this project made a difference to it.
  Pinging between pairs showed where: the two machines on one switch stayed at 0.2 ms between themselves, the two on the other side at 0.5 ms, and every pair across at 27 to 31 ms.
  72 Mbit/s is no load for a wired link, so the link was being stopped, not filled; Ethernet flow control towards a device that cannot pass a download on to Wi-Fi as fast as it comes is the usual way for that to happen, and it is not verified here.

Not verified: anything on macOS, where the tool has not been run, and `ptp` against a real `ptp4l` other than linuxptp 3.1.1 with its one summary line a second; the `master offset` lines are read too, by the tool's test only.

## Testing the tool

```sh
tools/test/network_check_test.py
```

It checks the figures against logs and packet sequences whose answers are known, and receives one stream on the machine's own loopback.
