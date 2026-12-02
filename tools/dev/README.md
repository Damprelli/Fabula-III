# Development helpers

Most of these scripts take `image.bin`, the decrypted guest image at base
`0x82000000`; see [docs/TECHNICAL.md](../../docs/TECHNICAL.md). The Python
scripts need `capstone` (`pip install capstone`).

| Tool | Purpose |
|------|---------|
| `ppcdis.py <image.bin> <addr> [before] [after]` | Disassembles around a guest address. |
| `scan_ptrs.py <image.bin> generated/default/codegen.partition.json fable_3_manifest.toml [--emit]` | Lists code addresses stored in data sections (vtables, callback tables) that are not registered functions. `--emit` prints manifest entries. |
| `scan_code_ptrs.py <image.bin> generated/default/codegen.partition.json fable_3_manifest.toml [--emit]` | Same, for addresses built in code with `lis`+`addi`. |
| `check_switches.py <image.bin> generated/default [--emit]` | Finds jump tables the codegen could not resolve, for `fable3_switch_tables.toml`. |
| `shoot.ps1 -Tag name [-Seconds 180] [-Interval 20]` | Starts the game, saves a window screenshot every N seconds to `work/shots/<tag>/`, then closes it. |
| `rdcapture.ps1` | Takes a RenderDoc capture of the recomp, or of a reference emulator, for GPU comparisons. |
| `lldb_cmds.txt` | LLDB commands used to debug `fable_3.exe`. |

Check every scanner result in the disassembly before you add it to the manifest:

- Start addresses inside a parent function are not separate functions. These
  include SEH resume labels and jump tables.
- Kernel import thunks are not separate functions either.
