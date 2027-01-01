#include "lowering/TextEmission.hpp"
#include "lowering/api/Emit.hpp"

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <map>
#include <optional>
#include <sstream>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "ir/Builder.hpp"
#include "ir/Sink.hpp"
#include "ir/TextSink.hpp"
#include "lowering/api/Lower.hpp"
#include "lowering/api/Options.hpp"
#include "model/Program.hpp"
#include "Target.hpp"
#include "target/ObjectFormat.hpp"

namespace Agni
{
namespace
{
using Lowering::AtomicOrder;
using Lowering::AtomicRmw;
using Lowering::Attributes;
using Lowering::AttributesText;
using Lowering::BinOp;
using Lowering::Callee;
using Lowering::CastOp;
using Lowering::DebugSignature;
using Lowering::DebugType;
using Lowering::FPred;
using Lowering::Init;
using Lowering::InitSpelling;
using Lowering::IrType;
using Lowering::IrTypeNode;
using Lowering::IrTypes;
using Lowering::Join;
using Lowering::LlvmName;
using Lowering::MirEmitOutcome;
using Lowering::MirSourceBlock;
using Lowering::Parameter;
using Lowering::Pred;
using Lowering::Ref;
using Lowering::Sink;
using Lowering::StartupHooks;
using Lowering::SymbolOf;
using Lowering::ThreadLocal;

auto NormalizeMirPath(std::string path) -> std::string
{
    for (char& ch : path)
    {
        if (ch == '\\')
        {
            ch = '/';
        }
    }
    return path;
}

auto CombineMirPath(const std::string& directory, const std::string& file) -> std::string
{
    std::string normFile = NormalizeMirPath(file);
    if (directory.empty() || directory == ".")
    {
        return normFile;
    }
    if (normFile.empty())
    {
        return NormalizeMirPath(directory);
    }
    if (normFile.front() == '/' || (normFile.size() >= 2 && normFile[1] == ':'))
    {
        return normFile;
    }
    std::string normDir = NormalizeMirPath(directory);
    if (normDir.back() != '/')
    {
        normDir.push_back('/');
    }
    return normDir + normFile;
}

auto MirParamText(const Callee& callee, std::size_t i) -> std::string
{
    auto out = callee.m_Params[i].Text();
    if (i < callee.m_ParamAttributes.size() && !callee.m_ParamAttributes[i].Empty())
    {
        out += ' ' + AttributesText(callee.m_ParamAttributes[i]);
    }
    return out;
}

auto MirConvText(const Callee& callee) -> std::string
{
    switch (callee.m_CallConv)
    {
    case 0:
        return {};
    case 78:
        return "x86_64_sysvcc ";
    case 79:
        return "win64cc ";
    case 80:
        return "x86_vectorcallcc ";
    default:
        return "cc " + std::to_string(callee.m_CallConv) + ' ';
    }
}

auto MirResultText(const Callee& callee) -> std::string
{
    return MirConvText(callee) + (callee.m_ResultAttributes.Empty()
                                      ? callee.m_Result.Text()
                                      : AttributesText(callee.m_ResultAttributes) + ' ' + callee.m_Result.Text());
}

auto MirSretText(const Callee& callee) -> std::string
{
    std::string out = "ptr noalias sret(" + callee.m_Sret.Text() + ')';
    if (!callee.m_SretAttributes.Empty())
    {
        out += ' ' + AttributesText(callee.m_SretAttributes);
    }
    return out;
}

auto MirFunctionName(const std::string& name) -> std::string
{
    return LlvmName('@', name);
}

auto MirSpaced(const Attributes& attributes) -> std::string
{
    return attributes.Empty() ? std::string() : ' ' + AttributesText(attributes);
}

class MirRecordingSink final : public Sink
{
public:
    explicit MirRecordingSink(IrTypes& types, std::string datalayout = {}, std::string triple = {})
        : m_Types(types), m_Datalayout(std::move(datalayout)), m_Triple(std::move(triple)),
          m_Comdats(TripleHasComdats(m_Triple))
    {
    }

    [[nodiscard]]
    auto Finish() const -> std::string
    {
        std::string out =
            "; Agni typed value lowering; runtime checks precede optimization\n" +
            (m_Datalayout.empty() ? std::string() : std::string("target datalayout = \"") + m_Datalayout + "\"\n") +
            std::string("target triple = \"") + m_Triple + "\"\n" + m_TypeDefs.str() + m_Globals.str() +
            "\ndeclare void @agni_panic(ptr, ptr, i32, i32) cold nounwind noreturn\n"
            "declare ptr @agni_allocate(i64, i64, ptr, ptr, i32, i32)\n"
            "declare void @agni_deallocate(ptr, i64, i64, ptr)\n"
            "declare void @agni_note_drop(ptr)\n" +
            m_Declarations.str() + "\n" + m_Code.str();
        for (std::size_t i = 0; i < m_BranchWeights.size(); ++i)
        {
            out += "!" + std::to_string(i) + " = !{!\"branch_weights\", i32 " +
                   std::to_string(m_BranchWeights[i].first) + ", i32 " + std::to_string(m_BranchWeights[i].second) +
                   "}\n";
        }
        return out;
    }

    auto TakeBlocks() -> std::vector<MirSourceBlock>
    {
        return std::move(m_Blocks);
    }

    void NamedType(IrType namedStruct, IrType structBody) override
    {
        m_TypeDefs << namedStruct.Text() << " = type " << structBody.Text() << '\n';
    }

    auto Global(const std::string& name, const std::string& linkage, IrType type, const Init& init) -> Ref override
    {
        const auto k_Spelled = InitSpelling(init);
        if (!k_Spelled)
        {
            m_Types.Fail("internal error: unknown initializer kind");
            return {};
        }
        m_Globals << name << " = " << linkage << ' ' << type.Text() << ' ' << *k_Spelled << '\n';
        return Named(name);
    }

    auto ExternalGlobal(const std::string& name, IrType type, bool dllimport) -> Ref override
    {
        m_Globals << name << (dllimport ? " = external dllimport global " : " = external global ") << type.Text()
                  << '\n';
        return Named(name);
    }

    auto StaticStorage(const std::string& name, IrType type, const Init* init, bool writable, std::uint64_t align,
                       ThreadLocal tls) -> Ref override
    {
        const char* model = tls == ThreadLocal::LocalExec        ? "thread_local(localexec) "
                            : tls == ThreadLocal::GeneralDynamic ? "thread_local "
                                                                 : "";
        if (init)
        {
            const auto k_Spelled = InitSpelling(*init);
            if (!k_Spelled)
            {
                m_Types.Fail("internal error: unknown initializer kind");
                return {};
            }
            m_Globals << name << " = hidden " << model << (writable ? "global " : "constant ") << type.Text() << ' '
                      << *k_Spelled;
        }
        else
        {
            m_Globals << name << " = external hidden " << model << "global " << type.Text();
        }
        m_Globals << ", align " << align << '\n';
        return Named(name);
    }

    void Declare(const Callee& callee) override
    {
        m_Declarations << "declare " << callee.m_Result.Text() << ' ' << MirFunctionName(SymbolOf(callee)) << '('
                       << Join(callee.m_Params) << ")\n";
    }

    void DeclareExternal(const Callee& callee) override
    {
        m_Declarations << (callee.m_Foreign ? "declare " : "declare hidden ") << MirResultText(callee) << ' '
                       << MirFunctionName(SymbolOf(callee)) << '(';
        const char* separator = "";
        if (callee.m_Sret)
        {
            m_Declarations << MirSretText(callee);
            separator = ", ";
        }
        const std::size_t k_Count = callee.m_Variadic ? callee.m_Fixed : callee.m_Params.size();
        for (std::size_t i = 0; i < k_Count; ++i)
        {
            m_Declarations << separator << MirParamText(callee, i);
            separator = ", ";
        }
        m_Declarations << (callee.m_Variadic ? std::string(separator) + "...)\n" : ")\n");
    }

    void EntryPoint(const Callee& main, const Attributes& attributes, const StartupHooks& hooks) override
    {
        m_CurrentSymbol = "main";
        m_CurrentLine = 0;
        m_CurrentCol = 0;
        const bool k_ReturnsStatus = main.m_Result == m_Types.I32();
        const std::string k_Header =
            (hooks.TakesArguments() ? "define i32 @main(i32 %argc, ptr %argv)" : "define i32 @main()") +
            MirSpaced(attributes) + " {";
        m_Code << k_Header << "\nentry:\n";
        RecordBlock(k_Header);
        if (hooks.m_Args)
        {
            m_Declarations << "declare void @agni_rt_set_args(i32, ptr)\n";
            const std::string k_Call = "call void @agni_rt_set_args(i32 %argc, ptr %argv)";
            m_Code << "  " << k_Call << '\n';
            RecordBlock(k_Call);
        }
        if (hooks.m_IgnoreSigpipe)
        {
            m_Declarations << "declare void @agni_rt_ignore_sigpipe()\n";
            const std::string k_Call = "call void @agni_rt_ignore_sigpipe()";
            m_Code << "  " << k_Call << '\n';
            RecordBlock(k_Call);
        }
        if (hooks.m_MainThread)
        {
            m_Declarations << "declare void @agni_rt_record_main_thread()\n";
            const std::string k_Call = "call void @agni_rt_record_main_thread()";
            m_Code << "  " << k_Call << '\n';
            RecordBlock(k_Call);
        }
        if (hooks.m_Executable)
        {
            m_Declarations << "declare void @agni_rt_mark_executable()\n";
            const std::string k_Call = "call void @agni_rt_mark_executable()";
            m_Code << "  " << k_Call << '\n';
            RecordBlock(k_Call);
        }
        if (!hooks.m_PanicHook.empty())
        {
            const std::string k_HookSym = MirFunctionName(hooks.m_PanicHook);
            m_Declarations << "declare void @agni_rt_set_panic_hook(ptr)\n";
            if (hooks.m_PanicHookExternal)
            {
                m_Declarations << "declare void " << k_HookSym << "(ptr)\n";
            }
            const std::string k_Call = "call void @agni_rt_set_panic_hook(ptr " + k_HookSym + ")";
            m_Code << "  " << k_Call << '\n';
            RecordBlock(k_Call);
        }
        if (k_ReturnsStatus)
        {
            const std::string k_Call =
                "%status = call " + MirResultText(main) + ' ' + MirFunctionName(SymbolOf(main)) + "()";
            m_Code << "  " << k_Call << "\n  ret i32 %status\n";
            RecordBlock(k_Call);
            RecordBlock("ret i32 %status");
        }
        else if (main.m_Result->m_Kind == IrTypeNode::Kind::Int)
        {
            const auto k_Bits = main.m_Result->m_Bits;
            const char* convert = k_Bits > 32 ? "trunc" : hooks.m_SignedStatus ? "sext" : "zext";
            const std::string k_Call =
                "%result = call " + MirResultText(main) + ' ' + MirFunctionName(SymbolOf(main)) + "()";
            const std::string k_Cast =
                std::string("%status = ") + convert + ' ' + main.m_Result.Text() + " %result to i32";
            m_Code << "  " << k_Call << "\n  " << k_Cast << "\n  ret i32 %status\n";
            RecordBlock(k_Call);
            RecordBlock(k_Cast);
            RecordBlock("ret i32 %status");
        }
        else
        {
            const std::string k_Call = "call " + MirResultText(main) + ' ' + MirFunctionName(SymbolOf(main)) + "()";
            m_Code << "  " << k_Call << "\n  ret i32 0\n";
            RecordBlock(k_Call);
            RecordBlock("ret i32 0");
        }
        m_Code << "}\n";
    }

    void FuzzEntryPoint(const Callee& target, const Attributes& attributes) override
    {
        m_CurrentSymbol = "LLVMFuzzerTestOneInput";
        m_CurrentLine = 0;
        m_CurrentCol = 0;
        const std::string k_Header =
            "define i32 @LLVMFuzzerTestOneInput(ptr %data, i64 %size)" + MirSpaced(attributes) + " {";
        const std::string k_Call = "call void " + MirFunctionName(SymbolOf(target)) + "(" + MirParamText(target, 0) +
                                   " %data, " + MirParamText(target, 1) + " %size)";
        m_Code << k_Header << "\nentry:\n  " << k_Call << "\n  ret i32 0\n}\n";
        RecordBlock(k_Header);
        RecordBlock(k_Call);
        RecordBlock("ret i32 0");
    }

    void TestEntryPoint(const std::vector<Callee>& tests, const std::string& list,
                        const Attributes& attributes) override
    {
        m_CurrentSymbol = "main";
        m_CurrentLine = 0;
        m_CurrentCol = 0;
        const auto k_Count = std::to_string(tests.size());
        m_Globals << "@.test.table = private unnamed_addr constant [" << k_Count << " x ptr] ";
        if (tests.empty())
        {
            m_Globals << "zeroinitializer";
        }
        for (std::size_t i = 0; i < tests.size(); ++i)
        {
            m_Globals << (i ? ", " : "[") << "ptr " << MirFunctionName(SymbolOf(tests[i]));
        }
        m_Globals << (tests.empty() ? "\n" : "]\n");
        Global("@.test.list", "private unnamed_addr constant", m_Types.Array(list.size() + 1, m_Types.I8()),
               Init::Bytes(list));
        m_Declarations << "declare i32 @agni_test_main(i32, ptr, i64, ptr, ptr)\n";
        const std::string k_Header = "define i32 @main(i32 %argc, ptr %argv)" + MirSpaced(attributes) + " {";
        const std::string k_Call = "%status = call i32 @agni_test_main(i32 %argc, ptr %argv, i64 " + k_Count +
                                   ", ptr @.test.table, ptr @.test.list)";
        m_Code << k_Header << "\nentry:\n  " << k_Call << "\n  ret i32 %status\n}\n";
        RecordBlock(k_Header);
        RecordBlock(k_Call);
        RecordBlock("ret i32 %status");
    }

    void BenchEntryPoint(const std::vector<Callee>& benches, const std::string& list,
                         const Attributes& attributes) override
    {
        m_CurrentSymbol = "main";
        m_CurrentLine = 0;
        m_CurrentCol = 0;
        const auto k_Count = std::to_string(benches.size());
        m_Globals << "@.bench.table = private unnamed_addr constant [" << k_Count << " x ptr] ";
        if (benches.empty())
        {
            m_Globals << "zeroinitializer";
        }
        for (std::size_t i = 0; i < benches.size(); ++i)
        {
            m_Globals << (i ? ", " : "[") << "ptr " << MirFunctionName(SymbolOf(benches[i]));
        }
        m_Globals << (benches.empty() ? "\n" : "]\n");
        Global("@.bench.list", "private unnamed_addr constant", m_Types.Array(list.size() + 1, m_Types.I8()),
               Init::Bytes(list));
        m_Declarations << "declare i32 @agni_bench_main(i32, ptr, i64, ptr, ptr)\n";
        const std::string k_Header = "define i32 @main(i32 %argc, ptr %argv)" + MirSpaced(attributes) + " {";
        const std::string k_Call = "%status = call i32 @agni_bench_main(i32 %argc, ptr %argv, i64 " + k_Count +
                                   ", ptr @.bench.table, ptr @.bench.list)";
        m_Code << k_Header << "\nentry:\n  " << k_Call << "\n  ret i32 %status\n}\n";
        RecordBlock(k_Header);
        RecordBlock(k_Call);
        RecordBlock("ret i32 %status");
    }

    void Define(const std::string& linkage, const Callee& callee, const std::vector<Parameter>& parameters,
                const Attributes& attributes) override
    {
        m_CurrentSymbol = SymbolOf(callee);
        m_CurrentLine = 0;
        m_CurrentCol = 0;
        const auto k_Name = MirFunctionName(SymbolOf(callee));
        const bool k_Comdat = m_Comdats && linkage.starts_with("linkonce_odr");
        if (k_Comdat)
        {
            m_Declarations << '$' << k_Name.substr(1) << " = comdat any\n";
        }
        std::ostringstream header;
        header << "define " << linkage << ' ' << MirResultText(callee) << ' ' << k_Name << '(';
        const char* separator = "";
        if (callee.m_Sret)
        {
            header << MirSretText(callee) << " %ret";
            separator = ", ";
        }
        for (std::size_t i = 0; i < parameters.size(); ++i)
        {
            header << separator << MirParamText(callee, i) << ' ';
            if (!parameters[i].m_Attributes.Empty())
            {
                header << AttributesText(parameters[i].m_Attributes) << ' ';
            }
            header << parameters[i].m_Name;
            separator = ", ";
        }
        header << ')';
        if (!attributes.Empty())
        {
            header << ' ' << AttributesText(attributes);
        }
        header << (k_Comdat ? " comdat {" : " {");
        m_Code << header.str() << '\n';
        m_PendingDefineIndex = m_Blocks.size();
        RecordBlock(header.str());
    }

    void Open(const std::string&, IrType) override
    {
        m_Code << "entry:\n";
        m_Temporary = 0;
        m_FrameBlocks.clear();
        m_BodyBlocks.clear();
    }

    void Close() override
    {
        m_Code << m_Frame.str() << m_Body.str() << "}\n\n";
        m_Frame.str("");
        m_Body.str("");
        for (auto& b : m_FrameBlocks)
        {
            m_Blocks.push_back(std::move(b));
        }
        for (auto& b : m_BodyBlocks)
        {
            m_Blocks.push_back(std::move(b));
        }
        m_FrameBlocks.clear();
        m_BodyBlocks.clear();
        m_PendingDefineIndex = std::nullopt;
    }

    void begin(const std::string& label) override
    {
        m_Body << label << ":\n";
        m_BodyBlocks.push_back({m_CurrentFile, m_CurrentLine, m_CurrentCol, m_CurrentSymbol, label + ":"});
    }

    auto ParamRef(const std::string& name) -> Ref override
    {
        return Named(name);
    }

    auto FrameAlloca(const std::string& slot, IrType type) -> Ref override
    {
        EmitMirFrame(slot + " = alloca " + type.Text());
        return Named(slot);
    }

    void FrameStore(Ref value, IrType type, Ref dest) override
    {
        EmitMirFrame("store " + type.Text() + " " + Spelling(value) + ", ptr " + Spelling(dest));
    }

    auto Integer(IrType, const std::string& digits) -> Ref override
    {
        return Named(digits);
    }

    auto Floating(IrType, const std::string& bits) -> Ref override
    {
        return Named(bits);
    }

    auto Poison(IrType) -> Ref override
    {
        return Named("poison");
    }

    auto Boolean(bool value) -> Ref override
    {
        return Named(value ? "true" : "false");
    }

    [[nodiscard]]
    auto KnownBool(Ref value) const -> std::optional<bool> override
    {
        const auto& operand = Spelling(value);
        if (operand == "true" || operand == "1")
        {
            return true;
        }
        if (operand == "false" || operand == "0")
        {
            return false;
        }
        return std::nullopt;
    }

    auto Load(IrType type, Ref from) -> Ref override
    {
        return EmitMirInst("load " + type.Text() + ", ptr " + Spelling(from));
    }

    void Store(IrType type, Ref value, Ref dest) override
    {
        EmitMirLine("store " + type.Text() + " " + Spelling(value) + ", ptr " + Spelling(dest));
    }

    auto NullPointer() -> Ref override
    {
        return Named("null");
    }

    auto LoadAccess(IrType type, Ref from, unsigned align, bool isVolatile) -> Ref override
    {
        return EmitMirInst(std::string("load ") + (isVolatile ? "volatile " : "") + type.Text() + ", ptr " +
                           Spelling(from) + (align ? ", align " + std::to_string(align) : std::string()));
    }

    void StoreAccess(IrType type, Ref value, Ref dest, unsigned align, bool isVolatile) override
    {
        EmitMirLine(std::string("store ") + (isVolatile ? "volatile " : "") + type.Text() + " " + Spelling(value) +
                    ", ptr " + Spelling(dest) + (align ? ", align " + std::to_string(align) : std::string()));
    }

    auto AtomicLoad(IrType type, Ref from, unsigned align, AtomicOrder order) -> Ref override
    {
        return EmitMirInst("load atomic " + type.Text() + ", ptr " + Spelling(from) + " " + Lowering::Text(order) +
                           ", align " + std::to_string(align));
    }

    void AtomicStore(IrType type, Ref value, Ref dest, unsigned align, AtomicOrder order) override
    {
        EmitMirLine("store atomic " + type.Text() + " " + Spelling(value) + ", ptr " + Spelling(dest) + " " +
                    Lowering::Text(order) + ", align " + std::to_string(align));
    }

    auto AtomicRmw(Lowering::AtomicRmw op, IrType type, Ref dest, Ref value, unsigned align, AtomicOrder order)
        -> Ref override
    {
        return EmitMirInst(std::string("atomicrmw ") + Lowering::Text(op) + " ptr " + Spelling(dest) + ", " +
                           type.Text() + " " + Spelling(value) + " " + Lowering::Text(order) + ", align " +
                           std::to_string(align));
    }

    auto Cmpxchg(IrType type, Ref dest, Ref expected, Ref desired, unsigned align, AtomicOrder success,
                 AtomicOrder failure, bool weak) -> Ref override
    {
        return EmitMirInst(std::string("cmpxchg ") + (weak ? "weak " : "") + "ptr " + Spelling(dest) + ", " +
                           type.Text() + " " + Spelling(expected) + ", " + type.Text() + " " + Spelling(desired) + " " +
                           Lowering::Text(success) + " " + Lowering::Text(failure) + ", align " +
                           std::to_string(align));
    }

    void Fence(AtomicOrder order, bool singleThread) override
    {
        EmitMirLine(std::string("fence ") + (singleThread ? "syncscope(\"singlethread\") " : "") +
                    Lowering::Text(order));
    }

    void BlackBoxBarrier(Ref pointer) override
    {
        if (!pointer)
        {
            EmitMirLine("call void asm sideeffect \"\", \"~{memory}\"()");
            return;
        }
        EmitMirLine("call void asm sideeffect \"\", \"r,~{memory}\"(ptr " + Spelling(pointer) + ")");
    }

    void SpinLoop() override
    {
        if (m_Triple.starts_with("x86_64") || m_Triple.starts_with("i686") || m_Triple.starts_with("i386"))
        {
            if (!m_DeclaredX86Pause)
            {
                m_DeclaredX86Pause = true;
                m_Declarations << "declare void @llvm.x86.sse2.pause()\n";
            }
            EmitMirLine("call void @llvm.x86.sse2.pause()");
            return;
        }
        if (m_Triple.starts_with("aarch64") || m_Triple.starts_with("arm64"))
        {
            EmitMirLine("call void asm sideeffect \"isb\", \"~{memory}\"()");
            return;
        }
        EmitMirLine("call void asm sideeffect \"\", \"~{memory}\"()");
    }

    auto Gep(IrType source, Ref base, const std::vector<std::pair<IrType, Ref>>& indices, bool inbounds) -> Ref override
    {
        const auto& baseText = Spelling(base);
        const bool k_ConstantBase =
            baseText.starts_with('@') || baseText == "null" || baseText.starts_with("getelementptr ");
        const bool k_ConstantIndices = std::all_of(
            indices.begin(), indices.end(),
            [this](const auto& entry)
            {
                const auto& index = Spelling(entry.second);
                const auto k_Digits = index.starts_with('-') ? index.substr(1) : index;
                return !k_Digits.empty() && std::all_of(k_Digits.begin(), k_Digits.end(),
                                                        [](char c)
                                                        {
                                                            return std::isdigit(static_cast<unsigned char>(c)) != 0;
                                                        });
            });
        auto operands = source.Text() + ", ptr " + baseText;
        for (const auto& [k_Type, k_Index] : indices)
        {
            operands += ", " + k_Type.Text() + " " + Spelling(k_Index);
        }
        const std::string k_Head = std::string("getelementptr ") + (inbounds ? "inbounds " : "");
        if (k_ConstantBase && k_ConstantIndices)
        {
            ++m_Temporary;
            return Make(k_Head + "(" + operands + ")");
        }
        return EmitMirInst(k_Head + operands);
    }

    [[nodiscard]]
    auto Folded(Ref value) const -> bool override
    {
        return Spelling(value).starts_with("getelementptr ");
    }

    auto Icmp(Pred pred, IrType type, Ref a, Ref b) -> Ref override
    {
        return EmitMirInst(std::string("icmp ") + Lowering::Text(pred) + " " + type.Text() + " " + Spelling(a) + ", " +
                           Spelling(b));
    }

    auto Fcmp(FPred pred, IrType type, Ref a, Ref b) -> Ref override
    {
        return EmitMirInst(std::string("fcmp ") + Lowering::Text(pred) + " " + type.Text() + " " + Spelling(a) + ", " +
                           Spelling(b));
    }

    auto Select(IrType type, Ref condition, Ref a, Ref b) -> Ref override
    {
        const std::string k_Truth = type->m_Kind == IrTypeNode::Kind::Vector
                                        ? "<" + std::to_string(type->m_Length) + " x i1>"
                                        : std::string("i1");
        return EmitMirInst("select " + k_Truth + " " + Spelling(condition) + ", " + type.Text() + " " + Spelling(a) +
                           ", " + type.Text() + " " + Spelling(b));
    }

    auto Binary(BinOp op, IrType type, Ref a, Ref b) -> Ref override
    {
        return EmitMirInst(std::string(Lowering::Text(op)) + " " + type.Text() + " " + Spelling(a) + ", " +
                           Spelling(b));
    }

    auto Fneg(IrType type, Ref a) -> Ref override
    {
        return EmitMirInst("fneg " + type.Text() + " " + Spelling(a));
    }

    auto Cast(CastOp op, IrType from, Ref value, IrType to) -> Ref override
    {
        return EmitMirInst(std::string(Lowering::Text(op)) + " " + from.Text() + " " + Spelling(value) + " to " +
                           to.Text());
    }

    auto Extract(IrType aggregate, Ref value, std::size_t index) -> Ref override
    {
        return EmitMirInst("extractvalue " + aggregate.Text() + " " + Spelling(value) + ", " + std::to_string(index));
    }

    auto Insert(IrType aggregate, Ref value, IrType elementType, Ref element, std::size_t index) -> Ref override
    {
        return EmitMirInst("insertvalue " + aggregate.Text() + " " + Spelling(value) + ", " + elementType.Text() + " " +
                           Spelling(element) + ", " + std::to_string(index));
    }

    auto ExtractElement(IrType vector, Ref value, Ref index) -> Ref override
    {
        return EmitMirInst("extractelement " + vector.Text() + " " + Spelling(value) + ", i64 " + Spelling(index));
    }

    auto InsertElement(IrType vector, Ref value, Ref element, Ref index) -> Ref override
    {
        return EmitMirInst("insertelement " + vector.Text() + " " + Spelling(value) + ", " + vector->m_Element.Text() +
                           " " + Spelling(element) + ", i64 " + Spelling(index));
    }

    auto Shuffle(IrType vector, Ref a, Ref b, IrType result, const std::vector<std::uint32_t>& mask) -> Ref override
    {
        std::string out = "shufflevector " + vector.Text() + " " + Spelling(a) + ", " + vector.Text() + " " +
                          Spelling(b) + ", <" + std::to_string(result->m_Length) + " x i32> <";
        for (std::size_t i = 0; i < mask.size(); ++i)
        {
            out += (i ? ", i32 " : "i32 ") + std::to_string(mask[i]);
        }
        return EmitMirInst(out + ">");
    }

    auto Phi(IrType type, const std::vector<std::pair<Ref, std::string>>& incoming) -> Ref override
    {
        std::string instructionText = "phi " + type.Text();
        for (std::size_t i = 0; i < incoming.size(); ++i)
        {
            instructionText += i ? ", [ " : " [ ";
            instructionText += Spelling(incoming[i].first);
            instructionText += ", %";
            instructionText += incoming[i].second;
            instructionText += " ]";
        }
        return EmitMirInst(instructionText);
    }

    auto Call(const Callee& callee, const std::vector<Ref>& arguments, Ref sret) -> Ref override
    {
        return CallText(callee, MirFunctionName(SymbolOf(callee)), arguments, sret);
    }

    auto CallIndirect(const Callee& callee, Ref target, const std::vector<Ref>& arguments, Ref sret) -> Ref override
    {
        return CallText(callee, Spelling(target), arguments, sret);
    }

    auto Vtable(const std::string& name, bool comdat, const std::vector<Callee>& slots,
                const std::vector<std::uint64_t>& words) -> Ref override
    {
        const auto k_Spelled = MirFunctionName(name);
        if (comdat && m_Comdats)
        {
            m_Declarations << '$' << k_Spelled.substr(1) << " = comdat any\n";
        }
        const std::size_t k_Count = slots.size() + words.size();
        m_Globals << k_Spelled << " = " << (comdat ? "linkonce_odr hidden" : "internal") << " constant [" << k_Count
                  << " x ptr] ";
        if (k_Count == 0)
        {
            m_Globals << "zeroinitializer";
        }
        for (std::size_t i = 0; i < slots.size(); ++i)
        {
            m_Globals << (i ? ", " : "[") << "ptr "
                      << (slots[i].m_Name.empty() ? std::string("null") : MirFunctionName(SymbolOf(slots[i])));
        }
        for (std::size_t i = 0; i < words.size(); ++i)
        {
            m_Globals << (i || !slots.empty() ? ", " : "[") << "ptr inttoptr (i64 " << words[i] << " to ptr)";
        }
        m_Globals << (k_Count == 0 ? "" : "]") << (comdat && m_Comdats ? ", comdat\n" : "\n");
        return Named(k_Spelled);
    }

    auto FunctionAddress(const Callee& callee) -> Ref override
    {
        return Named(MirFunctionName(SymbolOf(callee)));
    }

    void Br(const std::string& target) override
    {
        EmitMirLine("br label %" + target);
    }

    void CondBr(Ref condition, const std::string& yes, const std::string& no) override
    {
        EmitMirLine("br i1 " + Spelling(condition) + ", label %" + yes + ", label %" + no);
    }

    void CondBrWeighted(Ref condition, const std::string& yes, const std::string& no, std::uint32_t yesWeight,
                        std::uint32_t noWeight) override
    {
        const auto [k_It, k_Inserted] =
            m_BranchWeightIds.emplace(std::make_pair(yesWeight, noWeight), m_BranchWeights.size());
        if (k_Inserted)
        {
            m_BranchWeights.emplace_back(yesWeight, noWeight);
        }
        EmitMirLine("br i1 " + Spelling(condition) + ", label %" + yes + ", label %" + no + ", !prof !" +
                    std::to_string(k_It->second));
    }

    void Switch(IrType type, Ref value, const std::string& otherwise,
                const std::vector<std::pair<Ref, std::string>>& cases) override
    {
        std::string instructionText = "switch " + type.Text() + " " + Spelling(value) + ", label %" + otherwise + " [";
        for (const auto& [k_Match, k_Target] : cases)
        {
            instructionText += " " + type.Text() + " " + Spelling(k_Match) + ", label %" + k_Target;
        }
        EmitMirLine(instructionText + " ]");
    }

    void Ret(IrType type, Ref value) override
    {
        EmitMirLine("ret " + type.Text() + " " + Spelling(value));
    }

    void RetVoid() override
    {
        EmitMirLine("ret void");
    }

    void Unreachable() override
    {
        EmitMirLine("unreachable");
    }

    void DebugFile(const std::string& directory, const std::string& file) override
    {
        m_CurrentFile = CombineMirPath(directory, file);
    }

    void DebugFunction(const std::string& name, const std::string& linkName, std::size_t line,
                       const DebugSignature&) override
    {
        m_CurrentSymbol = linkName.empty() ? name : linkName;
        m_CurrentLine = line;
        m_CurrentCol = line > 0 ? 1 : 0;
        if (m_PendingDefineIndex && *m_PendingDefineIndex < m_Blocks.size())
        {
            auto& defBlock = m_Blocks[*m_PendingDefineIndex];
            defBlock.m_File = m_CurrentFile;
            defBlock.m_Line = m_CurrentLine;
            defBlock.m_Col = m_CurrentCol;
            defBlock.m_Symbol = m_CurrentSymbol;
        }
    }

    void DebugArtificial(const std::string& linkName) override
    {
        m_CurrentSymbol = linkName;
        m_CurrentLine = 0;
        m_CurrentCol = 0;
        if (m_PendingDefineIndex && *m_PendingDefineIndex < m_Blocks.size())
        {
            auto& defBlock = m_Blocks[*m_PendingDefineIndex];
            defBlock.m_File = m_CurrentFile;
            defBlock.m_Line = 0;
            defBlock.m_Col = 0;
            defBlock.m_Symbol = m_CurrentSymbol;
        }
    }

    void Location(std::size_t line, std::size_t column) override
    {
        m_CurrentLine = line;
        m_CurrentCol = column;
    }

    void ScopeOpen(std::size_t line, std::size_t column) override
    {
        if (line > 0)
        {
            m_CurrentLine = line;
            m_CurrentCol = column;
        }
    }

private:
    [[nodiscard]]
    auto Spelling(Ref ref) const -> const std::string&
    {
        if (!ref)
        {
            m_Types.Fail("internal error: IR type mismatch: use of a null IR value");
            static const std::string k_NullSpelling{};
            return k_NullSpelling;
        }
        return *static_cast<const std::string*>(ref.m_P);
    }

    auto Make(std::string operand) -> Ref
    {
        m_Strings.push_back(std::move(operand));
        return Ref{&m_Strings.back()};
    }

    auto Named(const std::string& operand) -> Ref
    {
        auto found = m_Interned.find(operand);
        if (found == m_Interned.end())
        {
            found = m_Interned.emplace(operand, Make(operand)).first;
        }
        return found->second;
    }

    auto EmitMirInst(const std::string& instructionText) -> Ref
    {
        auto v = "%v" + std::to_string(m_Temporary++);
        EmitMirLine(v + " = " + instructionText);
        return Make(std::move(v));
    }

    auto CallText(const Callee& callee, const std::string& target, const std::vector<Ref>& arguments, Ref sret) -> Ref
    {
        std::string args;
        if (callee.m_Sret)
        {
            args = MirSretText(callee) + " " + Spelling(sret);
        }
        for (std::size_t i = 0; i < arguments.size(); ++i)
        {
            args.append(args.empty() ? "" : ", ")
                .append(MirParamText(callee, i))
                .append(" ")
                .append(Spelling(arguments[i]));
        }
        std::string shape;
        if (callee.m_Variadic)
        {
            shape = " (";
            if (callee.m_Sret)
            {
                shape += "ptr, ";
            }
            for (std::size_t i = 0; i < callee.m_Fixed; ++i)
            {
                shape += callee.m_Params[i].Text() + ", ";
            }
            shape += "...)";
        }
        const auto k_InstructionText = "call " + MirResultText(callee) + shape + ' ' + target + "(" + args + ")";
        if (callee.m_Result == m_Types.VoidType())
        {
            EmitMirLine(k_InstructionText);
            return {};
        }
        return EmitMirInst(k_InstructionText);
    }

    void EmitMirLine(const std::string& instructionText)
    {
        m_Body << "  " << instructionText << '\n';
        m_BodyBlocks.push_back({m_CurrentFile, m_CurrentLine, m_CurrentCol, m_CurrentSymbol, instructionText});
    }

    void EmitMirFrame(const std::string& instructionText)
    {
        m_Frame << "  " << instructionText << '\n';
        m_FrameBlocks.push_back({m_CurrentFile, m_CurrentLine, m_CurrentCol, m_CurrentSymbol, instructionText});
    }

    void RecordBlock(const std::string& text)
    {
        m_Blocks.push_back({m_CurrentFile, m_CurrentLine, m_CurrentCol, m_CurrentSymbol, text});
    }

    IrTypes& m_Types;
    std::string m_Datalayout, m_Triple;
    bool m_Comdats;
    bool m_DeclaredX86Pause = false;
    std::ostringstream m_TypeDefs, m_Globals, m_Declarations, m_Code, m_Frame, m_Body;
    std::deque<std::string> m_Strings;
    std::unordered_map<std::string, Ref> m_Interned;
    std::map<std::pair<std::uint32_t, std::uint32_t>, std::size_t> m_BranchWeightIds;
    std::vector<std::pair<std::uint32_t, std::uint32_t>> m_BranchWeights;
    std::uint64_t m_Temporary = 0;

    std::string m_CurrentFile;
    std::string m_CurrentSymbol;
    std::size_t m_CurrentLine = 0;
    std::size_t m_CurrentCol = 0;
    std::optional<std::size_t> m_PendingDefineIndex;
    std::vector<MirSourceBlock> m_FrameBlocks;
    std::vector<MirSourceBlock> m_BodyBlocks;
    std::vector<MirSourceBlock> m_Blocks;
};
} // namespace

auto LlvmIr(const Program& program, const Partition& partition, size_t cgu, const LoweringOptions& options)
    -> LowerTextOutcome
{
    const auto& target = *program.m_Target;
    Lowering::IrTypes types;
    Lowering::TextSink sink(types, target.m_LlvmDatalayout, target.m_LlvmTriple);
    auto outcome = Lowering::Lower(program, partition, cgu, options, types, sink);
    if (!outcome.Ok())
    {
        return LowerTextOutcome{{}, outcome.m_Failure, std::move(outcome.m_Message), std::move(outcome.m_Diagnostic)};
    }
    return LowerTextOutcome{sink.Finish(), Lowering::LowerFailureKind::None, {}, std::nullopt};
}

namespace Lowering
{
auto EmitMirWithSourceMap(const Program& program, const Partition& partition, std::size_t cgu,
                          const LoweringOptions& options) -> MirEmitOutcome
{
    const auto& target = *program.m_Target;
    LoweringOptions mirOptions = options;
    if (mirOptions.m_Debug == LoweringOptions::Debug::None)
    {
        mirOptions.m_Debug = LoweringOptions::Debug::Lines;
    }
    IrTypes types;
    MirRecordingSink sink(types, target.m_LlvmDatalayout, target.m_LlvmTriple);
    auto outcome = Lower(program, partition, cgu, mirOptions, types, sink);
    if (!outcome.Ok())
    {
        return MirEmitOutcome{{}, {}, outcome.m_Failure, std::move(outcome.m_Message), std::move(outcome.m_Diagnostic)};
    }
    return MirEmitOutcome{sink.Finish(), sink.TakeBlocks(), LowerFailureKind::None, {}, std::nullopt};
}
} // namespace Lowering
} // namespace Agni
