# Network Bit-Codec Example (`std::meta` + `const for`)

Demonstrates compile-time field iteration (`const for` over `meta::fields<T>()`), typed user annotations (`@net::Bits`, `@net::Quant`, `@net::Skip`, `@net::Since`), and custom serialization (`chunk::Chunk` palette + RLE encoding backed by `ChunkWire`).

## Build and run

From `examples/net_codec`, run the following commands in PowerShell.

```powershell
agni build main.agni -o net_codec.exe
.\net_codec.exe
```

On Linux, build with `agni build main.agni -o net_codec` and run `./net_codec`.

The file `main.agni` also defines `write_player_hand` alongside `net::write<PlayerState>` so the codegen equivalence test (`CompilerTests.test_ua3_net_codec_and_codegen_gate`) verifies identical O0 straight-line call sequences and identical O2 LLVM IR / machine disassembly.
