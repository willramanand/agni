#include "backend/llvm/LlvmSink.hpp"

#include <llvm-c/Core.h>
#include <llvm-c/Types.h>

#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "backend/llvm/LlvmApi.hpp"
#include "backend/llvm/SinkSupport.hpp"
#include "ir/Builder.hpp"
#include "Target.hpp"
#include "target/ObjectFormat.hpp"

namespace Agni
{

using Lowering::Ref;

LlvmSink::LlvmSink(const LlvmApi& llvm, LLVMContextRef llvmContext, const std::string& name,
                   const TargetDescription& target, bool keepValueNames)
    : m_Api(llvm), m_Context(llvmContext), m_Resources(llvm), m_KeepNames(keepValueNames)
{
    m_Codeview = std::string_view(target.m_Os) == "windows";
    m_Comdats = TripleHasComdats(target.m_LlvmTriple);
    const std::string_view k_Arch(target.m_Arch);
    m_IsX86 = k_Arch == "x86_64" || k_Arch == "x86";
    m_IsArm64 = k_Arch == "aarch64" || k_Arch == "arm64";
    if (!m_KeepNames)
    {
        m_Api.m_LlvmContextSetDiscardValueNames(m_Context, 1);
    }
    m_Resources.m_Module = m_Api.m_LlvmModuleCreateWithNameInContext(name.c_str(), m_Context);
    // Before the first instruction: alloca / load / store alignments come from it
    // (W4).
    m_Api.m_LlvmSetDataLayout(m_Resources.m_Module, target.m_LlvmDatalayout);
    m_Api.m_LlvmSetTarget(m_Resources.m_Module, target.m_LlvmTriple);
    m_Resources.m_Builder = m_Api.m_LlvmCreateBuilderInContext(m_Context);
    m_Resources.m_FrameBuilder = m_Api.m_LlvmCreateBuilderInContext(m_Context);
    // The runtime preamble TextSink::finish prints: declared whether or not the
    // module calls it.
    auto* ptr = m_Api.m_LlvmPointerTypeInContext(m_Context, 0);
    auto* i32 = m_Api.m_LlvmIntTypeInContext(m_Context, 32);
    auto* i64 = m_Api.m_LlvmIntTypeInContext(m_Context, 64);
    auto* none = m_Api.m_LlvmVoidTypeInContext(m_Context);
    if (m_IsArm64)
    {
        // AArch64 ELF: emit async unwind tables (.eh_frame) even on nounwind functions so
        // _Unwind_Backtrace, lldb bt, and O2 prologue scheduling stay deterministic.
        m_Api.m_LlvmAddModuleFlag(m_Resources.m_Module, LLVMModuleFlagBehaviorWarning, "uwtable", 7,
                                  m_Api.m_LlvmValueAsMetadata(m_Api.m_LlvmConstInt(i32, 2, 0)));
    }
    const auto k_DeclareRuntime = [&](const char* functionName, LLVMTypeRef result, std::vector<LLVMTypeRef> params)
    {
        return m_Api.m_LlvmAddFunction(
            m_Resources.m_Module, functionName,
            m_Api.m_LlvmFunctionType(result, params.data(), static_cast<unsigned>(params.size()), 0));
    };
    auto* panic = k_DeclareRuntime("agni_panic", none, {ptr, ptr, i32, i32});
    AddAttributes(panic, nullptr, static_cast<unsigned>(LLVMAttributeFunctionIndex),
                  {{Lowering::Attribute::Cold, Lowering::Attribute::NoUnwind, Lowering::Attribute::NoReturn}});
    k_DeclareRuntime("agni_allocate", ptr, {i64, i64, ptr, ptr, i32, i32});
    k_DeclareRuntime("agni_deallocate", none, {ptr, i64, i64, ptr});
    k_DeclareRuntime("agni_note_drop", none, {ptr});
}
LlvmSink::~LlvmSink()
{
    AdoptUnbegun();
}

auto LlvmSink::TakeModule() -> LLVMModuleRef
{
    return m_Resources.TakeModule();
}

auto LlvmSink::MakeRef(LLVMValueRef llvmValue, std::optional<bool> literal) -> Ref
{
    m_Records.push_back({llvmValue, literal});
    return Ref{&m_Records.back()};
}
auto LlvmSink::MakeAddress(LLVMValueRef llvmValue) -> Ref
{
    auto made = MakeRef(llvmValue);
    m_Records.back().m_Address = true;
    return made;
}
auto LlvmSink::ValueOf(Ref ref) const -> LLVMValueRef
{
    if (!ref)
    {
        LlvmInternal::SinkError("use of a null IR value");
    }
    return static_cast<const Record*>(ref.m_P)->m_Value;
}
auto LlvmSink::TemporaryName() -> const char*
{
    const auto k_Number = m_Temporary++;
    if (!m_KeepNames)
    {
        return "";
    }
    m_NameBuffer = "v" + std::to_string(k_Number);
    return m_NameBuffer.c_str();
}
auto LlvmSink::LocalName(const std::string& spelled) -> const char*
{
    if (!m_KeepNames)
    {
        return "";
    }
    m_NameBuffer = LlvmInternal::Unsigiled(spelled);
    return m_NameBuffer.c_str();
}

} // namespace Agni
