<!--
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
GPLv3.0 License (https://www.gnu.org/licenses/gpl-3.0.html)
-->
# Tier 2 — reference mono receiver (i.MX 8M Plus, PTP-slaved audio clock)

One of these per speaker.
This is the mono form of AOEther's M11 "Path C" endpoint: the DAC's sample clock is derived from the network's PTP clock instead of a local free-running oscillator, so speakers stay in phase indefinitely instead of only starting in phase.

Read AOEther's `docs/recipe-milan-pathc.md` first.
It explains the clock chain and which links are mainline; this document only adds what is specific to a mono build and names parts.

**Status: an earlier paper design, no longer the plan.**
The Tier 2 prototype is being designed around other parts than the ones named here, and this document will be replaced when that design can be described.
What stays true is the principle, a DAC clock that follows the network's time so that the samples are left untouched, and what `ravenna-rx` does for it: see "The clock loop" below, and "Steering the DAC clock" in [`../../docs/receiver.md`](../../docs/receiver.md) for the clock parts the receiver can steer.
Part and driver facts below were checked against vendor datasheets and the mainline kernel in December 2026.
Nothing was assembled from this design, and the clock-steering code has never been run against the real part.
Do not buy parts from this document.

## Block diagram

```
 PTPv2 grandmaster ── Ethernet ──▶ ┌──────────────────────────────────────┐
 Ravenna driver ── mono RTP ─────▶ │ Toradex Verdin iMX8M Plus            │
                                   │                                      │
                                   │  ENET_QOS MAC ── PTP clock           │
                                   │       │  ptp4l, phc2sys → CLOCK_TAI  │
                                   │       ▼                              │
                                   │  ravenna-rx --sync clock             │
                                   │   measures playout against PTP time, │
                                   │   servo → rate correction in ppm ────┼── I2C ──┐
                                   │       │ samples, untouched           │         │
                                   │       ▼                              │         │
                                   │  SAI1 (I2S, clock consumer)          │         │
                                   └───┬──────────────▲───────────────────┘         │
                                  DATA │    BCLK, LRCK │                             ▼
                                       │               │        ┌──────────────────────────────┐
                                       │               ├────────┤ Si5345, free-running on its  │
                                       │               │        │ own crystal; one fractional  │
                                       │               │        │ divider, steered over I2C    │
                                       │               │        └──────────────┬───────────────┘
                                       ▼               ▼          SCK 24.576 MHz │
                        ┌────────────────────────────────────────────────────────▼──┐
                        │ PCM1794A, pin-strapped MONO mode                          │
                        └──────────────┬────────────────────────────────────────────┘
                              balanced current output
                                       ▼
                        I/V + output stage ──▶ active speaker / power amp
```

## Bill of materials (per speaker)

| Block | Part | Why this part | Linux support |
|---|---|---|---|
| Compute | **Toradex Verdin iMX8M Plus** module on a Verdin carrier board | The on-module Ethernet PHY (KSZ9131) is wired to **ENET_QOS**, the MAC with the PTP hardware clock. I2S_1 (SAI1) is on the module connector with a dedicated MCLK pin: SODIMM 38 MCLK, 30 BCLK, 32 SYNC, 34 data out. | Mainline device tree (`imx8mp-verdin.dtsi`); ENET_QOS via `stmmac` / `dwmac-imx`; SAI via `fsl_sai`. |
| Audio clock | **Skyworks Si5345**, on the **Si5345-D-EVB** evaluation board for a first build | Generates the system, bit and frame clocks from its own crystal (48–54 MHz recommended, carried by the evaluation board). Its output dividers can be re-tuned over I2C while running, in steps far below a part per billion, which is how the receiver steers it. Covers both the 24.576 and 22.5792 MHz families. | None used. The mainline `clk-si5341` driver (compatible `silabs,si5345`) exists but must not claim the device; see "Clock wiring". |
| DAC | **TI PCM1794A** on a DAC board that includes its current-to-voltage output stage | Has a pin-selected **mono mode**: one chip plays one channel through both of its differential outputs, specified at 132 dB signal-to-noise against 129 dB in stereo. Configured entirely by pins; no I2C or SPI. Listed as active by TI. | No codec driver, and none is needed: it has no registers. Use a generic machine driver with a dummy codec, as AOEther's Path C recipe describes for the ES9038Q2M. |
| Output | An active speaker or analog-input power amplifier | Builder's choice; it does not affect the clock design. | — |
| Network | A managed AVB/TSN switch for the Milan-grade bar | See AOEther's `docs/design.md` §M11. | — |

Confirm that your carrier board brings I2S_1 to a header before buying it; this was verified for the module connector, not for any particular carrier.

### PCM1794A strapping for mono

| Pins (MONO, CHSL, FMT1, FMT0) | Mode |
|---|---|
| 1 0 0 0 | I2S, mono, plays the left slot |
| 1 1 0 0 | I2S, mono, plays the right slot |

Strap it for the left slot and have the SoC send the mono signal in the left slot of a stereo I2S frame.
The same ALSA arrangement as Tier 1 (one channel copied to both slots) makes the choice of slot irrelevant.

A fixed 24.576 MHz system clock covers 48, 96 and 192 kHz (512, 256 and 128 times the sample rate).
22.5792 MHz does the same for the 44.1 kHz family.
The part does not accept 512 or 768 times the sample rate at 192 kHz, so do not raise the clock.

## Clock wiring

The Si5345 generates every clock the DAC sees, and the receiver steers it.
This replaces the earlier wiring in this document, where the SoC made the clocks and the Si5345 only cleaned one of them: steering a cleaner that sits on the system clock alone would pull that clock away from the bit and frame clocks.

- The Si5345 free-runs on its own crystal.
  It needs no input clock.
- One of its fractional dividers (called N0 here) produces 49.152 MHz for the 48 kHz family.
  Three outputs take that through their integer dividers:

  | Output | Divide by | Frequency | Goes to |
  |---|---|---|---|
  | System clock (SCK) | 2 | 24.576 MHz | DAC |
  | Bit clock (BCLK) | 16 | 3.072 MHz | DAC and SAI1 |
  | Frame clock (LRCK) | 1024 | 48 kHz | DAC and SAI1 |

- SAI1 runs as bit-clock and frame-clock consumer and supplies only the data.
  The `fsl_sai` driver supports consumer mode.
- `ravenna-rx --sync clock --si5345 /dev/i2c-N,0x68,0` rewrites N0's numerator about ten times a second.
  All three outputs move together, because they share the divider.

What the datasheet and reference manual establish (Si5345/44/42 Rev. D):

- A divider's numerator can be rewritten while running, and the output frequency "will change without any glitches"; this works in free-run mode.
- With the divider values left-shifted, one numerator step is about 0.016 ppb for a divide-by-30 plan.
  The receiver does the shifting itself at start.
- Outputs range from 100 Hz to 250 MHz in LVCMOS, so a 48 kHz frame clock is in range.
- Output dividers are even integers from 2 upward, which is why the shared divider runs at twice the system clock.
- Output dividers are reset to a known state at power-up or hard reset, giving "consistent and repeatable phase alignment across all output drivers".
- The manual's own advice for this use is to configure the divider as fractional from the start, and it points to Skyworks application note AN858, "DCO Applications with the Si5345/44/42".
  That note has not been read for this document.

What is not established, and needs a scope:

- **The edge relationship between BCLK and LRCK.**
  I2S wants the frame clock to change on the falling bit-clock edge.
  Aligned rising edges may need one output inverted; this document does not give a verified setting.
- **Jitter with the divider in fractional mode.**
  Steering needs the divider fractional and moving.
  Whether that costs any jitter against a fixed integer divider has not been checked in the datasheet or measured.
- **The configuration image.**
  A ClockBuilder Pro project with N0 fractional and the three outputs above has not been generated or tried.
- **Other sample rates.**
  Each rate family needs its own divider plan; the receiver steers whatever plan is loaded but does not switch plans.

The device must not be claimed by the kernel's `clk-si5341` driver, which keeps its own record of the register page.
Program the part from its non-volatile memory or a ClockBuilder export, leave it out of the device tree, and describe its outputs to the kernel as fixed clocks.
`ravenna-rx` refuses to start if a kernel driver owns the address.

An illustrative device-tree fragment.
Check every line against your module's device tree; it is not copy-paste.

```dts
/* ILLUSTRATIVE. Verdin I2S_1 is SAI1. The Si5345 is not in the tree. */
&sai1 {
    /* Bit and frame clocks come from the Si5345; the SAI follows them.
     * In the sound card's dai-link, make the codec side the clock provider
     * (bitclock-master / frame-master pointing at the codec node). */
    status = "okay";
};
```

## The clock loop

The loop that keeps this endpoint on PTP time is in `ravenna-rx` and is the same one Tier 1 uses; only its last stage differs.

1. **Measurement.**
   About a thousand times a second the receiver compares when the next sample will reach the DAC with when its timestamp says it should.
2. **Control.**
   A slow servo turns the readings into a rate correction in parts per million.
3. **Correction.**
   In Tier 1 the correction is applied to the samples by interpolation.
   Here it is written to the Si5345, so the DAC's own clock moves and the samples are not touched.

Steps 1 and 2 are tested as algorithms.
Step 3's register arithmetic and I2C traffic are tested against a simulated register map (`cd receiver && make check`), following the reference manual.
**It has never been run against a real Si5345.**

Until the hardware is proven, this tier can run exactly like Tier 1: `--sync resample` holds phase in software with no clock steering at all.

DSD on this tier needs two further things that are not done: a DSD-capable DAC (the PCM1794A is PCM-only), and raw DSD output from the receiver, which today emits DSD only as DoP.

## Parts considered and not chosen

| Part | Reason |
|---|---|
| NXP i.MX 8M Plus EVK | Its expansion header carries only receive-side SAI5 signals for a microphone board. No SAI with MCLK, bit clock, frame clock and data out is on a header, so an external DAC means reworking the board at the on-board codec. |
| PHYTEC phyCORE-i.MX 8M Plus | The on-module PHY is on the FEC MAC, not ENET_QOS. ENET_QOS reaches the connector, but the carrier must supply its PHY. |
| Variscite VAR-SOM / DART-MX8M-PLUS | Usable, with two ordering conditions: the "EC" option puts the on-module PHY on ENET_QOS, and SAI3 MCLK is on the connector only without the "AC" on-module codec option. |
| AKM AK4497 | Its mono mode is register-only, and the mainline `ak4458` driver, which covers the AK4497, has no mono control. The original AK4497EQ is no longer in AKM's lineup; the AK4497S replaces it and its fit with the driver is unverified. |
| TI PCM1792A | The register-controlled sibling of the PCM1794A, with a mainline driver (`pcm179x`). A reasonable choice if you want software control; the pin-strapped part is simpler for a fixed mono endpoint. |
| TI PCM5102A / PCM5122 | Both have mainline drivers and are easy to obtain on small boards. Good for bring-up; lower specified performance than the PCM1794A, and no mono mode. |

## Verification

1. `ptp4l` on the ENET_QOS interface converges against the grandmaster (AOEther's `docs/ptp-setup.md`).
2. The DAC plays cleanly from `ravenna-rx`, as in Tier 1.
3. With a scope on the Si5345 output and a frequency counter referenced to the grandmaster: the cleaned clock is locked to the SoC's MCLK and stays locked through sample-rate changes.
4. With `--sync clock`: the receiver logs `locked`, and a frequency counter referenced to the grandmaster shows the system clock following the logged trim.
5. Two endpoints on one grandmaster, scoped on a click for several hours.
   Skew stays within one sample instead of growing at the Tier 1 rate.
