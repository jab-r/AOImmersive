<!--
Copyright (c) 2026 Jonathan Borden <jonathan@loxation.com>
ALL RIGHTS RESERVED
-->
# Tier 2 — reference mono receiver (i.MX 8M Plus, PTP-slaved audio clock)

One of these per speaker.
This is the mono form of AOEther's M11 "Path C" endpoint: the DAC's sample clock is derived from the network's PTP clock instead of a local free-running oscillator, so speakers stay in phase indefinitely instead of only starting in phase.

Read AOEther's `docs/recipe-milan-pathc.md` first.
It explains the clock chain and which links are mainline; this document only adds what is specific to a mono build and names parts.

**Status: a paper design.**
Part and driver facts were checked against vendor datasheets and the mainline kernel in December 2026.
Nothing has been assembled, and one link in the chain is not written yet (see "The open link").
Do not buy parts expecting a finished recipe.

## Block diagram

```
 PTPv2 grandmaster ── Ethernet ──▶ ┌──────────────────────────────────────┐
 Ravenna driver ── mono RTP ─────▶ │ Toradex Verdin iMX8M Plus            │
                                   │                                      │
                                   │  ENET_QOS MAC ── PTP clock           │
                                   │       │  ptp4l, phc2sys → CLOCK_TAI  │
                                   │       │                              │
                                   │       ▼   ┌── servo: NOT WRITTEN ──┐ │
                                   │  measure audio clock vs PTP, steer │ │
                                   │       │   └────────────────────────┘ │
                                   │       ▼                              │
                                   │  Audio PLL (fractional-N)            │
                                   │       │                              │
                                   │  SAI1 (I2S master)                   │
                                   └───┬───────────┬──────────────────────┘
                              MCLK 24.576 MHz     BCLK, LRCK, DATA
                                       ▼           │
                        ┌──────────────────────┐   │
                        │ Si5345 jitter cleaner │   │
                        │ own crystal reference │   │
                        └──────────┬───────────┘   │
                          clean 24.576 MHz (SCK)    │
                                   ▼               ▼
                        ┌──────────────────────────────────┐
                        │ PCM1794A, pin-strapped MONO mode  │
                        └──────────────┬───────────────────┘
                              balanced current output
                                       ▼
                        I/V + output stage ──▶ active speaker / power amp
```

## Bill of materials (per speaker)

| Block | Part | Why this part | Linux support |
|---|---|---|---|
| Compute | **Toradex Verdin iMX8M Plus** module on a Verdin carrier board | The on-module Ethernet PHY (KSZ9131) is wired to **ENET_QOS**, the MAC with the PTP hardware clock. I2S_1 (SAI1) is on the module connector with a dedicated MCLK pin: SODIMM 38 MCLK, 30 BCLK, 32 SYNC, 34 data out. | Mainline device tree (`imx8mp-verdin.dtsi`); ENET_QOS via `stmmac` / `dwmac-imx`; SAI via `fsl_sai`. |
| Clock cleaner | **Skyworks Si5345**, on the **Si5345-D-EVB** evaluation board for a first build | Accepts an LVCMOS input from 8 kHz to 250 MHz, so a 24.576 MHz MCLK is in range. Loop bandwidth selectable from 0.1 Hz to 4 kHz. Outputs both the 24.576 and 22.5792 MHz families. Needs its own crystal (48–54 MHz recommended), which the evaluation board carries. | Mainline `clk-si5341` (compatible `silabs,si5345`). Configure with a ClockBuilder Pro image; do not expect the driver to set the loop bandwidth. |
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

Recommended for a first build:

- SAI1 is the I2S master and drives MCLK out.
  This is the configuration mainline supports directly (`fsl,sai-mclk-direction-output`).
- MCLK goes to the Si5345 input; the Si5345's cleaned output goes to the PCM1794A system-clock pin.
- BCLK, LRCK and data go straight from the SoC to the DAC.

The DAC then converts on the cleaned clock, while the bit and frame clocks come from the same PLL before cleaning.
They are frequency-locked to the system clock by construction, but their phase relative to it wanders within the cleaner's loop.
Whether the PCM1794A is content with that over long sessions is a thing to verify on the bench, not an established fact.

Two alternatives, and why they are not the starting point:

- **SAI as bit-clock and frame-clock consumer**, with those clocks generated on the cleaner side.
  The `fsl_sai` driver supports consumer mode, and this gives the DAC a fully clean set of clocks.
  It needs a divider design that produces correctly phased bit and frame clocks, which this document does not provide.
- **Feeding the cleaned clock back into the SAI's MCLK pin** with the SAI still master.
  The SoC hardware can select the pad as a clock source, but mainline's i.MX 8M Plus device tree does not wire that input, and no mainline board does it.
  Avoid it unless you are prepared to do the clock-tree work.

An illustrative device-tree fragment for the recommended wiring.
Check every line against your module's device tree; it is not copy-paste.

```dts
/* ILLUSTRATIVE. Verdin I2S_1 is SAI1. */
&sai1 {
    assigned-clocks = <&clk IMX8MP_CLK_SAI1>;
    assigned-clock-parents = <&clk IMX8MP_AUDIO_PLL1_OUT>;   /* 48 kHz family */
    assigned-clock-rates = <24576000>;
    fsl,sai-mclk-direction-output;
    status = "okay";
};
```

## The open link

Everything in the diagram exists except the servo box: the code that measures the audio clock against PTP time and steers it.
Mainline Linux exposes the PTP clock and a tunable audio PLL separately and does not connect them.
This is the gap tracked in AOEther issue #29, and it applies to this design unchanged.

Until it is closed, run this tier the way Tier 1 runs: leave the receiver's default `--sync resample` on, which holds phase in software.
Switch to `--sync none` once the servo steers the DAC clock.

The pieces needed:

1. **Measurement** of the audio clock against PTP time.
   NXP's out-of-tree GenAVB stack does this with an on-chip timer capture.
   An alternative that needs no kernel code is to compare the rate at which ALSA consumes samples against `CLOCK_TAI`; its noise floor is unmeasured.
2. **A control loop** turning that error into a frequency correction.
3. **An actuator.**
   Steering the audio PLL means calling `clk_set_rate()`, which only kernel code can do, so it needs a small out-of-tree driver or control.
   Steering the Si5345 itself from userspace over I2C would avoid that; whether it supports fine enough frequency steps at runtime has not been checked.

The cleaner's loop bandwidth interacts with this loop: it must be narrow enough to remove the PLL's jitter and wide enough to follow the servo's corrections.
No values have been chosen.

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
4. Once the servo exists: two endpoints on one grandmaster, scoped on a click for several hours.
   Skew stays within one sample instead of growing at the Tier 1 rate.
