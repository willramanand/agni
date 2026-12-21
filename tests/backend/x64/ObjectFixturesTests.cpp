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

namespace Agni::X64
{

using Lowering::BinOp;
using Lowering::Callee;
using Lowering::Init;
using Lowering::IrType;
using Lowering::IrTypes;
using Lowering::Ref;

// Manufacture a reciprocal backedge without exposing a test-only sink API.
struct PhiTestPeer
{
    static void AddEdge(FastX64Sink& sink, const std::string& predLabel, const std::string& succLabel, Ref destPhi,
                        Ref src, IrType type)
    {
        const uint32_t k_Pred = sink.GetOrCreateBlock(predLabel);
        const uint32_t k_Succ = sink.GetOrCreateBlock(succLabel);
        const uint64_t k_EdgeKey = (static_cast<uint64_t>(k_Pred) << 32U) | k_Succ;
        sink.m_Cur.m_PhiCopies[k_EdgeKey].push_back(PhiEdgeCopy{DecodeIdx(destPhi), src, type});
    }
};

auto FastX64SelftestObjects() -> FastObjTestResult
{
    const auto k_Build = [](bool isWindows)
    {
        ObjBuilder obj;
        const uint32_t k_Text = obj.AddSection(".text", ObjSectionKind::Text, 16);
        const uint32_t k_Rdata = obj.AddSection(".rdata", ObjSectionKind::RData, 8);
        const uint32_t k_RdataVtab = obj.AddSection(".rdata$vtab", ObjSectionKind::RData, 8);
        const uint32_t k_Data = obj.AddSection(".data", ObjSectionKind::Data, 8);
        const uint32_t k_Bss = obj.AddSection(".bss", ObjSectionKind::Bss, 8);

        // Minimal function referencing local `.rdata`, foreign data via GOT
        // (ELF64), calling `ext_helper`, and returning 42.
        X64Asm a;
        a.Push(Reg::Rbp);
        a.MovR64R64(Reg::Rbp, Reg::Rsp);
        a.SubR64Imm32(Reg::Rsp, 32);
        a.LeaRipSym(Reg::Rax, "msg_ro");
        if (!isWindows)
        {
            a.MovGotSym(Reg::Rcx, "ext_global");
        }
        a.CallSym("ext_helper");
        a.MovImm64(Reg::Rax, 42);
        a.MovR64R64(Reg::Rsp, Reg::Rbp);
        a.Pop(Reg::Rbp);
        a.Ret();

        obj.m_Sections[k_Text].m_Data = a.Code();
        obj.m_Sections[k_Text].m_Relocs = a.Relocs();
        const auto k_RequireOk = [](const auto& res)
        {
            if (!res)
            {
                std::fprintf(stderr, "object_fixtures_test: %s\n", res.error().c_str());
                std::abort();
            }
        };
        k_RequireOk(obj.AddSymbol("fast_test_fn", k_Text, 0, static_cast<uint32_t>(a.Code().size()),
                                  ObjLinkage::External, true));

        const std::string k_Msg = "hello";
        obj.m_Sections[k_Rdata].m_Data.assign(k_Msg.begin(), k_Msg.end());
        obj.m_Sections[k_Rdata].m_Data.push_back(0);
        k_RequireOk(
            obj.AddSymbol("msg_ro", k_Rdata, 0, static_cast<uint32_t>(k_Msg.size() + 1), ObjLinkage::Local, false));

        // Relocated RData section: must map to `.data.rel.ro.vtab` with SHF_WRITE
        // on ELF64.
        AppendLe64(obj.m_Sections[k_RdataVtab].m_Data, 0);
        obj.m_Sections[k_RdataVtab].m_Relocs.push_back(ObjReloc{0, "fast_test_fn", 0, ObjRelocKind::Addr64});
        k_RequireOk(obj.AddSymbol("vtab_ro", k_RdataVtab, 0, 8, ObjLinkage::Local, false));

        AppendLe64(obj.m_Sections[k_Data].m_Data, 0);
        obj.m_Sections[k_Data].m_Relocs.push_back(ObjReloc{0, "fast_test_fn", 0, ObjRelocKind::Addr64});
        k_RequireOk(obj.AddSymbol("fn_ptr_global", k_Data, 0, 8, ObjLinkage::Hidden, false));

        obj.m_Sections[k_Bss].m_BssSize = 16;
        k_RequireOk(obj.AddSymbol("zero_buf", k_Bss, 0, 16, ObjLinkage::Hidden, false));

        // COMDAT function (with a call reloc so `.rela.text.comdat_fn` joins
        // `SHT_GROUP` with SHF_GROUP)
        const uint32_t k_ComdatSec = obj.AddSection(".text$comdat_fn", ObjSectionKind::Text, 16, true, "comdat_fn");
        X64Asm ca;
        ca.Push(Reg::Rbp);
        ca.MovR64R64(Reg::Rbp, Reg::Rsp);
        ca.SubR64Imm32(Reg::Rsp, 32);
        ca.CallSym("ext_helper");
        ca.MovR64R64(Reg::Rsp, Reg::Rbp);
        ca.Pop(Reg::Rbp);
        ca.Ret();
        obj.m_Sections[k_ComdatSec].m_Data = ca.Code();
        obj.m_Sections[k_ComdatSec].m_Relocs = ca.Relocs();
        k_RequireOk(obj.AddSymbol("comdat_fn", k_ComdatSec, 0, static_cast<uint32_t>(ca.Code().size()),
                                  ObjLinkage::LinkOnceOdr, true));

        auto emitted = isWindows ? obj.EmitCoff() : obj.EmitElf64();
        k_RequireOk(emitted);
        return std::move(*emitted);
    };

    // Exercise ELF64 PIC visibility policy through FastX64Sink:
    // default-visibility defined symbol (`ext_def_g`) MUST use
    // `R_X86_64_REX_GOTPCRELX` (42), while local defined symbol
    // (`loc_def_g`) MUST use `R_X86_64_PC32` (2).
    const auto k_BuildPicVisElf = []()
    {
        IrTypes types;
        FastX64Sink sink(types, false);
        Init initZ;
        initZ.m_Kind = Init::Kind::Integer;
        initZ.m_Text = "7";
        const Ref k_ExtG = sink.Global("@ext_def_g", "global", types.I64(), initZ);
        const Ref k_LocG = sink.Global("@loc_def_g", "internal global", types.I64(), initZ);
        Callee c;
        c.m_Name = "pic_vis_fn";
        c.m_Result = types.I64();
        sink.Define("external", c, {}, {});
        sink.Open("pic_vis_fn", types.I64());
        const Ref k_A = sink.Load(types.I64(), k_ExtG);
        const Ref k_B = sink.Load(types.I64(), k_LocG);
        const Ref k_Sum = sink.Binary(BinOp::Add, types.I64(), k_A, k_B);
        sink.Ret(types.I64(), k_Sum);
        sink.Close();
        return sink.EmitObjectBytes();
    };

    // Exercise parallel-safe PHI edge copies through FastX64Sink (both a
    // write-before-read chain
    // `%p1 <- %a; %p2 <- %p1` and a 2-PHI swap cycle `%p1 <- %p2; %p2 <- %p1`).
    const auto k_BuildPhiSwap = [](bool isWindows, bool& sawStagingGrowth)
    {
        const auto k_EmitCase = [&](bool withCycle)
        {
            IrTypes types;
            FastX64Sink sink(types, isWindows);
            Callee c;
            c.m_Name = "phi_swap_test";
            c.m_Result = types.I64();
            c.m_Params = {types.I64(), types.I64(), types.I1()};
            sink.Define("external", c, {{{}, "%a"}, {{}, "%b"}, {{}, "%cond"}}, {});
            sink.Open("phi_swap_test", types.I64());
            const Ref k_ARef = sink.ParamRef("%a");
            const Ref k_BRef = sink.ParamRef("%b");
            const Ref k_CondRef = sink.ParamRef("%cond");
            sink.Br("loop");
            sink.begin("loop");
            // Create two PHI slots; in `with_cycle`, the backedge swaps p1 <-> p2 in
            // parallel.
            const Ref k_P1 = sink.Phi(types.I64(), {{k_ARef, "entry"}});
            const Ref k_P2 = sink.Phi(types.I64(), {{k_BRef, "entry"}, {k_P1, "loop"}});
            if (withCycle)
            {
                // Inject the reciprocal backedge `%p1 <- %p2` on edge `loop -> loop` to
                // form an exact 2-PHI swap cycle `[%p2 <- %p1, %p1 <- %p2]` and a chain
                // `[%p1 <- %p2, %p2 <- %p1]`.
                PhiTestPeer::AddEdge(sink, "loop", "loop", k_P1, k_P2, types.I64());
            }
            sink.CondBr(k_CondRef, "loop", "done");
            sink.begin("done");
            const Ref k_Diff = sink.Binary(BinOp::Sub, types.I64(), k_P1, k_P2);
            sink.Ret(types.I64(), k_Diff);
            sink.Close();
            return sink.EmitObjectBytes();
        };
        const std::string k_Plain = k_EmitCase(false);
        const std::string k_Cycled = k_EmitCase(true);
        // The swap cycle adds both the reciprocal copy and the temp staging copy,
        // so it must strictly increase the emitted `.text` size relative to the
        // single-copy edge.
        sawStagingGrowth = k_Cycled.size() > k_Plain.size();
        return k_Cycled;
    };

    const auto k_BuildDebugLines = [](bool isWindows)
    {
        IrTypes types;
        FastX64Sink sink(types, isWindows, true);
        sink.DebugFile("pkg", "demo.agni");
        Callee c;
        c.m_Name = "crux_fn_demo$calc";
        c.m_Result = types.I64();
        c.m_Params = {types.I64()};
        sink.Define("external", c, {{{}, "%x"}}, {});
        sink.Open("crux_fn_demo$calc", types.I64());
        sink.DebugFunction("calc", c.m_Name, 10, {});
        sink.Location(11, 5);
        const Ref k_X = sink.ParamRef("%x");
        const Ref k_One = sink.Integer(types.I64(), "1");
        const Ref k_Sum = sink.Binary(BinOp::Add, types.I64(), k_X, k_One);
        sink.Location(12, 5);
        sink.Ret(types.I64(), k_Sum);
        sink.Close();
        return sink.EmitObjectBytes();
    };

    const auto k_BuildLargeSections = [](bool isWindows)
    {
        ObjBuilder obj;
        // 33000 functions * 2 sections (.text$fn + associative .pdata on Win, or
        // 65400 .text$fn on ELF) crosses both COFF 65279 (BigObj) and ELF64 0xFF00
        // (e_shnum=0 / SHN_XINDEX) limits.
        const uint32_t k_Count = isWindows ? 33000U : 65400U;
        for (uint32_t i = 0; i < k_Count; ++i)
        {
            const std::string k_Sym = "f" + std::to_string(i);
            const uint32_t k_Tsec = obj.AddSection(".text$" + k_Sym, ObjSectionKind::Text, 16, isWindows,
                                                   isWindows ? k_Sym : std::string{}, 0, isWindows ? 1U : 0U);
            obj.m_Sections[k_Tsec].m_Data.push_back(0xC3U); // ret
            if (const auto k_SymRes = obj.AddSymbol(k_Sym, k_Tsec, 0, 1, ObjLinkage::External, true); !k_SymRes)
            {
                std::fprintf(stderr, "object_fixtures_test: %s\n", k_SymRes.error().c_str());
                std::abort();
            }
            if (isWindows)
            {
                const uint32_t k_Psec = obj.AddSection(".pdata", ObjSectionKind::RData, 4, false, {}, k_Tsec + 1U);
                obj.m_Sections[k_Psec].m_Data.resize(12U, 0U);
            }
        }
        auto emitted = isWindows ? obj.EmitCoff() : obj.EmitElf64();
        if (!emitted)
        {
            std::fprintf(stderr, "object_fixtures_test: %s\n", emitted.error().c_str());
            std::abort();
        }
        return std::move(*emitted);
    };

    bool stagedWin = false;
    bool stagedElf = false;
    std::string phiCoff = k_BuildPhiSwap(true, stagedWin);
    std::string phiElf = k_BuildPhiSwap(false, stagedElf);
    return FastObjTestResult{k_Build(true),
                             k_Build(false),
                             stagedWin && stagedElf,
                             std::move(phiCoff),
                             std::move(phiElf),
                             k_BuildPicVisElf(),
                             k_BuildDebugLines(true),
                             k_BuildDebugLines(false),
                             k_BuildLargeSections(true),
                             k_BuildLargeSections(false)};
}

} // namespace Agni::X64
