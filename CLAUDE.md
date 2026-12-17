# CLAUDE.md

Guidance for Claude Code when working in this repository.

## What this repo is

AOImmersive (formerly AOEther-ravenna) is a companion to AOEther (sibling checkout at `../AOEther`).
It holds:

- `driver/` — configuration and a provisioning script that turn the upstream ALSA RAVENNA/AES67 kernel module plus `aes67-linux-daemon` into a mono-stream-per-channel broadcast sound card.
- `receiver/` — `ravenna-rx`, the project's own Ravenna / AES67 receiver: PTP-timestamped start, then a continuous sync loop (phase readings at random moments, servo, band-limited resampler). See `docs/receiver.md`.
- `sender/` — `ravenna-tx`: the sender's shared code in `src/`, and the Linux front end in `linux/`, which reads a clock kept by `ptp4l`. See `docs/linux-sender.md`.
- `mac/` — the macOS front end of `ravenna-tx`, built on RAVENNAKIT (PTP, announcements). See `docs/mac-sender.md`.
- Room correction in `ravenna-tx` comes from the Convolver project (sibling checkout at `../Convolver`) and is optional: everything must build and pass without it (`make CONVOLVER=`). See `docs/room-correction.md`.
- `docs/mono-receiver.md` and `hardware/` — a two-tier reference design for one-per-speaker mono receivers.

## Rules

- **Integration, not a fork.**
  The kernel module and daemon are used unmodified through the `third_party/aes67-linux-daemon` submodule.
  Do not patch them in place.
  A fork is justified only if the 16-channel on-target gate in `docs/driver.md` fails, or to replace the module's software PTP slave with the NIC's hardware clock; either needs an issue first.
- **This project stands alone.**
  The receiver is built from `receiver/` with libc and ALSA only; it must not depend on a checkout of AOEther.
  `asrc.c`, `sync_servo.c` and `rtp.c` are this repo's own copies.
- **Lesser hardware costs delay and precision, not dropouts**, and the receiver says which clock it is using.
  `receiver/src/unicast.*` and `rtp.*` are shared with the sender: they must compile as C and be usable from C++.
- **The receiver must keep the stream in sync**, not just start it in sync.
  The resampler is allowed here because the user judged smooth interpolation better than drifting or slipping samples; keep it near-unity, keep `--sync none` working for PTP-steered DACs, and back any quality claim with `make check` figures.
- **Do not restate AOEther's design.**
  Link to `../AOEther/docs/design.md`, `recipe-milan-pathc.md`, `ptp-setup.md` and `recipe-aes67.md` instead.
- **Say what has and has not been verified.**
  The dev machine is macOS.
  Linux builds can be checked in Docker containers (the receiver, and the kernel module against distribution headers), but the module cannot be loaded and nothing can be played there.
  Hardware part numbers and kernel-driver claims must be checked against vendor and kernel sources before they are committed, and anything untested on target is labelled as such.
- The audience is audiophile home listening: 7.1.6 and 9.1.6 arrays, bit-exact paths first.

## Style

Same as AOEther.

- Shell: `#!/bin/sh`, POSIX, `set -eu`, quote all expansions.
- Markdown: one sentence per line.
- C: K&R braces, 4-space indent, `#pragma once`.
- Every source file the project owns starts with the copyright header used in `receiver/src/` (author line, then the GPLv3.0 line): a block comment in C, placed after `#pragma once` in headers; `#` lines in shell, Makefiles and config files, after the shebang.
  Markdown documents carry their own form, added by the author: an HTML comment with the author line and `ALL RIGHTS RESERVED`; keep it at the top when editing, and put it on new documents.
  Not in JSON or anything under `third_party/`.
- Commits: imperative mood, 72-character subject, no attribution or co-author lines.

## Checks that run on macOS

```sh
(cd receiver && make check)
(cd receiver && make check-stream)    # Linux or a container; real streams, no sound card
(cd sender && make check && make check-stream && make check-receiver && make check-phase)    # the same; RESTARTS_OK=1 in a virtual machine
mac/build.sh && mac/build/ptp-track-test && mac/build/audio-file-test && mac/build/speakers-test && mac/build/mix-test sender/rooms/example.conf && mac/build/correct-test
mac/test/loopback_test.sh    # needs Little Snitch, if present, to allow the test programs
sh -n driver/provision.sh
sh -n driver/install-dkms.sh
driver/provision.sh --dry-run 9.1.6
jq . driver/daemon.conf.example
```
