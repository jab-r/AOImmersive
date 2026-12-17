# Apple Lossless decoder

The decoding half of https://github.com/macosforge/alac, commit `c38887c5c5e64a4b31108733bd79ca9b2496d987`, under the Apache License 2.0 in [`LICENSE`](LICENSE).
The sender's `m4a.cpp` uses it.

One change, in two places in `ALACDecoder.cpp` marked `AOImmersive`: a frame that claims more samples than the file's frame length is refused.
The original writes them past the end of its buffers.

The original can also read past the end of a damaged packet, and only knows x86 to be little-endian.
`m4a.cpp` pads what it passes in, and the builds define `TARGET_RT_LITTLE_ENDIAN`.
