# Per-function COMDAT sections and dead-section elimination in `fast_x64`

> Status — implemented. Reviewed at `c26387f29`.

## Problem

`fast_x64` previously emitted `External`, `Hidden`, and `Local` functions into
one monolithic `.text` section per CGU (`Only` `LinkOnceOdr` used `.text$<sym>`).
When an executable called a small helper in a CGU (such as `Uuid.nil()`),
`/OPT:REF` on Windows and `--gc-sections` on Linux could not discard sibling
functions in the same `.text` section (such as `Uuid.new_v4()`), dragging
`os_random` and `bcrypt.dll` into the link (`Uuid.nil()` O0 = `1,230,336` bytes
on Windows x64).

## Design

See [fast x64 emission](fast-x64.md) for the backend entry points and object checks.

1. **Per-function sections (`src/backend/x64/sink.cc`).**
   - `FastX64Sink::EmitFunction` now places every function into its own `.text$<fn.name>`
     section at offset `0`.
   - On Windows COFF, every function section sets `IMAGE_SCN_LNK_COMDAT` with
     `IMAGE_COMDAT_SELECT_ANY` (`2`) for `LinkOnceOdr` or
     `IMAGE_COMDAT_SELECT_NODUPLICATES` (`1`) otherwise, plus associative `.pdata`
     and (under `--debug=lines`) associative `.debug$S` (`IMAGE_COMDAT_SELECT_ASSOCIATIVE`
     `5`) referencing the 1-based text section index.
   - On Linux ELF64, `LinkOnceOdr` emits `.text.<fn>` in an `SHT_GROUP` (`GRP_COMDAT`),
     while non-linkonce functions emit standalone `.text.<fn>` (`SHT_PROGBITS`)
     sections directly collected by `--gc-sections`. DWARF `.debug_ranges`,
     `.debug_line`, and `.debug_info` reference each function via its section
     symbol (`section_target`) so discarded sections resolve cleanly.
2. **Section count limits (> 65,279 / >= 0xFF00).**
   - `ObjBuilder::EmitCoff` emits standard 16-bit COFF when
     `sections.size() <= 65279`, keeping `write_std_bundle_archive` and
     `inspect_coff_object` compatible for typical CGUs, and automatically
     switches to **COFF BigObj** (`ANON_OBJECT_HEADER_BIGOBJ`, 32-bit
     `NumberOfSections`, 20-byte `IMAGE_SYMBOL_EX` / `IMAGE_AUX_SYMBOL_EX` with
     `HighNumber` for 32-bit associative section indices) above `65279`.
   - `ObjBuilder::EmitElf64` switches to extended ELF64 section numbering
     (`e_shnum == 0` -> section 0 `sh_size`, `e_shstrndx == SHN_XINDEX` -> section
     0 `sh_link`, and `SHT_SYMTAB_SHNDX`) when `elf_secs.size() >= 0xFF00`.
3. **Linker GC flags (`src/link/link_options.cc`, `src/main.cpp`).**
   - `DeadStripLinkArguments` appends `/OPT:REF` on Windows when `/DEBUG`
     could override earlier defaults or when omitted from captured flags, and
     appends `--gc-sections` on Linux when omitted from captured flags.

## Measurements (`Uuid.nil()`, Windows x64, `--opt-level=0`)

- Before L5.0: `1,230,336` bytes; PE imports `api-ms-win-core-synch-l1-2-0.dll`,
  `bcrypt.dll`, `KERNEL32.dll`.
- After L5.0: `189,952` bytes (both default and `--debug=lines`); PE imports
  `KERNEL32.dll` only (`0` `bcrypt.dll` imports); CodeView PDB lines preserved
  for reached functions.
