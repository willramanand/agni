#include <llvm-c/Core.h>
#include <llvm-c/Types.h>

#include <cstring>
#include <string>
#include <utility>
#include <vector>

#include "backend/llvm/LlvmSink.hpp"
#include "backend/llvm/SinkSupport.hpp"
#include "ir/Builder.hpp"

namespace Agni
{

using Lowering::IrType;
using Lowering::Ref;

void LlvmSink::Define(const std::string& linkage, const Lowering::Callee& callee,
                      const std::vector<Lowering::Parameter>& parameterList, const Lowering::Attributes& attributes)
{
    m_Current = FunctionFor(callee);
    if (m_Resources.m_Di)
    {
        // A function without debug_function() (drop helper, fault) has no
        // subprogram: no position of another function may reach it.
        m_DiScopes.clear();
        m_FrameLocation = nullptr;
        m_DiLine = m_DiColumn = 0;
        m_Api.m_LlvmSetCurrentDebugLocation2(m_Resources.m_Builder, nullptr);
        m_Api.m_LlvmSetCurrentDebugLocation2(m_Resources.m_FrameBuilder, nullptr);
    }
    if (linkage == "internal")
    {
        m_Api.m_LlvmSetLinkage(m_Current, LLVMInternalLinkage);
    }
    else if (linkage == "private")
    {
        m_Api.m_LlvmSetLinkage(m_Current, LLVMPrivateLinkage);
    }
    else if (linkage == "external")
    {
        // R6a.1 `export C fn`: external linkage, default visibility (the LLVM
        // default).
    }
    else if (linkage == "dllexport")
    {
        // RF2.a1: an `export C fn` of a Windows DLL.
        m_Api.m_LlvmSetDllStorageClass(m_Current, LLVMDLLExportStorageClass);
    }
    else if (linkage == "hidden")
    {
        // A function other CGUs call (D34): external linkage (the default), hidden
        // visibility.
        m_Api.m_LlvmSetVisibility(m_Current, LLVMHiddenVisibility);
    }
    else if (linkage == "linkonce_odr hidden")
    {
        // A drop helper every CGU that needs it defines (D34): the linker keeps one
        // copy.
        m_Api.m_LlvmSetLinkage(m_Current, LLVMLinkOnceODRLinkage);
        m_Api.m_LlvmSetVisibility(m_Current, LLVMHiddenVisibility);
        if (m_Comdats)
        {
            m_Api.m_LlvmSetComdat(
                m_Current, m_Api.m_LlvmGetOrInsertComdat(m_Resources.m_Module, Lowering::SymbolOf(callee).c_str()));
        }
    }
    else
    {
        LlvmInternal::SinkError("define @" + Lowering::SymbolOf(callee) + " linkage " + linkage);
    }
    AddAttributes(m_Current, nullptr, static_cast<unsigned>(LLVMAttributeFunctionIndex), attributes);
    m_Parameters.clear();
    unsigned index = 0;
    if (callee.m_Sret)
    {
        auto* sret = m_Api.m_LlvmGetParam(m_Current, index++);
        const auto* spelled = LocalName("%ret");
        m_Api.m_LlvmSetValueName2(sret, spelled, std::strlen(spelled));
        m_Parameters["%ret"] = MakeRef(sret);
    }
    for (const auto& parameterEntry : parameterList)
    {
        AddAttributes(m_Current, nullptr, index + 1, parameterEntry.m_Attributes);
        auto* argument = m_Api.m_LlvmGetParam(m_Current, index++);
        const auto* spelled = LocalName(parameterEntry.m_Name);
        m_Api.m_LlvmSetValueName2(argument, spelled, std::strlen(spelled));
        m_Parameters[parameterEntry.m_Name] = MakeRef(argument);
    }
}
void LlvmSink::Open(const std::string& name, IrType)
{
    if (!m_Current)
    {
        LlvmInternal::SinkError("body of @" + name + " opened without a definition");
    }
    m_Entry = m_Api.m_LlvmAppendBasicBlockInContext(m_Context, m_Current, "entry");
    m_Api.m_LlvmPositionBuilderAtEnd(m_Resources.m_Builder, m_Entry);
    m_FrameEnd = nullptr;
    m_Temporary = 0;
    m_Labels.clear();
    // The builder names the first block `entry` (FunctionBuilder::open); a phi or
    // branch may name it like any other label.
    m_Labels.emplace("entry", std::make_pair(m_Entry, true));
}
void LlvmSink::Close()
{
    for (const auto& [k_Label, k_State] : m_Labels)
    {
        if (!k_State.second)
        {
            const auto k_Message = "branch to %" + k_Label + ", which never begins";
            AdoptUnbegun();
            RecordError(k_Message);
            break;
        }
    }
    m_Current = nullptr;
    m_Entry = nullptr;
    m_FrameEnd = nullptr;
    m_Parameters.clear();
    m_Labels.clear();
}
void LlvmSink::AdoptUnbegun()
{
    if (!m_Current)
    {
        return;
    }
    // A label referenced but never begun is a detached block a terminator still
    // uses. Deleting it is unsafe (LLVMDeleteBasicBlock erases from a parent it
    // lacks, and the branch would dangle); owned by the function, it goes with
    // the module, which drops every use before freeing.
    for (auto& [k_Label, state] : m_Labels)
    {
        if (!state.second)
        {
            m_Api.m_LlvmAppendExistingBasicBlock(m_Current, state.first);
            state.second = true;
        }
    }
}
auto LlvmSink::BlockFor(const std::string& label) -> LLVMBasicBlockRef
{
    auto found = m_Labels.find(label);
    if (found == m_Labels.end())
    {
        auto* created = m_Api.m_LlvmCreateBasicBlockInContext(m_Context, m_KeepNames ? label.c_str() : "");
        found = m_Labels.emplace(label, std::make_pair(created, false)).first;
    }
    return found->second.first;
}
void LlvmSink::begin(const std::string& label)
{
    auto* target = BlockFor(label);
    m_Labels[label].second = true;
    m_Api.m_LlvmAppendExistingBasicBlock(m_Current, target);
    m_Api.m_LlvmPositionBuilderAtEnd(m_Resources.m_Builder, target);
}
auto LlvmSink::ParamRef(const std::string& name) -> Ref
{
    const auto k_Found = m_Parameters.find(name);
    if (k_Found == m_Parameters.end())
    {
        LlvmInternal::SinkError("no parameter " + name);
    }
    return k_Found->second;
}
void LlvmSink::PositionFrame()
{
    auto* next = m_FrameEnd ? m_Api.m_LlvmGetNextInstruction(m_FrameEnd) : m_Api.m_LlvmGetFirstInstruction(m_Entry);
    if (next)
    {
        m_Api.m_LlvmPositionBuilderBefore(m_Resources.m_FrameBuilder, next);
    }
    else
    {
        m_Api.m_LlvmPositionBuilderAtEnd(m_Resources.m_FrameBuilder, m_Entry);
    }
    if (m_Resources.m_Di)
    {
        // Positioning before an instruction takes its location; slots keep the
        // declaration's.
        m_Api.m_LlvmSetCurrentDebugLocation2(m_Resources.m_FrameBuilder, m_FrameLocation);
    }
}
auto LlvmSink::FrameAlloca(const std::string& slot, IrType ir) -> Ref
{
    PositionFrame();
    m_FrameEnd = m_Api.m_LlvmBuildAlloca(m_Resources.m_FrameBuilder, LlvmType(ir), LocalName(slot));
    return MakeRef(m_FrameEnd);
}
void LlvmSink::FrameStore(Ref stored, IrType, Ref dest)
{
    PositionFrame();
    m_FrameEnd = m_Api.m_LlvmBuildStore(m_Resources.m_FrameBuilder, ValueOf(stored), ValueOf(dest));
}

} // namespace Agni
