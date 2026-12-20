#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <iterator>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "backend/x64/Abi.hpp"
#include "backend/x64/Bytes.hpp"
#include "backend/x64/FunctionIr.hpp"
#include "backend/x64/Object.hpp"
#include "backend/x64/Sink.hpp"
#include "backend/x64/ValueTypes.hpp"
#include "ir/Builder.hpp"

namespace Agni::X64
{

using Lowering::Attributes;
using Lowering::Callee;
using Lowering::CastOp;
using Lowering::Init;
using Lowering::IrType;
using Lowering::IrTypeNode;
using Lowering::Parameter;
using Lowering::Ref;
using Lowering::StartupHooks;
using Lowering::ThreadLocal;

void FastX64Sink::NamedType(IrType, IrType)
{
    // IrTypes already registered the body before calling Sink::named_type.
}

auto FastX64Sink::Global(const std::string& name, const std::string& linkageStr, IrType type, const Init& init) -> Ref
{
    if (const auto k_Ok = CheckSupportedType(m_Types, type); !k_Ok)
    {
        FailUnsupported(k_Ok.error());
        return {};
    }
    const std::string k_Sym = Unsigiled(name);
    ObjLinkage link = ObjLinkage::External;
    bool isConst = false;
    std::string tok;
    for (size_t i = 0; i <= linkageStr.size(); ++i)
    {
        if (i == linkageStr.size() || linkageStr[i] == ' ')
        {
            if (!tok.empty())
            {
                if (tok == "private" || tok == "internal")
                {
                    link = ObjLinkage::Local;
                }
                else if (tok == "unnamed_addr")
                {
                    // fine
                }
                else if (tok == "constant")
                {
                    isConst = true;
                }
                else if (tok == "global")
                {
                    isConst = false;
                }
                else if (tok == "dllexport")
                {
                    FailUnsupported("dllexport global -> LLVM fallback");
                    return {};
                }
                else
                {
                    FailUnsupported("unsupported global linkage token: " + tok);
                    return {};
                }
                tok.clear();
            }
        }
        else
        {
            tok.push_back(linkageStr[i]);
        }
    }
    AddDataGlobal(k_Sym, type, &init, !isConst, static_cast<uint32_t>(m_Types.Alignment(type)), link, false);
    return InternModSym(k_Sym);
}

auto FastX64Sink::ExternalGlobal(const std::string& name, IrType type, bool dllimport) -> Ref
{
    if (dllimport)
    {
        FailUnsupported("dllimport global -> LLVM fallback");
        return {};
    }
    if (const auto k_Ok = CheckSupportedType(m_Types, type); !k_Ok)
    {
        FailUnsupported(k_Ok.error());
        return {};
    }
    return InternModSym(Unsigiled(name));
}

auto FastX64Sink::StaticStorage(const std::string& name, IrType type, const Init* init, bool writable, uint64_t align,
                                ThreadLocal tls) -> Ref
{
    if (tls != ThreadLocal::None)
    {
        FailUnsupported("thread_local static -> LLVM fallback");
        return {};
    }
    if (const auto k_Ok = CheckSupportedType(m_Types, type); !k_Ok)
    {
        FailUnsupported(k_Ok.error());
        return {};
    }
    const std::string k_Sym = Unsigiled(name);
    if (init)
    {
        const uint32_t k_A = static_cast<uint32_t>(std::max<uint64_t>(align, m_Types.Alignment(type)));
        AddDataGlobal(k_Sym, type, init, writable, k_A, ObjLinkage::Hidden, false);
    }
    return InternModSym(k_Sym);
}

void FastX64Sink::EntryPoint(const Callee& mainCallee, const Attributes&, const StartupHooks& hooks)
{
    const auto k_MainRetPlan = PlanReturnAbi(m_Types, mainCallee);
    if (!k_MainRetPlan)
    {
        FailUnsupported(k_MainRetPlan.error());
        return;
    }
    // Build a synthetic FastFunc for C `main`.
    Callee cMain;
    cMain.m_Name = "main";
    cMain.m_Result = m_Types.I32();
    std::vector<Parameter> cParams;
    if (hooks.TakesArguments())
    {
        cMain.m_Params = {m_Types.I32(), m_Types.Ptr()};
        cParams = {{{}, "%argc"}, {{}, "%argv"}};
    }
    Define("external", cMain, cParams, {});
    Open("main", m_Types.I32());
    DebugArtificial("main");

    const auto k_CallHook = [&](const char* nm, std::vector<IrType> pts, const std::vector<Ref>& args)
    {
        Callee hc;
        hc.m_Name = nm;
        hc.m_Result = m_Types.VoidType();
        hc.m_Params = std::move(pts);
        Call(hc, args, {});
    };
    if (hooks.m_Args)
    {
        k_CallHook("crux_rt_set_args", {m_Types.I32(), m_Types.Ptr()}, {Parameter("%argc"), Parameter("%argv")});
    }
    if (hooks.m_IgnoreSigpipe)
    {
        k_CallHook("crux_rt_ignore_sigpipe", {}, {});
    }
    if (hooks.m_MainThread)
    {
        k_CallHook("crux_rt_record_main_thread", {}, {});
    }
    if (hooks.m_Executable)
    {
        k_CallHook("crux_rt_mark_executable", {}, {});
    }
    if (!hooks.m_PanicHook.empty())
    {
        Callee ph;
        ph.m_Name = hooks.m_PanicHook;
        ph.m_Result = m_Types.VoidType();
        ph.m_Params = {m_Types.Ptr()};
        k_CallHook("crux_rt_set_panic_hook", {m_Types.Ptr()}, {FunctionAddress(ph)});
    }
    const Ref k_Res = Call(mainCallee, {}, {});
    if (mainCallee.m_Result->m_Kind == IrTypeNode::Kind::Int)
    {
        Ref status = k_Res;
        if (mainCallee.m_Result->m_Bits > 32)
        {
            status = Cast(CastOp::Trunc, mainCallee.m_Result, k_Res, m_Types.I32());
        }
        else if (mainCallee.m_Result->m_Bits < 32)
        {
            status =
                Cast(hooks.m_SignedStatus ? CastOp::Sext : CastOp::Zext, mainCallee.m_Result, k_Res, m_Types.I32());
        }
        Ret(m_Types.I32(), status);
    }
    else
    {
        Ret(m_Types.I32(), Integer(m_Types.I32(), "0"));
    }
    Close();
}

void FastX64Sink::FuzzEntryPoint(const Callee&, const Attributes&)
{
    FailUnsupported("fuzz_entry_point -> LLVM fallback");
}

void FastX64Sink::TestEntryPoint(const std::vector<Callee>& tests, const std::string& list,
                                 const Attributes& attributes)
{
    EmitRunnerEntryPoint("crux_test_main", ".test.table", ".test.list", tests, list, attributes);
}

void FastX64Sink::BenchEntryPoint(const std::vector<Callee>& benches, const std::string& list,
                                  const Attributes& attributes)
{
    EmitRunnerEntryPoint("crux_bench_main", ".bench.table", ".bench.list", benches, list, attributes);
}

auto FastX64Sink::Vtable(const std::string& name, bool comdat, const std::vector<Callee>& slots,
                         const std::vector<uint64_t>& words) -> Ref
{
    std::vector<uint8_t> bytes;
    bytes.reserve((slots.size() + words.size()) * 8);
    std::vector<ObjReloc> rels;
    for (const auto& s : slots)
    {
        if (!s.m_Name.empty())
        {
            rels.push_back(
                ObjReloc{static_cast<uint32_t>(bytes.size()), Lowering::SymbolOf(s), 0, ObjRelocKind::Addr64});
        }
        AppendLe64(bytes, 0);
    }
    for (const uint64_t k_W : words)
    {
        AppendLe64(bytes, k_W);
    }
    if (bytes.empty())
    {
        AppendLe64(bytes, 0);
    }
    if (comdat)
    {
        const uint32_t k_Sec = m_Obj.AddSection(".rdata$" + name, ObjSectionKind::RData, 8, true, name);
        m_Obj.m_Sections[k_Sec].m_Data = std::move(bytes);
        m_Obj.m_Sections[k_Sec].m_Relocs = std::move(rels);
        if (const auto k_SymRes =
                m_Obj.AddSymbol(name, k_Sec, 0, static_cast<uint32_t>(m_Obj.m_Sections[k_Sec].m_Data.size()),
                                ObjLinkage::LinkOnceOdr, false);
            !k_SymRes)
        {
            FailUnsupported(k_SymRes.error());
            return {};
        }
    }
    else
    {
        const uint32_t k_Sec = rels.empty() ? EnsureRdataSection(8) : EnsureRdataRelSection(8);
        const uint32_t k_Off = AlignSectionData(k_Sec, 8);
        for (auto& r : rels)
        {
            r.m_Offset += k_Off;
            m_Obj.m_Sections[k_Sec].m_Relocs.push_back(std::move(r));
        }
        const uint32_t k_Sz = static_cast<uint32_t>(bytes.size());
        m_Obj.m_Sections[k_Sec].m_Data.insert(m_Obj.m_Sections[k_Sec].m_Data.end(), bytes.begin(), bytes.end());
        if (const auto k_SymRes = m_Obj.AddSymbol(name, k_Sec, k_Off, k_Sz, ObjLinkage::Local, false); !k_SymRes)
        {
            FailUnsupported(k_SymRes.error());
            return {};
        }
    }
    return InternModSym(name);
}

auto FastX64Sink::FunctionAddress(const Callee& callee) -> Ref
{
    return InternModSym(Lowering::SymbolOf(callee));
}

auto FastX64Sink::EnsureTextSection() -> uint32_t
{
    if (!m_TextSec)
    {
        m_TextSec = m_Obj.AddSection(".text", ObjSectionKind::Text, 16);
    }
    return *m_TextSec;
}

auto FastX64Sink::EnsureRdataSection(uint32_t align) -> uint32_t
{
    if (!m_RdataSec)
    {
        m_RdataSec = m_Obj.AddSection(".rdata", ObjSectionKind::RData, std::max<uint32_t>(1, align));
    }
    else
    {
        m_Obj.m_Sections[*m_RdataSec].m_Align = std::max(m_Obj.m_Sections[*m_RdataSec].m_Align, align);
    }
    return *m_RdataSec;
}

auto FastX64Sink::EnsureRdataRelSection(uint32_t align) -> uint32_t
{
    if (m_IsWindows)
    {
        return EnsureRdataSection(align);
    }
    if (!m_RdataRelSec)
    {
        m_RdataRelSec = m_Obj.AddSection(".rdata$rel", ObjSectionKind::RData, std::max<uint32_t>(1, align));
    }
    else
    {
        m_Obj.m_Sections[*m_RdataRelSec].m_Align = std::max(m_Obj.m_Sections[*m_RdataRelSec].m_Align, align);
    }
    return *m_RdataRelSec;
}

auto FastX64Sink::EnsureDataSection(uint32_t align) -> uint32_t
{
    if (!m_DataSec)
    {
        m_DataSec = m_Obj.AddSection(".data", ObjSectionKind::Data, std::max<uint32_t>(1, align));
    }
    else
    {
        m_Obj.m_Sections[*m_DataSec].m_Align = std::max(m_Obj.m_Sections[*m_DataSec].m_Align, align);
    }
    return *m_DataSec;
}

auto FastX64Sink::EnsureBssSection(uint32_t align) -> uint32_t
{
    if (!m_BssSec)
    {
        m_BssSec = m_Obj.AddSection(".bss", ObjSectionKind::Bss, std::max<uint32_t>(1, align));
    }
    else
    {
        m_Obj.m_Sections[*m_BssSec].m_Align = std::max(m_Obj.m_Sections[*m_BssSec].m_Align, align);
    }
    return *m_BssSec;
}

void FastX64Sink::EnsureWin64UnwindInfo()
{
    if (m_XdataSec)
    {
        return;
    }
    m_XdataSec = m_Obj.AddSection(".xdata", ObjSectionKind::RData, 4);
    // UNWIND_INFO for uniform Win64 6-byte prologue `push rbp; push rdi; push
    // rsi; mov rbp, rsp`:
    //   Version=1, Flags=0, SizeOfProlog=6, CountOfCodes=4, FrameReg=RBP(5),
    //   FrameOff=0 Code[0]: offset=6, UWOP_SET_FPREG(3), info=0 Code[1]:
    //   offset=3, UWOP_PUSH_NONVOL(0), info=RSI(6) Code[2]: offset=2,
    //   UWOP_PUSH_NONVOL(0), info=RDI(7) Code[3]: offset=1, UWOP_PUSH_NONVOL(0),
    //   info=RBP(5)
    static constexpr uint8_t k_UnwindInfo[12] = {0x01, 0x06, 0x04, 0x05, 0x06, 0x03,
                                                 0x03, 0x60, 0x02, 0x70, 0x01, 0x50};
    m_Obj.m_Sections[*m_XdataSec].m_Data.assign(std::begin(k_UnwindInfo), std::end(k_UnwindInfo));
    if (const auto k_SymRes = m_Obj.AddSymbol(".fast_x64.unwind", *m_XdataSec, 0, 12, ObjLinkage::Local, false);
        !k_SymRes)
    {
        FailUnsupported(k_SymRes.error());
    }
}

void FastX64Sink::AddWin64Pdata(const std::string& fnSym, uint32_t fnSize, uint32_t comdatTextSec, bool isComdat)
{
    EnsureWin64UnwindInfo();
    uint32_t psec = 0;
    if (isComdat)
    {
        psec = m_Obj.AddSection(".pdata", ObjSectionKind::RData, 4, false, {}, comdatTextSec + 1U);
    }
    else
    {
        if (!m_PdataSec)
        {
            m_PdataSec = m_Obj.AddSection(".pdata", ObjSectionKind::RData, 4);
        }
        psec = *m_PdataSec;
    }
    auto& pd = m_Obj.m_Sections[psec];
    const auto k_Off = static_cast<uint32_t>(pd.m_Data.size());
    AppendLe32(pd.m_Data, 0);
    AppendLe32(pd.m_Data, 0);
    AppendLe32(pd.m_Data, 0);
    pd.m_Relocs.push_back(ObjReloc{k_Off + 0, fnSym, 0, ObjRelocKind::Addr32Nb});
    pd.m_Relocs.push_back(ObjReloc{k_Off + 4, fnSym, static_cast<int64_t>(fnSize), ObjRelocKind::Addr32Nb});
    pd.m_Relocs.push_back(ObjReloc{k_Off + 8, ".fast_x64.unwind", 0, ObjRelocKind::Addr32Nb});
}

auto FastX64Sink::AlignSectionData(uint32_t sec, uint32_t align) -> uint32_t
{
    auto& data = m_Obj.m_Sections[sec].m_Data;
    const uint32_t k_Off = static_cast<uint32_t>(RoundUpU64(data.size(), std::max<uint32_t>(1, align)));
    data.resize(k_Off, 0);
    return k_Off;
}

void FastX64Sink::SerializeInit(IrType ir, const Init& init, std::vector<uint8_t>& out, std::vector<ObjReloc>& rels,
                                size_t baseOff)
{
    const size_t k_Total = static_cast<size_t>(m_Types.AllocSize(ir));
    if (out.size() < baseOff + k_Total)
    {
        out.resize(baseOff + k_Total, 0);
    }
    switch (init.m_Kind)
    {
    case Init::Kind::Zero:
        return;
    case Init::Kind::Integer:
    {
        const auto k_Parsed = ParseDecimalU128(init.m_Text, ir->m_Bits);
        if (!k_Parsed)
        {
            FailUnsupported(k_Parsed.error());
            return;
        }
        const auto [k_Lo, k_Hi] = *k_Parsed;
        const size_t k_LoBytes = std::min<size_t>(k_Total, 8);
        for (size_t b = 0; b < k_LoBytes; ++b)
        {
            out[baseOff + b] = static_cast<uint8_t>((k_Lo >> (b * 8U)) & 0xFFU);
        }
        for (size_t b = 8; b < k_Total; ++b)
        {
            out[baseOff + b] = static_cast<uint8_t>((k_Hi >> ((b - 8) * 8U)) & 0xFFU);
        }
        return;
    }
    case Init::Kind::Floating:
    {
        const auto k_Val = ParseFloatBits(ir, init.m_Text);
        if (!k_Val)
        {
            FailUnsupported(k_Val.error());
            return;
        }
        for (size_t b = 0; b < k_Total; ++b)
        {
            out[baseOff + b] = static_cast<uint8_t>((*k_Val >> (b * 8U)) & 0xFFU);
        }
        return;
    }
    case Init::Kind::Bytes:
    {
        if (init.m_Text.size() + 1 > k_Total)
        {
            FailUnsupported("Init::Bytes exceeds type size");
            return;
        }
        std::memcpy(out.data() + baseOff, init.m_Text.data(), init.m_Text.size());
        out[baseOff + init.m_Text.size()] = 0;
        return;
    }
    case Init::Kind::Address:
    {
        if (k_Total != 8)
        {
            FailUnsupported("Init::Address on non-8-byte type");
            return;
        }
        rels.push_back(ObjReloc{static_cast<uint32_t>(baseOff), Unsigiled(init.m_Text), 0, ObjRelocKind::Addr64});
        return;
    }
    case Init::Kind::Array:
    {
        const size_t k_ElemSz = static_cast<size_t>(m_Types.AllocSize(init.m_Element));
        for (size_t i = 0; i < init.m_Elements.size(); ++i)
        {
            SerializeInit(init.m_Element, init.m_Elements[i], out, rels, baseOff + i * k_ElemSz);
        }
        return;
    }
    case Init::Kind::Struct:
    {
        const auto* fields = m_Types.Fields(init.m_Element);
        if (!fields || fields->size() != init.m_Elements.size())
        {
            FailUnsupported("Init::Struct field count mismatch");
            return;
        }
        for (size_t i = 0; i < fields->size(); ++i)
        {
            const auto k_Foff = PhysicalFieldOffset(m_Types, init.m_Element, i);
            if (!k_Foff)
            {
                FailUnsupported(k_Foff.error());
                return;
            }
            SerializeInit((*fields)[i], init.m_Elements[i], out, rels, baseOff + static_cast<size_t>(*k_Foff));
        }
        return;
    }
    }
    FailUnsupported("unknown Init kind");
}

void FastX64Sink::AddDataGlobal(const std::string& sym, IrType type, const Init* init, bool writable, uint32_t align,
                                ObjLinkage link, bool isComdat)
{
    if (align > 4096)
    {
        FailUnsupported("global alignment > 4096");
        return;
    }
    const uint64_t k_Sz64 = m_Types.AllocSize(type);
    if (k_Sz64 > (uint64_t{1} << 28U))
    {
        FailUnsupported("global exceeds 256 MiB");
        return;
    }
    const uint32_t k_Sz = std::max<uint32_t>(1, static_cast<uint32_t>(k_Sz64));
    if (writable && init && init->m_Kind == Init::Kind::Zero && !isComdat)
    {
        const uint32_t k_Sec = EnsureBssSection(align);
        auto& bss = m_Obj.m_Sections[k_Sec].m_BssSize;
        const uint32_t k_Off = static_cast<uint32_t>(RoundUpU64(bss, std::max<uint32_t>(1, align)));
        bss = k_Off + k_Sz;
        if (const auto k_SymRes = m_Obj.AddSymbol(sym, k_Sec, k_Off, k_Sz, link, false); !k_SymRes)
        {
            FailUnsupported(k_SymRes.error());
        }
        return;
    }
    std::vector<uint8_t> bytes(k_Sz, 0);
    std::vector<ObjReloc> rels;
    if (init && k_Sz64 > 0)
    {
        SerializeInit(type, *init, bytes, rels, 0);
    }
    const uint32_t k_Sec = writable        ? EnsureDataSection(align)
                           : !rels.empty() ? EnsureRdataRelSection(align)
                                           : EnsureRdataSection(align);
    const uint32_t k_Off = AlignSectionData(k_Sec, align);
    for (auto& r : rels)
    {
        r.m_Offset += k_Off;
        m_Obj.m_Sections[k_Sec].m_Relocs.push_back(std::move(r));
    }
    m_Obj.m_Sections[k_Sec].m_Data.insert(m_Obj.m_Sections[k_Sec].m_Data.end(), bytes.begin(), bytes.end());
    if (const auto k_SymRes = m_Obj.AddSymbol(sym, k_Sec, k_Off, k_Sz, link, false); !k_SymRes)
    {
        FailUnsupported(k_SymRes.error());
    }
}

void FastX64Sink::EmitRunnerEntryPoint(const char* runnerName, const char* tableName, const char* listName,
                                       const std::vector<Callee>& entries, const std::string& list, const Attributes&)
{
    // Emit table global
    std::vector<uint8_t> tableBytes;
    std::vector<ObjReloc> tableRels;
    for (const auto& entry : entries)
    {
        tableRels.push_back(
            ObjReloc{static_cast<uint32_t>(tableBytes.size()), Lowering::SymbolOf(entry), 0, ObjRelocKind::Addr64});
        AppendLe64(tableBytes, 0);
    }
    if (tableBytes.empty())
    {
        AppendLe64(tableBytes, 0);
    }
    const uint32_t k_Rsec = tableRels.empty() ? EnsureRdataSection(8) : EnsureRdataRelSection(8);
    const uint32_t k_Toff = AlignSectionData(k_Rsec, 8);
    for (auto& r : tableRels)
    {
        r.m_Offset += k_Toff;
        m_Obj.m_Sections[k_Rsec].m_Relocs.push_back(std::move(r));
    }
    const uint32_t k_Tsz = static_cast<uint32_t>(tableBytes.size());
    m_Obj.m_Sections[k_Rsec].m_Data.insert(m_Obj.m_Sections[k_Rsec].m_Data.end(), tableBytes.begin(), tableBytes.end());
    if (const auto k_SymRes = m_Obj.AddSymbol(tableName, k_Rsec, k_Toff, k_Tsz, ObjLinkage::Local, false); !k_SymRes)
    {
        FailUnsupported(k_SymRes.error());
        return;
    }

    // Emit list global
    const uint32_t k_Lsec = EnsureRdataSection(1);
    const uint32_t k_Loff = AlignSectionData(k_Lsec, 1);
    m_Obj.m_Sections[k_Lsec].m_Data.insert(m_Obj.m_Sections[k_Lsec].m_Data.end(), list.begin(), list.end());
    m_Obj.m_Sections[k_Lsec].m_Data.push_back(0);
    if (const auto k_SymRes =
            m_Obj.AddSymbol(listName, k_Lsec, k_Loff, static_cast<uint32_t>(list.size() + 1), ObjLinkage::Local, false);
        !k_SymRes)
    {
        FailUnsupported(k_SymRes.error());
        return;
    }

    const Ref k_TableRef = InternModSym(tableName);
    const Ref k_ListRef = InternModSym(listName);

    Callee cMain;
    cMain.m_Name = "main";
    cMain.m_Result = m_Types.I32();
    cMain.m_Params = {m_Types.I32(), m_Types.Ptr()};
    Define("external", cMain, {{{}, "%argc"}, {{}, "%argv"}}, {});
    Open("main", m_Types.I32());
    DebugArtificial("main");
    Callee runner;
    runner.m_Name = runnerName;
    runner.m_Result = m_Types.I32();
    runner.m_Params = {m_Types.I32(), m_Types.Ptr(), m_Types.I64(), m_Types.Ptr(), m_Types.Ptr()};
    const Ref k_Status = Call(runner,
                              {Parameter("%argc"), Parameter("%argv"),
                               Integer(m_Types.I64(), std::to_string(entries.size())), k_TableRef, k_ListRef},
                              {});
    Ret(m_Types.I32(), k_Status);
    Close();
}

} // namespace Agni::X64
