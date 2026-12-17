# snd-aloop

`aloop.c` is the loopback sound card from Linux 6.12, `sound/drivers/aloop.c`, GPL 2.0 or later.
Source: <https://github.com/torvalds/linux/blob/v6.12/sound/drivers/aloop.c>, SHA-256 of the original `02a63ec69c74d4ab5c2c090fea527db2a42de3c5a8111a84ab790ee10bf1945e`.

It is here because the same driver in kernels before 6.10 stops at 192 kHz.
This one goes to 768 kHz and also knows native DSD formats.

Two things are changed:

- `SNDRV_PCM_RATE_8000_768000`, which older kernels do not define, is `SNDRV_PCM_RATE_8000_192000`.
  The flags beside it, `SNDRV_PCM_RATE_CONTINUOUS` and `rate_max`, are what sets the limit, so 768 kHz still works.
- When a program had played its last sample, the original repeated up to 8 ms of what it had played half a second earlier, and could silence the last samples instead of what came after them (`copy_play_buf()`, marked "AOImmersive").
  Measured with `aplay` on 2026-12-17, in each of 18 tries.
  Kernels from 6.10 on use their own driver, where this is not corrected.

`sender/loopback/install.sh` builds and installs it.
