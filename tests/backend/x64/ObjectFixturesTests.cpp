#include "ObjectFixturesTest.hpp"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <utility>

#include "backend/x64/Assembler.hpp"
#include "backend/x64/Bytes.hpp"
#include "backend/x64/FunctionIr.hpp"
#include "backend/x64/Object.hpp"
#include "backend/x64/Registers.hpp"
#include "backend/x64/Sink.hpp"
#include "ir/Builder.hpp"

namespace Agni::x64 {

using Lowering::BinOp;
using Lowering::Callee;
using Lowering::Init;
using Lowering::IrType;
using Lowering::IrTypes;
using Lowering::Ref;

// Manufacture a reciprocal backedge without exposing a test-only sink API.
struct PhiTestPeer {
  static void AddEdge(FastX64Sink& sink, const std::string& pred_label,
                      const std::string& succ_label, Ref dest_phi, Ref src,
                      IrType type) {
    const uint32_t pred = sink.GetOrCreateBlock(pred_label);
    const uint32_t succ = sink.GetOrCreateBlock(succ_label);
    const uint64_t edge_key = (static_cast<uint64_t>(pred) << 32U) | succ;
    sink.cur_.phi_copies[edge_key].push_back(
        PhiEdgeCopy{DecodeIdx(dest_phi), src, type});
  }
};

FastObjTestResult FastX64SelftestObjects() {
  auto build = [](bool is_windows) {
    ObjBuilder obj;
    const uint32_t text = obj.AddSection(".text", ObjSectionKind::kText, 16);
    const uint32_t rdata = obj.AddSection(".rdata", ObjSectionKind::kRData, 8);
    const uint32_t rdata_vtab =
        obj.AddSection(".rdata$vtab", ObjSectionKind::kRData, 8);
    const uint32_t data = obj.AddSection(".data", ObjSectionKind::kData, 8);
    const uint32_t bss = obj.AddSection(".bss", ObjSectionKind::kBss, 8);

    // Minimal function referencing local `.rdata`, foreign data via GOT
    // (ELF64), calling `ext_helper`, and returning 42.
    X64Asm a;
    a.Push(kRbp);
    a.MovR64R64(kRbp, kRsp);
    a.SubR64Imm32(kRsp, 32);
    a.LeaRipSym(kRax, "msg_ro");
    if (!is_windows) {
      a.MovGotSym(kRcx, "ext_global");
    }
    a.CallSym("ext_helper");
    a.MovImm64(kRax, 42);
    a.MovR64R64(kRsp, kRbp);
    a.Pop(kRbp);
    a.Ret();

    obj.sections[text].data = a.Code();
    obj.sections[text].relocs = a.Relocs();
    auto require_ok = [](const auto& res) {
      if (!res) {
        std::fprintf(stderr, "object_fixtures_test: %s\n", res.error().c_str());
        std::abort();
      }
    };
    require_ok(obj.AddSymbol("fast_test_fn", text, 0,
                             static_cast<uint32_t>(a.Code().size()),
                             ObjLinkage::kExternal, true));

    const std::string msg = "hello";
    obj.sections[rdata].data.assign(msg.begin(), msg.end());
    obj.sections[rdata].data.push_back(0);
    require_ok(obj.AddSymbol("msg_ro", rdata, 0,
                             static_cast<uint32_t>(msg.size() + 1),
                             ObjLinkage::kLocal, false));

    // Relocated RData section: must map to `.data.rel.ro.vtab` with SHF_WRITE
    // on ELF64.
    AppendLe64(obj.sections[rdata_vtab].data, 0);
    obj.sections[rdata_vtab].relocs.push_back(
        ObjReloc{0, "fast_test_fn", 0, ObjRelocKind::kAddr64});
    require_ok(
        obj.AddSymbol("vtab_ro", rdata_vtab, 0, 8, ObjLinkage::kLocal, false));

    AppendLe64(obj.sections[data].data, 0);
    obj.sections[data].relocs.push_back(
        ObjReloc{0, "fast_test_fn", 0, ObjRelocKind::kAddr64});
    require_ok(
        obj.AddSymbol("fn_ptr_global", data, 0, 8, ObjLinkage::kHidden, false));

    obj.sections[bss].bss_size = 16;
    require_ok(
        obj.AddSymbol("zero_buf", bss, 0, 16, ObjLinkage::kHidden, false));

    // COMDAT function (with a call reloc so `.rela.text.comdat_fn` joins
    // `SHT_GROUP` with SHF_GROUP)
    const uint32_t comdat_sec = obj.AddSection(
        ".text$comdat_fn", ObjSectionKind::kText, 16, true, "comdat_fn");
    X64Asm ca;
    ca.Push(kRbp);
    ca.MovR64R64(kRbp, kRsp);
    ca.SubR64Imm32(kRsp, 32);
    ca.CallSym("ext_helper");
    ca.MovR64R64(kRsp, kRbp);
    ca.Pop(kRbp);
    ca.Ret();
    obj.sections[comdat_sec].data = ca.Code();
    obj.sections[comdat_sec].relocs = ca.Relocs();
    require_ok(obj.AddSymbol("comdat_fn", comdat_sec, 0,
                             static_cast<uint32_t>(ca.Code().size()),
                             ObjLinkage::kLinkOnceOdr, true));

    auto emitted = is_windows ? obj.EmitCoff() : obj.EmitElf64();
    require_ok(emitted);
    return std::move(*emitted);
  };

  // Exercise ELF64 PIC visibility policy through FastX64Sink:
  // default-visibility defined symbol (`ext_def_g`) MUST use
  // `R_X86_64_REX_GOTPCRELX` (42), while local defined symbol
  // (`loc_def_g`) MUST use `R_X86_64_PC32` (2).
  auto build_pic_vis_elf = []() {
    IrTypes types;
    FastX64Sink sink(types, false);
    Init init_z;
    init_z.kind = Init::Kind::Integer;
    init_z.text = "7";
    const Ref ext_g = sink.global("@ext_def_g", "global", types.i64(), init_z);
    const Ref loc_g =
        sink.global("@loc_def_g", "internal global", types.i64(), init_z);
    Callee c;
    c.name = "pic_vis_fn";
    c.result = types.i64();
    sink.define("external", c, {}, {});
    sink.open("pic_vis_fn", types.i64());
    const Ref a = sink.load(types.i64(), ext_g);
    const Ref b = sink.load(types.i64(), loc_g);
    const Ref sum = sink.binary(BinOp::Add, types.i64(), a, b);
    sink.ret(types.i64(), sum);
    sink.close();
    return sink.EmitObjectBytes();
  };

  // Exercise parallel-safe PHI edge copies through FastX64Sink (both a
  // write-before-read chain
  // `%p1 <- %a; %p2 <- %p1` and a 2-PHI swap cycle `%p1 <- %p2; %p2 <- %p1`).
  auto build_phi_swap = [](bool is_windows, bool& saw_staging_growth) {
    auto emit_case = [&](bool with_cycle) {
      IrTypes types;
      FastX64Sink sink(types, is_windows);
      Callee c;
      c.name = "phi_swap_test";
      c.result = types.i64();
      c.params = {types.i64(), types.i64(), types.i1()};
      sink.define("external", c, {{{}, "%a"}, {{}, "%b"}, {{}, "%cond"}}, {});
      sink.open("phi_swap_test", types.i64());
      const Ref a_ref = sink.parameter("%a");
      const Ref b_ref = sink.parameter("%b");
      const Ref cond_ref = sink.parameter("%cond");
      sink.br("loop");
      sink.begin("loop");
      // Create two PHI slots; in `with_cycle`, the backedge swaps p1 <-> p2 in
      // parallel.
      const Ref p1 = sink.phi(types.i64(), {{a_ref, "entry"}});
      const Ref p2 = sink.phi(types.i64(), {{b_ref, "entry"}, {p1, "loop"}});
      if (with_cycle) {
        // Inject the reciprocal backedge `%p1 <- %p2` on edge `loop -> loop` to
        // form an exact 2-PHI swap cycle `[%p2 <- %p1, %p1 <- %p2]` and a chain
        // `[%p1 <- %p2, %p2 <- %p1]`.
        PhiTestPeer::AddEdge(sink, "loop", "loop", p1, p2, types.i64());
      }
      sink.cond_br(cond_ref, "loop", "done");
      sink.begin("done");
      const Ref diff = sink.binary(BinOp::Sub, types.i64(), p1, p2);
      sink.ret(types.i64(), diff);
      sink.close();
      return sink.EmitObjectBytes();
    };
    const std::string plain = emit_case(false);
    const std::string cycled = emit_case(true);
    // The swap cycle adds both the reciprocal copy and the temp staging copy,
    // so it must strictly increase the emitted `.text` size relative to the
    // single-copy edge.
    saw_staging_growth = cycled.size() > plain.size();
    return cycled;
  };

  auto build_debug_lines = [](bool is_windows) {
    IrTypes types;
    FastX64Sink sink(types, is_windows, true);
    sink.debug_file("pkg", "demo.agni");
    Callee c;
    c.name = "crux_fn_demo$calc";
    c.result = types.i64();
    c.params = {types.i64()};
    sink.define("external", c, {{{}, "%x"}}, {});
    sink.open("crux_fn_demo$calc", types.i64());
    sink.debug_function("calc", c.name, 10, {});
    sink.location(11, 5);
    const Ref x = sink.parameter("%x");
    const Ref one = sink.integer(types.i64(), "1");
    const Ref sum = sink.binary(BinOp::Add, types.i64(), x, one);
    sink.location(12, 5);
    sink.ret(types.i64(), sum);
    sink.close();
    return sink.EmitObjectBytes();
  };

  auto build_large_sections = [](bool is_windows) {
    ObjBuilder obj;
    // 33000 functions * 2 sections (.text$fn + associative .pdata on Win, or
    // 65400 .text$fn on ELF) crosses both COFF 65279 (BigObj) and ELF64 0xFF00
    // (e_shnum=0 / SHN_XINDEX) limits.
    const uint32_t count = is_windows ? 33000U : 65400U;
    for (uint32_t i = 0; i < count; ++i) {
      const std::string sym = "f" + std::to_string(i);
      const uint32_t tsec = obj.AddSection(
          ".text$" + sym, ObjSectionKind::kText, 16, is_windows,
          is_windows ? sym : std::string{}, 0, is_windows ? 1U : 0U);
      obj.sections[tsec].data.push_back(0xC3U);  // ret
      if (const auto sym_res =
              obj.AddSymbol(sym, tsec, 0, 1, ObjLinkage::kExternal, true);
          !sym_res) {
        std::fprintf(stderr, "object_fixtures_test: %s\n",
                     sym_res.error().c_str());
        std::abort();
      }
      if (is_windows) {
        const uint32_t psec = obj.AddSection(".pdata", ObjSectionKind::kRData,
                                             4, false, {}, tsec + 1U);
        obj.sections[psec].data.resize(12U, 0U);
      }
    }
    auto emitted = is_windows ? obj.EmitCoff() : obj.EmitElf64();
    if (!emitted) {
      std::fprintf(stderr, "object_fixtures_test: %s\n",
                   emitted.error().c_str());
      std::abort();
    }
    return std::move(*emitted);
  };

  bool staged_win = false, staged_elf = false;
  std::string phi_coff = build_phi_swap(true, staged_win);
  std::string phi_elf = build_phi_swap(false, staged_elf);
  return FastObjTestResult{build(true),
                           build(false),
                           staged_win && staged_elf,
                           std::move(phi_coff),
                           std::move(phi_elf),
                           build_pic_vis_elf(),
                           build_debug_lines(true),
                           build_debug_lines(false),
                           build_large_sections(true),
                           build_large_sections(false)};
}

}  // namespace Agni::x64
