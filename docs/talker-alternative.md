<!--
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
-->
# Alternative: AOEther's talker instead of the kernel module

The same mono-per-channel broadcast can be produced with no kernel module, using the AOEther talker and the in-tree `snd-aloop` loopback.
Use this when you cannot load an out-of-tree module (Secure Boot, an immutable distro), or when you need DXD or DSD-over-DoP, which the kernel-module path does not cover.

```sh
sudo modprobe snd-aloop

# Applications play into hw:Loopback,0,0; the talker captures the other half.
sudo ./build/talker --iface eno1 \
    --transport rtp \
    --source alsa --capture hw:Loopback,1,0 \
    --channels 16 --rate 48000 \
    --channels-per-stream 1 \
    --dest-ip 239.69.1.10 --port 5004 \
    --announce-sap --ptp \
    --session-name "AOEther 9.1.6"
```

`--channels-per-stream 1` splits the 16-channel input into 16 mono substreams and increments the last octet of `--dest-ip` per substream, giving the same `239.69.1.10` to `.25` layout as `driver/provision.sh 9.1.6`.
All substreams share one RTP timestamp domain, so the mono receivers in [`mono-receiver.md`](mono-receiver.md) work with either source.

## How it differs from the kernel-module driver

| | Kernel module + daemon | AOEther talker over `snd-aloop` |
|---|---|---|
| Kernel | Out-of-tree module, rebuilt per kernel | Stock kernel |
| What paces applications | The module's PTP slave, directly | The loopback's kernel timer; follows PTP only if `phc2sys` disciplines the system clock |
| PTP | Built-in software-timestamped slave | `ptp4l` + `phc2sys`, hardware timestamping where the NIC supports it |
| Announcement | One SAP session per mono stream | One SAP session with a bundled SDP (`a=group:LS`, one `m=` section per stream) |
| Formats | PCM up to the daemon's configured rate | PCM, DXD, DSD-over-DoP |
| Extra buffering | None | One loopback ring |

Either way, each `ravenna-rx` is given its group explicitly (`--group 239.69.1.N --channels 1`), so the announcement difference does not affect it.

The PTP prerequisites for `--ptp` are in AOEther's `docs/ptp-setup.md`, and the talker's AES67 options are in AOEther's `docs/recipe-aes67.md`.
