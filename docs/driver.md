<!--
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
-->
# The Ravenna broadcast driver

This sets up a Linux sound card named `ravenna`.
Whatever an application plays into channel *i* of that card is multicast as its own mono AES67 / Ravenna RTP stream, one multicast group per channel.
Each mono receiver joins the one group for the speaker it drives.

**Status: integration written, not yet run on Linux hardware.**
The kernel module's DKMS packaging has been built and installed in containers for Debian, Ubuntu and Raspberry Pi OS kernels (see "The kernel module and DKMS"), but the module has not been loaded.
Everything else below was derived from reading the upstream sources and documentation at the pinned commit.
The first thing to do on a Linux box is the gate in "Verification".

## What it is made of

Nothing here is a new driver.
It is two existing GPL programs, used unmodified, plus configuration:

| Piece | Source | Role |
|---|---|---|
| `MergingRavennaALSA.ko` | Merging Technologies' ALSA RAVENNA/AES67 kernel module, in the `bondagit/ravenna-alsa-lkm` fork | Registers the ALSA card, runs a PTP slave, packetises and sends RTP |
| `aes67-daemon` | `bondagit/aes67-linux-daemon` | Configures the module, announces streams over SAP and mDNS, serves the REST API and web UI |
| `driver/` in this repo | here | Daemon config, the mono-per-channel provisioning script, DKMS packaging for the module, the `ravenna` ALSA name |

The daemon is vendored as the submodule `third_party/aes67-linux-daemon`, pinned to commit `cba0b91` (2026-12-11).
It carries the kernel module as its own nested submodule, pinned to version 2.0.
Upstream's `build.sh` does not stay on that pin: it checks out the tip of the module's `aes67-daemon` branch, which was version 2.4 when last checked (2026-12-14).
The message definitions the daemon and module share are the same in both.

### Why no fork is needed for more than 8 channels

Merging's README says the public build is limited to 8 I/O unless a Merging device is present.
That limit is in Merging's closed userspace daemon (the "Butler"), not in the GPL kernel module.
The kernel module's own limits are 64 channels per card, 64 channels per RTP stream and 64 Sources.
`aes67-linux-daemon` replaces the Butler and accepts up to 64 channels per Source and Source ids 0 to 63; its README reports a 64-channel configuration tested on a Celeron N4020 mini PC and 24 channels on a NanoPi NEO2.
So 14 mono Sources (7.1.6) or 16 (9.1.6) are inside the supported envelope.

## Requirements

- Linux with kernel headers for the running kernel.
  Install the package that follows kernel updates, not just the one for today's kernel: `linux-headers-amd64` or `linux-headers-arm64` on Debian, `linux-headers-generic` on Ubuntu, `linux-headers-rpi-v8` (Pi 3 and 4) or `linux-headers-rpi-2712` (Pi 5) on 64-bit Raspberry Pi OS.
  Without headers for the new kernel, DKMS cannot rebuild the module.
  Upstream states kernel 4.10 or later.
- `dkms`, plus `openssl` and `mokutil` if Secure Boot is on.
- Kernel options `NETFILTER`, `HIGH_RES_TIMERS`, `NETLINK`.
- A PTPv2 grandmaster on the same network, default profile, domain 0 unless you change `ptp_domain`.
  The card neither plays nor sends until its PTP slave reports `locked`.
- A switch with IGMP snooping is recommended so each mono stream only reaches the receivers that joined it.

## Build and install

```sh
git clone --recurse-submodules <this repo>
cd AOImmersive/third_party/aes67-linux-daemon

./debian-packages.sh        # build dependencies (Debian / Ubuntu)
./build.sh                  # selects the module version, builds the daemon and the web UI

sudo apt install dkms openssl mokutil
sudo ../../driver/install-dkms.sh   # builds and installs the kernel module

cd systemd
sudo ./install.sh           # installs the daemon, its user and aes67-daemon.service
```

Then install this repo's configuration:

```sh
cd AOImmersive
sudo install -m 644 driver/daemon.conf.example /etc/daemon.conf
sudo chown aes67-daemon /etc/daemon.conf
sudoedit /etc/daemon.conf   # set "interface_name" to your audio NIC

sudo install -D -m 755 driver/provision.sh /usr/local/lib/aoimmersive/provision.sh
sudo install -m 644 driver/ravenna-provision.service /etc/systemd/system/
echo 'RAVENNA_LAYOUT=9.1.6' | sudo tee /etc/default/ravenna-provision

cat driver/asound.conf.example | sudo tee -a /etc/asound.conf

sudo reboot                 # loads the module; or modprobe MergingRavennaALSA
sudo systemctl enable --now aes67-daemon ravenna-provision
```

## The kernel module and DKMS

The module is out-of-tree, so it has to be rebuilt for every new kernel.
Upstream has no DKMS packaging; `driver/install-dkms.sh` and `driver/dkms.conf` add it without changing the module.

The script copies the module source to `/usr/src/ravenna-alsa-<version>`, registers it with DKMS, builds and installs it, and sets it to load at boot.
From then on, DKMS rebuilds it whenever a kernel and its headers are installed.

```sh
dkms status ravenna-alsa                # which kernels it is built for
sudo driver/install-dkms.sh             # after updating the submodule; replaces the old version
sudo driver/install-dkms.sh --remove    # undo everything the script did
```

- **Run it after `build.sh`**, which selects the module version.
  `build.sh` also compiles the module in its own tree; that copy is not used, and an error there does not matter if `install-dkms.sh` succeeds.
- **Remove hand-installed copies.**
  If you ever ran `make modules_install`, the script lists the leftover files and stops, because the old copy could be loaded instead.
- **Secure Boot** refuses unsigned modules.
  DKMS signs the module with a key it generates; enrol that key once with `sudo mokutil --import /var/lib/dkms/mok.pub`, then confirm it on the screen shown at the next reboot.
  DKMS needs `openssl` to make the key; without it the module is installed unsigned, with only a line in the build output to say so.
  On Ubuntu, DKMS uses the system's own key instead, through the `shim-signed` package; install that first if `update-secureboot-policy` is missing, then enrol the key with `sudo update-secureboot-policy --enroll-key`.
- **If a rebuild fails** after a kernel update, the `ravenna` card is missing after the reboot.
  Boot the previous kernel, or run `install-dkms.sh` again after `build.sh` has fetched a newer module.

Tested in containers, building against each distribution's own kernel headers:

| Distribution | Kernel | Module 2.0 (the pin) | Module 2.4 (from `build.sh`) |
|---|---|---|---|
| Ubuntu 22.04 (arm64) | 5.15, 6.8 | builds | builds |
| Ubuntu 24.04 (arm64 and x86-64) | 6.8, 7.0 | builds | builds |
| Ubuntu development release (arm64) | 7.3 | fails (`strncpy` is gone) | builds |
| Raspberry Pi OS 13, 64-bit (Pi 3/4 and Pi 5 kernels) | 6.18 | builds | builds |
| Raspberry Pi OS 12, 64-bit (Pi 3/4 and Pi 5 kernels) | 6.12 | builds | builds, with the flag below |
| Debian 12 and 13 (arm64) | 6.1, 6.12 | builds | builds |
| Debian backports and unstable (arm64) | 7.3 | fails (`strncpy` is gone) | builds |

An automatic rebuild for a newly added kernel, replacing one version with another, keeping the old version when a new one fails to build, and removal were tested too.
The Raspberry Pi OS rows used Debian containers with Raspberry Pi's own kernel header packages, not a Pi.
Not tested: loading the module, 32-bit Raspberry Pi OS, and booting with Secure Boot on.

`dkms.conf` adds one compiler flag, `-include linux/build_bug.h`.
Module 2.4 leaves out an include that Raspberry Pi OS 12's kernel needs; the flag supplies it without patching the module.

Upstream's `build.sh` switches to clang for kernels 7.2 and later.
The DKMS build does not, because clang rejects the compiler flags of a kernel built with gcc, as Debian's 7.3 is; DKMS follows whichever compiler built the kernel.

## What `daemon.conf.example` changes from upstream

| Key | Value | Why |
|---|---|---|
| `rtp_mcast_base` | `239.69.1.10` | Source *i* defaults to `239.69.1.(10+i)`, the same groups `provision.sh` sets explicitly |
| `ptp_dscp` | `46` | EF for clock traffic |
| `tic_frame_size_at_1fs` | `48` | 1 ms base tick, matching 1 ms packets at 48 kHz |
| `sample_rate` | `48000` | The Atmos-array default; change it here for other rates |

Everything else is the upstream `systemd/daemon.conf`.

## Provisioning the mono streams

```sh
driver/provision.sh 9.1.6            # 16 mono Sources
driver/provision.sh 7.1.6            # 14 mono Sources
driver/provision.sh 6                # 6 mono Sources named ch01..ch06
driver/provision.sh --dry-run 9.1.6  # print the REST requests, send nothing
driver/provision.sh --remove 9.1.6   # delete them
```

For 9.1.6 this yields:

| ALSA channel | Label | Group |
|---|---|---|
| 0 | L | 239.69.1.10 |
| 1 | R | 239.69.1.11 |
| 2 | C | 239.69.1.12 |
| 3 | LFE | 239.69.1.13 |
| 4 | Lss | 239.69.1.14 |
| 5 | Rss | 239.69.1.15 |
| 6 | Lrs | 239.69.1.16 |
| 7 | Rrs | 239.69.1.17 |
| 8 | Lw | 239.69.1.18 |
| 9 | Rw | 239.69.1.19 |
| 10 | Ltf | 239.69.1.20 |
| 11 | Rtf | 239.69.1.21 |
| 12 | Ltm | 239.69.1.22 |
| 13 | Rtm | 239.69.1.23 |
| 14 | Ltr | 239.69.1.24 |
| 15 | Rtr | 239.69.1.25 |

7.1.6 is the same list without `Lw` / `Rw`, so the height channels move up to channels 8 to 13.

**The labels are names, not routing.**
Channel *i* of the ALSA device always feeds Source *i*.
Check the labels against the channel order your renderer or player really outputs, and set `RAVENNA_LABELS` if it differs.

Every stream is L24, 48 samples per packet (1 ms at 48 kHz), UDP port 5004, payload type 98, media DSCP 34 (AF41).
All of these are overridable; see `provision.sh --help`.
The daemon saves Sources to its status file, so provisioning survives restarts; the systemd unit simply re-asserts the layout at boot.

## Playing into it

```sh
speaker-test -D ravenna -r 48000 -c 16 -F S24_3LE -t sine
```

Use `ravenna` for bit-exact playback: the application must open the daemon's sample rate and one of the card's formats (`S16_LE`, `S24_LE`, `S24_3LE`, `S32_LE`).
`ravenna_convert` wraps it in ALSA's `plug` layer for applications that cannot match; that layer may convert format, channel count and sample rate, so it is not for critical listening.

The AOEther bridge recipes (Roon, UPnP, PipeWire) work unchanged with `ravenna` as the output device instead of a `snd-aloop` half.

## Clocking — what to expect

The card is clocked by the module's PTP slave.
The ALSA period tick and the RTP timestamps both derive from PTP time, so applications are paced by the network clock, and the SDP the daemon announces carries `a=mediaclk:direct=0` and the grandmaster identity.
All Sources are cut from the same tick, so a given sample has the same RTP timestamp in every mono stream.

One limitation is visible in the module source: its PTP slave timestamps packets with a kernel time counter when they are received.
It does not use the NIC's hardware PTP clock.
The talker's timing accuracy is therefore that of software timestamping.
For playback this matters less than it sounds, because a receiver that plays by RTP timestamp against its own PTP-disciplined clock does not take its sample clock from the talker's packet timing; the talker's error shows up as a small fixed latency offset, common to all channels.
It would matter if this host were also the grandmaster for hardware-timestamping receivers; use a separate grandmaster for that.

## Verification

Run these in order on the Linux host.

1. **PTP lock.**
   `curl -s http://127.0.0.1:8080/api/ptp/status` reports `"status": "locked"` and the grandmaster id you expect.
2. **Channel-count gate.**
   Provision 9.1.6, run the 16-channel `speaker-test` above, and check `curl -s http://127.0.0.1:8080/api/sources`.
   Expect 16 sources, `239.69.1.10` to `.25`, each `L24/48000/1`.
   If this fails at 16 channels but works at 8, that is the one case where a fork of the module would be needed; open an issue with the daemon log.
3. **One stream end to end.**
   Point `ravenna-rx` at one group (see [`mono-receiver.md`](mono-receiver.md)) and confirm the tone moves from speaker to speaker as `speaker-test` steps through channels.

## Limits

- PCM only in this setup.
  The module lists native DSD playback formats, but the daemon offers L16, L24 and AM824 codecs and nothing here has been tested with DSD.
  For DSD and DXD over Ravenna use AOEther's own talker ([`talker-alternative.md`](talker-alternative.md)).
- One sample rate at a time, set in the daemon configuration.
- IPv4 only.
- The REST API and web UI on port 8080 have no authentication or TLS.
  Keep them off untrusted networks.
- No Milan / AVTP.
  This is the Ravenna / AES67 side only; AOEther's talker covers Milan.
