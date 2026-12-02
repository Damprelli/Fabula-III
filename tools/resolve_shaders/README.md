# Resolve shaders ported from Xenia Canary 8db8b2e

`xenia-8db8b2e-rexglue-layout.patch` adapts two Xenia shader include files to
the ReXGlue SDK:

- `gpu/shaders/resolve.xesli`: `XeResolveGetInfo` reads the SDK's older
  constant bitfields:
  - `base_tiles` is 11 bits wide;
  - `fill_half_pixel_offset` is in bit 29 of the EDRAM info;
  - the EDRAM has a fixed 2048 tiles;
  - there is no PWL-gamma decode bit.
- `ui/shaders/xesl.xesli`: in HLSL, write-only byte buffers become typed
  `RWBuffer<uintN>`, because the SDK binds typed `R32*_UINT` UAVs of
  `dest_bpe_log2` size.

The disassembled constant unpacking matches the SDK's original shaders, and so
do the resource bindings (`cb0`, raw `t0`, typed `u0`). The compiled headers
are already part of `thirdparty/rexglue-sdk-fable3.patch`. See
[docs/TECHNICAL.md](../../docs/TECHNICAL.md#rebuilding-the-resolve-shaders) to
rebuild them.
