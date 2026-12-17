# Technical notes

> Since 0.8.5 the game runs on its own native runtime (`src/`): kernel/XAM,
> memory, XEX loader, XAudio2 + XMA, and a Direct3D 11 renderer with its own
> Xenos→HLSL shader translator, resolution scaling and FSR 3.1/XeSS (through a
> D3D12 interop bridge). Only `rexglue.exe` (codegen) is still used from the SDK.
> The diagram below is the old (≤0.6.3) layout, kept in `legacy-rex/`.

## How the build fits together

```
game/default.xex ──► rexglue codegen (fable_3_manifest.toml) ──► generated/*.cpp
                                                                      │
thirdparty/rexglue-sdk (himdo fork @ 22ef700 + rexglue-sdk-fable3.patch)
   ├─ rexruntime.dll   (kernel/XAM HLE, memory, threads)               │
   ├─ rexgpu-xenos.dll (Xenos GPU emulation on D3D12)                  ▼
   └─ rexglue.exe      (codegen tool)                ──────────►  fable_3.exe
```

`fable_3.exe` loads `default.xex` from `--game_data_root` at start-up to map the
guest image. The recompiled code replaces the PowerPC code, and the game's data
files are read from the same folder.

## Manifest (`fable_3_manifest.toml`)

The codegen analyzer finds functions from calls and from the `.pdata` table.
Some functions are reached only in other ways and must be listed by hand. Each
entry in the manifest has a comment that says why it is there. The groups are:

- **setjmp/longjmp**: these addresses are redirected to native
  implementations.
- **Tail-call-only targets**: functions reached only by `b`, never by `bl`.
- **Functions reached through data pointers**: vtable entries and callback
  tables in `.rdata` and `.data`, found by `tools/dev/scan_ptrs.py`.
- **Addresses built in code**: callbacks whose address is built with
  `lis`+`addi`, found by `tools/dev/scan_code_ptrs.py`. Two patterns hid these
  from the first scans:
  - The function starts right after a call to a function that never returns,
    such as the throw helper `0x822DE658`, instead of after a `blr` or `b`.
  - The `addi` sits more than 8 instructions after its `lis`. One case is the
    vtable-forwarding thunks at `0x82FA1D48..0x82FA1E28`, which the analyzer
    had merged into a single function.

When the game stops with `Call to invalid or unregistered function at guest
address X`, follow these steps:

1. Disassemble around the address with
   `python tools/dev/ppcdis.py <image.bin> X 8 24`.
2. Run the scanners again.
3. Add the entry to the manifest, with its size measured up to the next known
   function start.

`image.bin` is the decrypted, decompressed guest image (base `0x82000000`).
Fable 2 Recomp's `tools/xex_image.py` produces it from your `default.xex`
(`python xex_image.py game/default.xex work/f3_image.bin`, needs `pycryptodome`).

## SDK patch (`thirdparty/rexglue-sdk-fable3.patch`)

The patch is made against [himdo/rexglue-sdk](https://github.com/himdo/rexglue-sdk)
`22ef700ec173234a8ed69398a3c91bb0726218a3`.

**Kernel/XAM**

- `src/system/rexruntime.def`: exports for the 15 imports that Fable III uses
  and Fable II does not.
- XAM stubs that used to return `r3` (their first argument) now return a
  defined result: failure for Live/marketplace UI and background-download
  queries, and success for `XamBackgroundDownloadSetMode` and
  `NetDll_XnpLogonGetStatus`.

**GPU, aligned with Xenia Canary 8db8b2e.** Fable III showed black or
saturated static scenery, broken lightmaps and missing button prompts. These
were fixed by taking Xenia's code directly instead of patching symptoms:

- **DXBC shader translator** (`dxbc_translator*.cpp`): replaced wholesale with
  Xenia 8db8b2e's version, which brings many ALU precision fixes. 89 of the 91
  shaders in the intro used to translate differently from Xenia.
- **Integer texture fetches**: port of xenia-canary `d119505`, which scales
  textures with `num_format` integer by `FormatInfo` component bits
  (`texture_integer_scale_bits` system constant).
- **Resolve (EDRAM → texture copy)**: the full resolve shaders now pack each
  pixel according to `copy_dest_number` (signed/unsigned integer or fraction).
  `ResolveInfo::GetCopyShader` takes the raw-copy fast path only when the
  number format matches (`ColorResolveNumberFormatMatches`, from Xenia).
  - Fable III builds its DXT1 lightmap atlas by rendering block words to a
    `k_16_16` / `k_16_16_16_16` render target and resolving it as signed
    integers with `exp_bias` 10.
  - The old shaders saturated those values as fractions, which gave the
    black/white blocky lighting.
  - The shader sources are Xenia's, with the constant unpacking adapted to the
    SDK's older bitfield layout and typed destination UAVs. The source patch
    is in `tools/resolve_shaders/`.
- **Occlusion queries**: `include/rex/graphics/xenos_zpd_report.h` adds Xenia's
  fake ZPD counter model. Fable III's BEGIN and END reports use different
  addresses, which the fork's host queries cannot handle. With the fake
  counter, world-space button prompts stay visible. The thresholds are set in
  `config/fable_3.toml`.
- Xenia cvars that the translator reads were added: `mulsc_round_toward_zero`,
  `texture_point_snap` and `occlusion_query_full_counters`. All are off by
  default, as in Xenia.

## Rebuilding the resolve shaders

The compiled headers are already part of the SDK patch. To rebuild them, use
Xenia Canary's tree at `8db8b2e`:

1. Apply `tools/resolve_shaders/xenia-8db8b2e-rexglue-layout.patch` to Xenia's
   `src/xenia/gpu/shaders/resolve.xesli` and `src/xenia/ui/shaders/xesl.xesli`.
2. Compile each `resolve_full_{8,16,32,64,128}bpp.cs.xesl` with Xenia's
   `tools/build/compile_shader_dxbc.py`. This uses FXC from the Windows SDK and
   targets `cs_5_1`.
3. Copy the resulting `resolve_full_*_cs.h` files to
   `src/graphics/shaders/bytecode/d3d12_5_1/` in the SDK.

Only the unscaled variants are ported. The `_scaled` variants are used with
resolution scaling, which the SDK's older scaled-resolve memory layout does not
support with these shaders. Resolution scaling stays at 1x.

## Text (`tools/translation/`)

All of Fable III's text is in `data/language/<lang>/text/book.babel`. The file
layout is as follows:

- An index of `(string id, block tag, offset)` entries.
- Zlib-compressed blocks of length-prefixed UTF-16BE strings.
- A tail that is copied through unchanged.

`babel.py` reads and rewrites the file, and the round trip is byte-identical
for the text. The `ptbr_*` scripts extract unique strings, validate
placeholders and tags (`%1`, `%name%`, `<a_img>`, `\n`) and rebuild the file.
Since 0.8.5 pt-BR goes into the English slot (`en-uk`), which the game shows
with its default language, and still into the Russian slot (`ru-ru`, with the
English fonts swapped in for the missing accents), where up to 0.6.3 it was the
only slot. The ~490 English lines that have no Russian counterpart were translated too.
