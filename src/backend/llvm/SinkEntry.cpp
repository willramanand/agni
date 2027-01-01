#include <llvm-c/Core.h>
#include <llvm-c/Types.h>

#include <cstring>
#include <string>
#include <vector>

#include "backend/llvm/LlvmSink.hpp"
#include "ir/Builder.hpp"

namespace Agni
{

using Lowering::IrTypeNode;

void LlvmSink::EntryPoint(const Lowering::Callee& main, const Lowering::Attributes& attributes,
                          const Lowering::StartupHooks& hooks)
{
    if (m_Resources.m_Di)
    {
        m_DiScopes.clear();
        m_Api.m_LlvmSetCurrentDebugLocation2(m_Resources.m_Builder, nullptr);
    }
    auto* i32 = m_Api.m_LlvmIntTypeInContext(m_Context, 32);
    auto* ptr = m_Api.m_LlvmPointerTypeInContext(m_Context, 0);
    LLVMTypeRef mainParams[] = {i32, ptr};
    auto* entryFunction =
        m_Api.m_LlvmAddFunction(m_Resources.m_Module, "main",
                                m_Api.m_LlvmFunctionType(i32, hooks.TakesArguments() ? mainParams : nullptr,
                                                         hooks.TakesArguments() ? 2 : 0, 0));
    AddAttributes(entryFunction, nullptr, static_cast<unsigned>(LLVMAttributeFunctionIndex), attributes);
    m_Api.m_LlvmPositionBuilderAtEnd(m_Resources.m_Builder,
                                     m_Api.m_LlvmAppendBasicBlockInContext(m_Context, entryFunction, "entry"));
    // The shim calls Agni `main` (which has a subprogram): its own artificial one
    // gives the call a location, so the call stays valid when `main` is inlined
    // into it at O2.
    ArtificialSubprogram(entryFunction, "main");
    // R6a.3 (D982 / D844): runtime/args.c hooks before `main`.
    const auto k_Hook = [&](const char* name, LLVMValueRef* args, unsigned count)
    {
        auto* type = m_Api.m_LlvmFunctionType(m_Api.m_LlvmVoidTypeInContext(m_Context), mainParams, count, 0);
        auto* target = m_Api.m_LlvmGetNamedFunction(m_Resources.m_Module, name);
        if (!target)
        {
            target = m_Api.m_LlvmAddFunction(m_Resources.m_Module, name, type);
        }
        m_Api.m_LlvmBuildCall2(m_Resources.m_Builder, type, target, args, count, "");
    };
    if (hooks.TakesArguments())
    {
        for (unsigned i = 0; i < 2; ++i)
        {
            const auto* spelled = LocalName(i == 0 ? "%argc" : "%argv");
            m_Api.m_LlvmSetValueName2(m_Api.m_LlvmGetParam(entryFunction, i), spelled, std::strlen(spelled));
        }
    }
    if (hooks.m_Args)
    {
        LLVMValueRef args[] = {m_Api.m_LlvmGetParam(entryFunction, 0), m_Api.m_LlvmGetParam(entryFunction, 1)};
        k_Hook("agni_rt_set_args", args, 2);
    }
    if (hooks.m_IgnoreSigpipe)
    {
        k_Hook("agni_rt_ignore_sigpipe", nullptr, 0);
    }
    if (hooks.m_MainThread)
    {
        k_Hook("agni_rt_record_main_thread", nullptr, 0); // std::thread (D-R8.10)
    }
    if (hooks.m_Executable)
    {
        k_Hook("agni_rt_mark_executable", nullptr, 0);
    }
    if (!hooks.m_PanicHook.empty())
    {
        LLVMTypeRef panicParams[] = {ptr};
        auto* voidType = m_Api.m_LlvmVoidTypeInContext(m_Context);
        auto* setType = m_Api.m_LlvmFunctionType(voidType, panicParams, 1, 0);
        auto* setTarget = m_Api.m_LlvmGetNamedFunction(m_Resources.m_Module, "agni_rt_set_panic_hook");
        if (!setTarget)
        {
            setTarget = m_Api.m_LlvmAddFunction(m_Resources.m_Module, "agni_rt_set_panic_hook", setType);
        }
        auto* hookTarget = m_Api.m_LlvmGetNamedFunction(m_Resources.m_Module, hooks.m_PanicHook.c_str());
        if (!hookTarget)
        {
            hookTarget = m_Api.m_LlvmAddFunction(m_Resources.m_Module, hooks.m_PanicHook.c_str(), setType);
        }
        LLVMValueRef hookArg = hookTarget;
        m_Api.m_LlvmBuildCall2(m_Resources.m_Builder, setType, setTarget, &hookArg, 1, "");
    }
    auto* callee = FunctionFor(main);
    auto* signature = m_Api.m_LlvmGlobalGetValueType(callee);
    const bool k_Integer = main.m_Result->m_Kind == IrTypeNode::Kind::Int;
    const bool k_ReturnsStatus = k_Integer && main.m_Result->m_Bits == 32;
    auto* status = m_Api.m_LlvmBuildCall2(m_Resources.m_Builder, signature, callee, nullptr, 0,
                                          k_ReturnsStatus ? LocalName("%status")
                                          : k_Integer     ? LocalName("%result")
                                                          : "");
    AddSignatureAttributes(nullptr, status, main);
    if (k_Integer && !k_ReturnsStatus)
    {
        // SO.2 (D-B4): any integer status, converted to the C `int` exit code.
        const auto* name = LocalName("%status");
        const auto k_Op = main.m_Result->m_Bits > 32 ? LLVMTrunc : hooks.m_SignedStatus ? LLVMSExt : LLVMZExt;
        status = m_Api.m_LlvmBuildCast(m_Resources.m_Builder, k_Op, status, i32, name);
    }
    m_Api.m_LlvmBuildRet(m_Resources.m_Builder, k_Integer ? status : m_Api.m_LlvmConstInt(i32, 0, 0));
}
void LlvmSink::TestEntryPoint(const std::vector<Lowering::Callee>& tests, const std::string& list,
                              const Lowering::Attributes& attributes)
{
    if (m_Resources.m_Di)
    {
        m_DiScopes.clear();
        m_Api.m_LlvmSetCurrentDebugLocation2(m_Resources.m_Builder, nullptr);
    }
    auto* i32 = m_Api.m_LlvmIntTypeInContext(m_Context, 32);
    auto* i64 = m_Api.m_LlvmIntTypeInContext(m_Context, 64);
    auto* ptr = m_Api.m_LlvmPointerTypeInContext(m_Context, 0);
    const auto k_ConstantGlobal = [&](const char* name, LLVMTypeRef globalType, LLVMValueRef value)
    {
        auto* variable = m_Api.m_LlvmAddGlobal(m_Resources.m_Module, globalType, name);
        m_Api.m_LlvmSetInitializer(variable, value);
        m_Api.m_LlvmSetLinkage(variable, LLVMPrivateLinkage);
        m_Api.m_LlvmSetUnnamedAddress(variable, LLVMGlobalUnnamedAddr);
        m_Api.m_LlvmSetGlobalConstant(variable, 1);
        return variable;
    };
    std::vector<LLVMValueRef> functions;
    functions.reserve(tests.size());
    for (const auto& test : tests)
    {
        functions.push_back(FunctionFor(test));
    }
    auto* tableType = m_Api.m_LlvmArrayType2(ptr, functions.size());
    auto* table =
        k_ConstantGlobal(".test.table", tableType,
                         functions.empty() ? m_Api.m_LlvmConstNull(tableType)
                                           : m_Api.m_LlvmConstArray2(ptr, functions.data(), functions.size()));
    auto* text = k_ConstantGlobal(".test.list",
                                  m_Api.m_LlvmArrayType2(m_Api.m_LlvmIntTypeInContext(m_Context, 8), list.size() + 1),
                                  m_Api.m_LlvmConstStringInContext2(m_Context, list.data(), list.size(), 0));
    LLVMTypeRef runnerParams[] = {i32, ptr, i64, ptr, ptr};
    auto* runnerType = m_Api.m_LlvmFunctionType(i32, runnerParams, 5, 0);
    auto* runner = m_Api.m_LlvmAddFunction(m_Resources.m_Module, "agni_test_main", runnerType);
    LLVMTypeRef mainParams[] = {i32, ptr};
    auto* shim = m_Api.m_LlvmAddFunction(m_Resources.m_Module, "main", m_Api.m_LlvmFunctionType(i32, mainParams, 2, 0));
    AddAttributes(shim, nullptr, static_cast<unsigned>(LLVMAttributeFunctionIndex), attributes);
    m_Api.m_LlvmPositionBuilderAtEnd(m_Resources.m_Builder,
                                     m_Api.m_LlvmAppendBasicBlockInContext(m_Context, shim, "entry"));
    ArtificialSubprogram(shim, "main");
    for (unsigned i = 0; i < 2; ++i)
    {
        const auto* spelled = LocalName(i == 0 ? "%argc" : "%argv");
        m_Api.m_LlvmSetValueName2(m_Api.m_LlvmGetParam(shim, i), spelled, std::strlen(spelled));
    }
    LLVMValueRef args[] = {m_Api.m_LlvmGetParam(shim, 0), m_Api.m_LlvmGetParam(shim, 1),
                           m_Api.m_LlvmConstInt(i64, tests.size(), 0), table, text};
    auto* status = m_Api.m_LlvmBuildCall2(m_Resources.m_Builder, runnerType, runner, args, 5, LocalName("%status"));
    m_Api.m_LlvmBuildRet(m_Resources.m_Builder, status);
}
void LlvmSink::BenchEntryPoint(const std::vector<Lowering::Callee>& benches, const std::string& list,
                               const Lowering::Attributes& attributes)
{
    if (m_Resources.m_Di)
    {
        m_DiScopes.clear();
        m_Api.m_LlvmSetCurrentDebugLocation2(m_Resources.m_Builder, nullptr);
    }
    auto* i32 = m_Api.m_LlvmIntTypeInContext(m_Context, 32);
    auto* i64 = m_Api.m_LlvmIntTypeInContext(m_Context, 64);
    auto* ptr = m_Api.m_LlvmPointerTypeInContext(m_Context, 0);
    const auto k_ConstantGlobal = [&](const char* name, LLVMTypeRef globalType, LLVMValueRef val)
    {
        auto* variable = m_Api.m_LlvmAddGlobal(m_Resources.m_Module, globalType, name);
        m_Api.m_LlvmSetInitializer(variable, val);
        m_Api.m_LlvmSetLinkage(variable, LLVMPrivateLinkage);
        m_Api.m_LlvmSetUnnamedAddress(variable, LLVMGlobalUnnamedAddr);
        m_Api.m_LlvmSetGlobalConstant(variable, 1);
        return variable;
    };
    std::vector<LLVMValueRef> functions;
    functions.reserve(benches.size());
    for (const auto& bench : benches)
    {
        functions.push_back(FunctionFor(bench));
    }
    auto* tableType = m_Api.m_LlvmArrayType2(ptr, functions.size());
    auto* table =
        k_ConstantGlobal(".bench.table", tableType,
                         functions.empty() ? m_Api.m_LlvmConstNull(tableType)
                                           : m_Api.m_LlvmConstArray2(ptr, functions.data(), functions.size()));
    auto* text = k_ConstantGlobal(".bench.list",
                                  m_Api.m_LlvmArrayType2(m_Api.m_LlvmIntTypeInContext(m_Context, 8), list.size() + 1),
                                  m_Api.m_LlvmConstStringInContext2(m_Context, list.data(), list.size(), 0));
    LLVMTypeRef runnerParams[] = {i32, ptr, i64, ptr, ptr};
    auto* runnerType = m_Api.m_LlvmFunctionType(i32, runnerParams, 5, 0);
    auto* runner = m_Api.m_LlvmAddFunction(m_Resources.m_Module, "agni_bench_main", runnerType);
    LLVMTypeRef mainParams[] = {i32, ptr};
    auto* shim = m_Api.m_LlvmAddFunction(m_Resources.m_Module, "main", m_Api.m_LlvmFunctionType(i32, mainParams, 2, 0));
    AddAttributes(shim, nullptr, static_cast<unsigned>(LLVMAttributeFunctionIndex), attributes);
    m_Api.m_LlvmPositionBuilderAtEnd(m_Resources.m_Builder,
                                     m_Api.m_LlvmAppendBasicBlockInContext(m_Context, shim, "entry"));
    ArtificialSubprogram(shim, "main");
    for (unsigned i = 0; i < 2; ++i)
    {
        const auto* spelled = LocalName(i == 0 ? "%argc" : "%argv");
        m_Api.m_LlvmSetValueName2(m_Api.m_LlvmGetParam(shim, i), spelled, std::strlen(spelled));
    }
    LLVMValueRef args[] = {m_Api.m_LlvmGetParam(shim, 0), m_Api.m_LlvmGetParam(shim, 1),
                           m_Api.m_LlvmConstInt(i64, benches.size(), 0), table, text};
    auto* status = m_Api.m_LlvmBuildCall2(m_Resources.m_Builder, runnerType, runner, args, 5, LocalName("%status"));
    m_Api.m_LlvmBuildRet(m_Resources.m_Builder, status);
}
void LlvmSink::FuzzEntryPoint(const Lowering::Callee& target, const Lowering::Attributes& attributes)
{
    if (m_Resources.m_Di)
    {
        m_DiScopes.clear();
        m_Api.m_LlvmSetCurrentDebugLocation2(m_Resources.m_Builder, nullptr);
    }
    auto* i32 = m_Api.m_LlvmIntTypeInContext(m_Context, 32);
    LLVMTypeRef params[] = {m_Api.m_LlvmPointerTypeInContext(m_Context, 0),
                            m_Api.m_LlvmIntTypeInContext(m_Context, 64)};
    auto* shim = m_Api.m_LlvmAddFunction(m_Resources.m_Module, "LLVMFuzzerTestOneInput",
                                         m_Api.m_LlvmFunctionType(i32, params, 2, 0));
    AddAttributes(shim, nullptr, static_cast<unsigned>(LLVMAttributeFunctionIndex), attributes);
    m_Api.m_LlvmPositionBuilderAtEnd(m_Resources.m_Builder,
                                     m_Api.m_LlvmAppendBasicBlockInContext(m_Context, shim, "entry"));
    // As for `main`: an artificial subprogram keeps the call located when the
    // target inlines.
    ArtificialSubprogram(shim, "LLVMFuzzerTestOneInput");
    for (unsigned i = 0; i < 2; ++i)
    {
        const auto* spelled = LocalName(i == 0 ? "%data" : "%size");
        m_Api.m_LlvmSetValueName2(m_Api.m_LlvmGetParam(shim, i), spelled, std::strlen(spelled));
    }
    auto* callee = FunctionFor(target);
    LLVMValueRef args[] = {m_Api.m_LlvmGetParam(shim, 0), m_Api.m_LlvmGetParam(shim, 1)};
    auto* callInst =
        m_Api.m_LlvmBuildCall2(m_Resources.m_Builder, m_Api.m_LlvmGlobalGetValueType(callee), callee, args, 2, "");
    AddSignatureAttributes(nullptr, callInst, target);
    m_Api.m_LlvmBuildRet(m_Resources.m_Builder, m_Api.m_LlvmConstInt(i32, 0, 0));
}

} // namespace Agni
