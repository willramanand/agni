#include "backend/x64/Sink.hpp"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "backend/x64/Abi.hpp"
#include "backend/x64/Function.hpp"
#include "backend/x64/FunctionIr.hpp"
#include "backend/x64/Intrinsics.hpp"
#include "backend/x64/Object.hpp"
#include "backend/x64/ValueTypes.hpp"
#include "ir/Builder.hpp"
#include "ir/Sink.hpp"

namespace Agni::X64
{

using Lowering::Attributes;
using Lowering::Callee;
using Lowering::IrType;
using Lowering::IrTypes;
using Lowering::Parameter;
using Lowering::Ref;

FastX64Sink::FastX64Sink(IrTypes& irTypes, bool isWindows, bool debugLines, bool isWindowsGnu)
    : m_Types(irTypes), m_IsWindows(isWindows), m_IsWindowsGnu(isWindowsGnu), m_DebugLines(debugLines)
{
    // Reserve module value zero for the null pointer.
    m_ModVals.push_back(ModVal{ModVal::Kind::NullPtr, {}});
    m_NullPtrRef = EncodeRef(0, 1);
}

void FastX64Sink::DebugFile(const std::string& directory, const std::string& file)
{
    if (!m_DebugLines)
    {
        return;
    }
    const std::string k_Key = directory + '\0' + file;
    if (const auto k_It = m_DbgFileMap.find(k_Key); k_It != m_DbgFileMap.end())
    {
        m_CurDbgFileIdx = k_It->second;
        m_HasDbgFile = true;
        return;
    }
    const auto k_Idx = static_cast<uint32_t>(m_DbgFiles.size());
    m_DbgFiles.push_back(DbgFile{directory, file});
    m_DbgFileMap.emplace(k_Key, k_Idx);
    m_CurDbgFileIdx = k_Idx;
    m_HasDbgFile = true;
}

void FastX64Sink::DebugFunction(const std::string& name, const std::string& /*link_name*/, size_t line,
                                const Lowering::DebugSignature& /*signature*/)
{
    if (!m_DebugLines || !m_HasDbgFile)
    {
        return;
    }
    m_Cur.m_HasDebug = true;
    m_Cur.m_IsArtificial = false;
    m_Cur.m_DbgFileIdx = m_CurDbgFileIdx;
    m_Cur.m_DbgName = name;
    m_Cur.m_DbgLine = static_cast<uint32_t>(line);
    m_CurDbgLine = static_cast<uint32_t>(line);
    m_CurDbgCol = 1;
}

void FastX64Sink::DebugArtificial(const std::string& linkName)
{
    if (!m_DebugLines || !m_HasDbgFile)
    {
        return;
    }
    m_Cur.m_HasDebug = true;
    m_Cur.m_IsArtificial = true;
    m_Cur.m_DbgFileIdx = m_CurDbgFileIdx;
    m_Cur.m_DbgName = linkName;
    m_Cur.m_DbgLine = 0;
    m_CurDbgLine = 0;
    m_CurDbgCol = 0;
}

void FastX64Sink::Location(size_t line, size_t column)
{
    if (!m_DebugLines)
    {
        return;
    }
    m_CurDbgLine = static_cast<uint32_t>(line);
    m_CurDbgCol = static_cast<uint32_t>(column);
}

void FastX64Sink::Define(const std::string& linkageStr, const Callee& callee,
                         const std::vector<Parameter>& parameterList, const Attributes&)
{
    if (callee.m_Variadic)
    {
        FailUnsupported("variadic definition not supported in fast_x64");
        return;
    }
    if (const auto k_R = PlanReturnAbi(m_Types, callee); !k_R)
    {
        FailUnsupported(k_R.error());
        return;
    }
    if (const auto k_C = PlanCallAbi(m_Types, callee, m_IsWindows); !k_C)
    {
        FailUnsupported(k_C.error());
        return;
    }

    ObjLinkage link = ObjLinkage::Local;
    if (linkageStr == "internal" || linkageStr == "private")
    {
        link = ObjLinkage::Local;
    }
    else if (linkageStr == "external")
    {
        link = ObjLinkage::External;
    }
    else if (linkageStr == "hidden")
    {
        link = ObjLinkage::Hidden;
    }
    else if (linkageStr == "linkonce_odr hidden")
    {
        link = ObjLinkage::LinkOnceOdr;
    }
    else if (linkageStr == "dllexport")
    {
        FailUnsupported("dllexport function -> LLVM fallback");
        return;
    }
    else
    {
        FailUnsupported("unknown function linkage: " + linkageStr);
        return;
    }

    m_Cur = FastFunc{};
    m_Cur.m_Name = Lowering::SymbolOf(callee);
    m_Cur.m_Linkage = link;
    m_Cur.m_Callee = callee;
    // Reserve value 0 as unused sentinel
    m_Cur.m_Vals.push_back(FnVal{});

    if (callee.m_Sret)
    {
        const uint32_t k_V = AddFnVal(ValKind::Slot, m_Types.Ptr());
        m_Cur.m_ParamNames.emplace_back("%ret");
        m_Cur.m_ParamVals.push_back(k_V);
        m_Cur.m_ParamMap.emplace("%ret", k_V);
    }
    if (parameterList.size() != callee.m_Params.size())
    {
        FailUnsupported("parameter count mismatch");
        return;
    }
    for (size_t i = 0; i < parameterList.size(); ++i)
    {
        const uint32_t k_V = AddFnVal(ValKind::Slot, callee.m_Params[i]);
        m_Cur.m_ParamNames.push_back(parameterList[i].m_Name);
        m_Cur.m_ParamVals.push_back(k_V);
        m_Cur.m_ParamMap.emplace(parameterList[i].m_Name, k_V);
    }
}

auto FastX64Sink::EmitObjectBytes() -> std::string
{
    // Track strictly DSO-local symbols (Local/Hidden/LinkOnceOdr) for ELF64 PIC
    // safety: default-visibility (External) defined symbols and undefined symbols
    // must go through GOT
    // (`R_X86_64_REX_GOTPCRELX`) on ELF so static archives also link cleanly into
    // `-shared`.
    m_DsoLocalSyms.clear();
    for (const auto& def : m_Obj.m_Symbols)
    {
        if (def.m_Linkage != ObjLinkage::External)
        {
            m_DsoLocalSyms.insert(def.m_Name);
        }
    }
    for (const auto& fn : m_Funcs)
    {
        if (fn.m_Linkage != ObjLinkage::External)
        {
            m_DsoLocalSyms.insert(fn.m_Name);
        }
    }
    if (HasError())
    {
        return {};
    }
    for (auto& fn : m_Funcs)
    {
        EmitFunction(fn);
        if (HasError())
        {
            return {};
        }
    }
    if (m_Obj.m_Sections.empty())
    {
        (void)EnsureTextSection();
    }
    if (m_DebugLines && !m_DbgFiles.empty() && !m_DbgFuncs.empty())
    {
        if (m_IsWindows)
        {
            EmitCodeviewDebug();
        }
        else
        {
            EmitDwarfDebug();
        }
    }
    auto emitted = m_IsWindows ? m_Obj.EmitCoff() : m_Obj.EmitElf64();
    if (!emitted)
    {
        FailUnsupported(std::move(emitted).error());
        return {};
    }
    return std::move(*emitted);
}

auto FastX64Sink::InternModSym(const std::string& sym) -> Ref
{
    if (const auto k_It = m_ModSymRefs.find(sym); k_It != m_ModSymRefs.end())
    {
        return k_It->second;
    }
    const auto k_Idx = static_cast<uint32_t>(m_ModVals.size());
    m_ModVals.push_back(ModVal{ModVal::Kind::SymbolAddr, sym});
    const Ref k_R = EncodeRef(k_Idx, 1);
    m_ModSymRefs.emplace(sym, k_R);
    return k_R;
}

auto FastX64Sink::AddFnVal(ValKind kind, IrType type) -> uint32_t
{
    const auto k_Idx = static_cast<uint32_t>(m_Cur.m_Vals.size());
    m_Cur.m_Vals.push_back(FnVal{kind, type, 0, 0, 0, {}, 0, std::nullopt, false, false});
    return k_Idx;
}

auto FastX64Sink::GetOrCreateBlock(const std::string& label) -> uint32_t
{
    if (const auto k_It = m_Cur.m_BlockMap.find(label); k_It != m_Cur.m_BlockMap.end())
    {
        return k_It->second;
    }
    const auto k_Idx = static_cast<uint32_t>(m_Cur.m_Blocks.size());
    m_Cur.m_Blocks.push_back(FastBlock{label, false, {}});
    m_Cur.m_BlockMap.emplace(label, k_Idx);
    return k_Idx;
}

void FastX64Sink::PushInst(FastInst inst)
{
    inst.m_DbgLine = m_CurDbgLine;
    inst.m_DbgCol = m_CurDbgCol;
    m_Cur.m_Blocks[m_CurBlock].m_Insts.push_back(std::move(inst));
}

void FastX64Sink::CheckSupportedIntrinsic(std::string_view sym, const Callee& callee)
{
    if (sym == "llvm.memcpy.p0.p0.i64" || sym == "llvm.memmove.p0.p0.i64" || sym == "llvm.memset.p0.i64")
    {
        return;
    }
    if (IsSupportedOverflowIntrinsic(sym))
    {
        if (const auto k_Ok = CheckSupportedType(m_Types, callee.m_Result); !k_Ok)
        {
            FailUnsupported(k_Ok.error());
            return;
        }
        for (const auto k_P : callee.m_Params)
        {
            if (const auto k_Ok = CheckSupportedType(m_Types, k_P); !k_Ok)
            {
                FailUnsupported(k_Ok.error());
                return;
            }
        }
        return;
    }
    if (sym == "llvm.fabs.f32" || sym == "llvm.fabs.f64" || sym == "llvm.sqrt.f32" || sym == "llvm.sqrt.f64" ||
        sym == "llvm.copysign.f32" || sym == "llvm.copysign.f64" || sym == "llvm.x86.sse2.pause" ||
        sym == "llvm.bswap.i16" || sym == "llvm.bswap.i32" || sym == "llvm.bswap.i64" || sym == "llvm.bswap.i128" ||
        sym == "llvm.ctlz.i8" || sym == "llvm.ctlz.i16" || sym == "llvm.ctlz.i32" || sym == "llvm.ctlz.i64" ||
        sym == "llvm.ctlz.i128" || sym == "llvm.cttz.i8" || sym == "llvm.cttz.i16" || sym == "llvm.cttz.i32" ||
        sym == "llvm.cttz.i64" || sym == "llvm.cttz.i128" || sym == "llvm.ctpop.i8" || sym == "llvm.ctpop.i16" ||
        sym == "llvm.ctpop.i32" || sym == "llvm.ctpop.i64" || sym == "llvm.ctpop.i128" || sym == "llvm.fshl.i8" ||
        sym == "llvm.fshl.i16" || sym == "llvm.fshl.i32" || sym == "llvm.fshl.i64" || sym == "llvm.fshl.i128" ||
        sym == "llvm.fshr.i8" || sym == "llvm.fshr.i16" || sym == "llvm.fshr.i32" || sym == "llvm.fshr.i64" ||
        sym == "llvm.fshr.i128" || sym == "llvm.abs.i8" || sym == "llvm.abs.i16" || sym == "llvm.abs.i32" ||
        sym == "llvm.abs.i64" || sym == "llvm.abs.i128")
    {
        return;
    }
    FailUnsupported("unsupported intrinsic: " + std::string(sym));
}

auto FastX64Sink::DbgFileFullPath(const DbgFile& f) const -> std::string
{
    if (f.m_Dir.empty() || f.m_Dir == ".")
    {
        return f.m_File;
    }
    if (f.m_Dir.back() == '/' || f.m_Dir.back() == '\\')
    {
        return f.m_Dir + f.m_File;
    }
    return f.m_Dir + "/" + f.m_File;
}

void FastX64Sink::EmitFunction(FastFunc& fn)
{
    auto encoded = EncodeFunction(fn, {m_Types, m_ModVals, m_DsoLocalSyms, m_IsWindows, m_IsWindowsGnu, m_DebugLines});
    if (!encoded.m_Error.empty())
    {
        FailUnsupported(std::move(encoded.m_Error));
        return;
    }

    // Place each function into its own `.text$<name>` section (COMDAT with
    // SELECT_ANY for
    //    LinkOnceOdr or SELECT_NODUPLICATES otherwise on Windows COFF; SHT_GROUP
    //    COMDAT for LinkOnceOdr or standalone `.text.<name>` for `--gc-sections`
    //    on ELF64).
    const bool k_IsLinkonce = fn.m_Linkage == ObjLinkage::LinkOnceOdr;
    const bool k_PlacedComdat = m_IsWindows || k_IsLinkonce;
    const uint8_t k_CoffSel = k_IsLinkonce ? 2U : 1U;
    const uint32_t k_PlacedSec =
        m_Obj.AddSection(".text$" + fn.m_Name, ObjSectionKind::Text, 16, k_PlacedComdat,
                         k_PlacedComdat ? fn.m_Name : std::string{}, 0, m_IsWindows ? k_CoffSel : 0U);
    const auto k_PlacedSize = static_cast<uint32_t>(encoded.m_Code.size());
    m_Obj.m_Sections[k_PlacedSec].m_Data = std::move(encoded.m_Code);
    m_Obj.m_Sections[k_PlacedSec].m_Relocs = std::move(encoded.m_Relocs);
    if (const auto k_SymRes = m_Obj.AddSymbol(fn.m_Name, k_PlacedSec, 0, k_PlacedSize, fn.m_Linkage, true); !k_SymRes)
    {
        FailUnsupported(k_SymRes.error());
        return;
    }
    if (m_IsWindows)
    {
        AddWin64Pdata(fn.m_Name, k_PlacedSize, k_PlacedSec, true);
    }
    if (m_DebugLines && fn.m_HasDebug && k_PlacedSize > 0)
    {
        m_DbgFuncs.push_back(DbgFuncRecord{fn.m_Name, fn.m_DbgName, fn.m_Linkage, k_PlacedSec, k_PlacedSize,
                                           fn.m_DbgFileIdx, k_PlacedComdat, fn.m_IsArtificial,
                                           std::move(encoded.m_Lines)});
    }
}

} // namespace Agni::X64
