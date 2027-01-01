#include "ir/TextSink.hpp"

#include <algorithm>
#include <cctype>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "ir/Builder.hpp"
#include "model/Function.hpp"

namespace Agni::Lowering
{
namespace
{
// A parameter's type as the definition and every call print it: `T` or `T
// attrs`.
auto ParamText(const Callee& callee, size_t i) -> std::string
{
    auto out = callee.m_Params[i].Text();
    if (i < callee.m_ParamAttributes.size() && !callee.m_ParamAttributes[i].Empty())
    {
        out += ' ' + AttributesText(callee.m_ParamAttributes[i]);
    }
    return out;
}
// H6.1: the calling convention keyword (`x86_64_sysvcc `, ..) printed before
// the result in a `define`, `declare` and `call`, or nothing for the C default.
auto ConvText(const Callee& callee) -> std::string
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
auto ResultText(const Callee& callee) -> std::string
{
    return ConvText(callee) + (callee.m_ResultAttributes.Empty()
                                   ? callee.m_Result.Text()
                                   : AttributesText(callee.m_ResultAttributes) + ' ' + callee.m_Result.Text());
}
auto SretText(const Callee& callee) -> std::string
{
    std::string out = "ptr noalias sret(" + callee.m_Sret.Text() + ')';
    if (!callee.m_SretAttributes.Empty())
    {
        out += ' ' + AttributesText(callee.m_SretAttributes);
    }
    return out;
}
// `@name`, or `@"name"` when the name needs quoting (llvm_name).
auto FunctionName(const std::string& name) -> std::string
{
    return LlvmName('@', name);
}
} // namespace

auto TextSink::Finish() const -> std::string
{
    std::string out =
        "; Agni typed value lowering; runtime checks precede optimization\n" +
        (m_Datalayout.empty() ? std::string() : std::string("target datalayout = \"") + m_Datalayout + "\"\n") +
        std::string("target triple = \"") + m_Triple + "\"\n" + m_TypeDefs.str() + m_Globals.str() +
        "\ndeclare void @agni_panic(ptr, ptr, i32, i32) cold nounwind "
        "noreturn\n" +
        "declare ptr @agni_allocate(i64, i64, ptr, ptr, i32, i32)\n"
        "declare void @agni_deallocate(ptr, i64, i64, ptr)\n"
        "declare void @agni_note_drop(ptr)\n" +
        m_Declarations.str() + "\n" + m_Code.str();
    for (size_t i = 0; i < m_BranchWeights.size(); ++i)
    {
        out += "!" + std::to_string(i) + " = !{!\"branch_weights\", i32 " + std::to_string(m_BranchWeights[i].first) +
               ", i32 " + std::to_string(m_BranchWeights[i].second) + "}\n";
    }
    return out;
}
auto TextSink::TakeCode() -> std::string
{
    auto result = m_Code.str();
    m_Code.str("");
    return result;
}
auto TextSink::Spelling(Ref ref) const -> const std::string&
{
    if (!ref)
    {
        m_Types.Fail("internal error: IR type mismatch: use of a null IR value");
        static const std::string k_NullSpelling{};
        return k_NullSpelling;
    }
    return *static_cast<const std::string*>(ref.m_P);
}
auto TextSink::Text(Ref ref) const -> std::string
{
    return Spelling(ref);
}
auto TextSink::Make(std::string operand) -> Ref
{
    m_Strings.push_back(std::move(operand));
    return Ref{&m_Strings.back()};
}
auto TextSink::Named(const std::string& operand) -> Ref
{
    auto found = m_Interned.find(operand);
    if (found == m_Interned.end())
    {
        found = m_Interned.emplace(operand, Make(operand)).first;
    }
    return found->second;
}
void TextSink::Line(const std::string& instructionText)
{
    m_Body << "  " << instructionText << '\n';
}
void TextSink::FrameLine(const std::string& instructionText)
{
    m_Frame << "  " << instructionText << '\n';
}
auto TextSink::Instruction(const std::string& instructionText) -> Ref
{
    auto v = "%v" + std::to_string(m_Temporary++);
    Line(v + " = " + instructionText);
    return Make(std::move(v));
}

void TextSink::NamedType(IrType namedStruct, IrType structBody)
{
    m_TypeDefs << namedStruct.Text() << " = type " << structBody.Text() << '\n';
}
auto TextSink::Global(const std::string& name, const std::string& linkage, IrType type, const Init& init) -> Ref
{
    // ModuleBuilder::global checked the pair.
    const auto k_Spelled = InitSpelling(init);
    if (!k_Spelled)
    {
        m_Types.Fail("internal error: unknown initializer kind");
        return {};
    }
    m_Globals << name << " = " << linkage << ' ' << type.Text() << ' ' << *k_Spelled << '\n';
    return Named(name);
}
auto TextSink::ExternalGlobal(const std::string& name, IrType type, bool dllimport) -> Ref
{
    m_Globals << name << (dllimport ? " = external dllimport global " : " = external global ") << type.Text() << '\n';
    return Named(name);
}
auto TextSink::StaticStorage(const std::string& name, IrType type, const Init* init, bool writable, uint64_t align,
                             ThreadLocal tls) -> Ref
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
void TextSink::Declare(const Callee& callee)
{
    m_Declarations << "declare " << callee.m_Result.Text() << ' ' << FunctionName(SymbolOf(callee)) << '('
                   << Join(callee.m_Params) << ")\n";
}
void TextSink::DeclareExternal(const Callee& callee)
{
    m_Declarations << (callee.m_Foreign ? "declare " : "declare hidden ") << ResultText(callee) << ' '
                   << FunctionName(SymbolOf(callee)) << '(';
    const char* separator = "";
    if (callee.m_Sret)
    {
        m_Declarations << SretText(callee);
        separator = ", ";
    }
    const size_t k_Count = callee.m_Variadic ? callee.m_Fixed : callee.m_Params.size();
    for (size_t i = 0; i < k_Count; ++i)
    {
        m_Declarations << separator << ParamText(callee, i);
        separator = ", ";
    }
    m_Declarations << (callee.m_Variadic ? std::string(separator) + "...)\n" : ")\n");
}
namespace
{
// ` <attributes>` after a header, or nothing.
auto Spaced(const Attributes& attributes) -> std::string
{
    return attributes.Empty() ? std::string() : ' ' + AttributesText(attributes);
}
} // namespace
void TextSink::EntryPoint(const Callee& main, const Attributes& attributes, const StartupHooks& hooks)
{
    const bool k_ReturnsStatus = main.m_Result == m_Types.I32();
    m_Code << (hooks.TakesArguments() ? "define i32 @main(i32 %argc, ptr %argv)" : "define i32 @main()")
           << Spaced(attributes) << " {\nentry:\n";
    if (hooks.m_Args)
    {
        m_Declarations << "declare void @agni_rt_set_args(i32, ptr)\n";
        m_Code << "  call void @agni_rt_set_args(i32 %argc, ptr %argv)\n";
    }
    if (hooks.m_IgnoreSigpipe)
    {
        m_Declarations << "declare void @agni_rt_ignore_sigpipe()\n";
        m_Code << "  call void @agni_rt_ignore_sigpipe()\n";
    }
    if (hooks.m_MainThread)
    {
        m_Declarations << "declare void @agni_rt_record_main_thread()\n";
        m_Code << "  call void @agni_rt_record_main_thread()\n";
    }
    if (hooks.m_Executable)
    {
        m_Declarations << "declare void @agni_rt_mark_executable()\n";
        m_Code << "  call void @agni_rt_mark_executable()\n";
    }
    if (!hooks.m_PanicHook.empty())
    {
        const std::string k_HookSym = FunctionName(hooks.m_PanicHook);
        m_Declarations << "declare void @agni_rt_set_panic_hook(ptr)\n";
        if (hooks.m_PanicHookExternal)
        {
            m_Declarations << "declare void " << k_HookSym << "(ptr)\n";
        }
        m_Code << "  call void @agni_rt_set_panic_hook(ptr " << k_HookSym << ")\n";
    }
    if (k_ReturnsStatus)
    {
        m_Code << "  %status = call " << ResultText(main) << ' ' << FunctionName(SymbolOf(main))
               << "()\n  ret i32 %status\n";
    }
    else if (main.m_Result->m_Kind == IrTypeNode::Kind::Int)
    {
        // SO.2 (D-B4): any integer status, converted to the C `int` exit code.
        const auto k_Bits = main.m_Result->m_Bits;
        const char* convert = k_Bits > 32 ? "trunc" : hooks.m_SignedStatus ? "sext" : "zext";
        m_Code << "  %result = call " << ResultText(main) << ' ' << FunctionName(SymbolOf(main))
               << "()\n  %status = " << convert << ' ' << main.m_Result.Text()
               << " %result to i32\n  ret i32 %status\n";
    }
    else
    {
        m_Code << "  call " << ResultText(main) << ' ' << FunctionName(SymbolOf(main)) << "()\n  ret i32 0\n";
    }
    m_Code << "}\n";
}
void TextSink::TestEntryPoint(const std::vector<Callee>& tests, const std::string& list, const Attributes& attributes)
{
    const auto k_Count = std::to_string(tests.size());
    m_Globals << "@.test.table = private unnamed_addr constant [" << k_Count << " x ptr] ";
    if (tests.empty())
    {
        m_Globals << "zeroinitializer";
    }
    for (size_t i = 0; i < tests.size(); ++i)
    {
        m_Globals << (i ? ", " : "[") << "ptr " << FunctionName(SymbolOf(tests[i]));
    }
    m_Globals << (tests.empty() ? "\n" : "]\n");
    Global("@.test.list", "private unnamed_addr constant", m_Types.Array(list.size() + 1, m_Types.I8()),
           Init::Bytes(list));
    m_Declarations << "declare i32 @agni_test_main(i32, ptr, i64, ptr, ptr)\n";
    m_Code << "define i32 @main(i32 %argc, ptr %argv)" << Spaced(attributes)
           << " {\nentry:\n  %status = call i32 @agni_test_main(i32 %argc, ptr "
              "%argv, i64 "
           << k_Count << ", ptr @.test.table, ptr @.test.list)\n  ret i32 %status\n}\n";
}
void TextSink::BenchEntryPoint(const std::vector<Callee>& benches, const std::string& list,
                               const Attributes& attributes)
{
    const auto k_Count = std::to_string(benches.size());
    m_Globals << "@.bench.table = private unnamed_addr constant [" << k_Count << " x ptr] ";
    if (benches.empty())
    {
        m_Globals << "zeroinitializer";
    }
    for (size_t i = 0; i < benches.size(); ++i)
    {
        m_Globals << (i ? ", " : "[") << "ptr " << FunctionName(SymbolOf(benches[i]));
    }
    m_Globals << (benches.empty() ? "\n" : "]\n");
    Global("@.bench.list", "private unnamed_addr constant", m_Types.Array(list.size() + 1, m_Types.I8()),
           Init::Bytes(list));
    m_Declarations << "declare i32 @agni_bench_main(i32, ptr, i64, ptr, ptr)\n";
    m_Code << "define i32 @main(i32 %argc, ptr %argv)" << Spaced(attributes)
           << " {\nentry:\n  %status = call i32 @agni_bench_main(i32 %argc, ptr "
              "%argv, i64 "
           << k_Count << ", ptr @.bench.table, ptr @.bench.list)\n  ret i32 %status\n}\n";
}
void TextSink::FuzzEntryPoint(const Callee& target, const Attributes& attributes)
{
    m_Code << "define i32 @LLVMFuzzerTestOneInput(ptr %data, i64 %size)" << Spaced(attributes)
           << " {\nentry:\n  call void " << FunctionName(SymbolOf(target)) << "(" << ParamText(target, 0) << " %data, "
           << ParamText(target, 1) << " %size)\n"
           << "  ret i32 0\n}\n";
}

void TextSink::Define(const std::string& linkage, const Callee& callee, const std::vector<Parameter>& parameters,
                      const Attributes& attributes)
{
    const auto k_Name = FunctionName(SymbolOf(callee));
    const bool k_Comdat = m_Comdats && linkage.starts_with("linkonce_odr");
    if (k_Comdat)
    {
        m_Declarations << '$' << k_Name.substr(1) << " = comdat any\n";
    }
    m_Code << "define " << linkage << ' ' << ResultText(callee) << ' ' << k_Name << '(';
    const char* separator = "";
    if (callee.m_Sret)
    {
        m_Code << SretText(callee) << " %ret";
        separator = ", ";
    }
    for (size_t i = 0; i < parameters.size(); ++i)
    {
        m_Code << separator << ParamText(callee, i) << ' ';
        if (!parameters[i].m_Attributes.Empty())
        {
            m_Code << AttributesText(parameters[i].m_Attributes) << ' ';
        }
        m_Code << parameters[i].m_Name;
        separator = ", ";
    }
    m_Code << ')';
    if (!attributes.Empty())
    {
        m_Code << ' ' << AttributesText(attributes);
    }
    m_Code << (k_Comdat ? " comdat {\n" : " {\n");
}
void TextSink::Open(const std::string&, IrType)
{
    m_Code << "entry:\n";
    m_Temporary = 0;
}
void TextSink::Close()
{
    m_Code << m_Frame.str() << m_Body.str() << "}\n\n";
    m_Frame.str("");
    m_Body.str("");
}
void TextSink::begin(const std::string& label)
{
    m_Body << label << ":\n";
}
auto TextSink::ParamRef(const std::string& name) -> Ref
{
    return Named(name);
}
auto TextSink::FrameAlloca(const std::string& slot, IrType type) -> Ref
{
    FrameLine(slot + " = alloca " + type.Text());
    return Named(slot);
}
void TextSink::FrameStore(Ref value, IrType type, Ref dest)
{
    FrameLine("store " + type.Text() + " " + Spelling(value) + ", ptr " + Spelling(dest));
}

auto TextSink::Integer(IrType, const std::string& digits) -> Ref
{
    return Named(digits);
}
auto TextSink::Floating(IrType, const std::string& bits) -> Ref
{
    return Named(bits);
}
auto TextSink::Poison(IrType) -> Ref
{
    return Named("poison");
}
auto TextSink::Boolean(bool value) -> Ref
{
    return Named(value ? "true" : "false");
}
auto TextSink::KnownBool(Ref value) const -> std::optional<bool>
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

auto TextSink::Load(IrType type, Ref from) -> Ref
{
    return Instruction("load " + type.Text() + ", ptr " + Spelling(from));
}
void TextSink::Store(IrType type, Ref value, Ref dest)
{
    Line("store " + type.Text() + " " + Spelling(value) + ", ptr " + Spelling(dest));
}
auto TextSink::NullPointer() -> Ref
{
    return Named("null");
}
auto TextSink::LoadAccess(IrType type, Ref from, unsigned align, bool isVolatile) -> Ref
{
    return Instruction(std::string("load ") + (isVolatile ? "volatile " : "") + type.Text() + ", ptr " +
                       Spelling(from) + (align ? ", align " + std::to_string(align) : std::string()));
}
void TextSink::StoreAccess(IrType type, Ref value, Ref dest, unsigned align, bool isVolatile)
{
    Line(std::string("store ") + (isVolatile ? "volatile " : "") + type.Text() + " " + Spelling(value) + ", ptr " +
         Spelling(dest) + (align ? ", align " + std::to_string(align) : std::string()));
}
auto TextSink::AtomicLoad(IrType type, Ref from, unsigned align, AtomicOrder order) -> Ref
{
    return Instruction("load atomic " + type.Text() + ", ptr " + Spelling(from) + " " + Lowering::Text(order) +
                       ", align " + std::to_string(align));
}
void TextSink::AtomicStore(IrType type, Ref value, Ref dest, unsigned align, AtomicOrder order)
{
    Line("store atomic " + type.Text() + " " + Spelling(value) + ", ptr " + Spelling(dest) + " " +
         Lowering::Text(order) + ", align " + std::to_string(align));
}
auto TextSink::AtomicRmw(enum AtomicRmw op, IrType type, Ref dest, Ref value, unsigned align, AtomicOrder order) -> Ref
{
    return Instruction(std::string("atomicrmw ") + Lowering::Text(op) + " ptr " + Spelling(dest) + ", " + type.Text() +
                       " " + Spelling(value) + " " + Lowering::Text(order) + ", align " + std::to_string(align));
}
auto TextSink::Cmpxchg(IrType type, Ref dest, Ref expected, Ref desired, unsigned align, AtomicOrder success,
                       AtomicOrder failure, bool weak) -> Ref
{
    return Instruction(std::string("cmpxchg ") + (weak ? "weak " : "") + "ptr " + Spelling(dest) + ", " + type.Text() +
                       " " + Spelling(expected) + ", " + type.Text() + " " + Spelling(desired) + " " +
                       Lowering::Text(success) + " " + Lowering::Text(failure) + ", align " + std::to_string(align));
}
void TextSink::Fence(AtomicOrder order, bool singleThread)
{
    Line(std::string("fence ") + (singleThread ? "syncscope(\"singlethread\") " : "") + Lowering::Text(order));
}
void TextSink::BlackBoxBarrier(Ref pointer)
{
    if (!pointer)
    {
        Line("call void asm sideeffect \"\", \"~{memory}\"()");
        return;
    }
    Line("call void asm sideeffect \"\", \"r,~{memory}\"(ptr " + Spelling(pointer) + ")");
}
void TextSink::SpinLoop()
{
    if (m_Triple.starts_with("x86_64") || m_Triple.starts_with("i686") || m_Triple.starts_with("i386"))
    {
        if (!m_DeclaredX86Pause)
        {
            m_DeclaredX86Pause = true;
            m_Declarations << "declare void @llvm.x86.sse2.pause()\n";
        }
        Line("call void @llvm.x86.sse2.pause()");
        return;
    }
    if (m_Triple.starts_with("aarch64") || m_Triple.starts_with("arm64"))
    {
        Line("call void asm sideeffect \"isb\", \"~{memory}\"()");
        return;
    }
    Line("call void asm sideeffect \"\", \"~{memory}\"()");
}
auto TextSink::Gep(IrType source, Ref base, const std::vector<std::pair<IrType, Ref>>& indices, bool inbounds) -> Ref
{
    // W1b (capi-audit): the LlvmSink's IRBuilder folds a GEP on a global, on null
    // or on such a fold with constant indices into a DataLayout-free constant
    // expression. Spell the same constant expression here, so the parser builds
    // it through the same fold; an instruction would be folded by instsimplify
    // with the DataLayout to an `i8` offset instead. The number stays used, as
    // the IRBuilder's name counter does.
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
    return Instruction(k_Head + operands);
}
auto TextSink::Folded(Ref value) const -> bool
{
    return Spelling(value).starts_with("getelementptr ");
}
auto TextSink::Icmp(Pred pred, IrType type, Ref a, Ref b) -> Ref
{
    return Instruction(std::string("icmp ") + Lowering::Text(pred) + " " + type.Text() + " " + Spelling(a) + ", " +
                       Spelling(b));
}
auto TextSink::Fcmp(FPred pred, IrType type, Ref a, Ref b) -> Ref
{
    return Instruction(std::string("fcmp ") + Lowering::Text(pred) + " " + type.Text() + " " + Spelling(a) + ", " +
                       Spelling(b));
}
auto TextSink::Select(IrType type, Ref condition, Ref a, Ref b) -> Ref
{
    const std::string k_Truth =
        type->m_Kind == IrTypeNode::Kind::Vector ? "<" + std::to_string(type->m_Length) + " x i1>" : std::string("i1");
    return Instruction("select " + k_Truth + " " + Spelling(condition) + ", " + type.Text() + " " + Spelling(a) + ", " +
                       type.Text() + " " + Spelling(b));
}
auto TextSink::ExtractElement(IrType vector, Ref value, Ref index) -> Ref
{
    return Instruction("extractelement " + vector.Text() + " " + Spelling(value) + ", i64 " + Spelling(index));
}
auto TextSink::InsertElement(IrType vector, Ref value, Ref element, Ref index) -> Ref
{
    return Instruction("insertelement " + vector.Text() + " " + Spelling(value) + ", " + vector->m_Element.Text() +
                       " " + Spelling(element) + ", i64 " + Spelling(index));
}
auto TextSink::Shuffle(IrType vector, Ref a, Ref b, IrType result, const std::vector<uint32_t>& mask) -> Ref
{
    std::string out = "shufflevector " + vector.Text() + " " + Spelling(a) + ", " + vector.Text() + " " + Spelling(b) +
                      ", <" + std::to_string(result->m_Length) + " x i32> <";
    for (size_t i = 0; i < mask.size(); ++i)
    {
        out += (i ? ", i32 " : "i32 ") + std::to_string(mask[i]);
    }
    return Instruction(out + ">");
}
auto TextSink::Binary(BinOp op, IrType type, Ref a, Ref b) -> Ref
{
    return Instruction(std::string(Lowering::Text(op)) + " " + type.Text() + " " + Spelling(a) + ", " + Spelling(b));
}
auto TextSink::Fneg(IrType type, Ref a) -> Ref
{
    return Instruction("fneg " + type.Text() + " " + Spelling(a));
}
auto TextSink::Cast(CastOp op, IrType from, Ref value, IrType to) -> Ref
{
    return Instruction(std::string(Lowering::Text(op)) + " " + from.Text() + " " + Spelling(value) + " to " +
                       to.Text());
}
auto TextSink::Extract(IrType aggregate, Ref value, size_t index) -> Ref
{
    return Instruction("extractvalue " + aggregate.Text() + " " + Spelling(value) + ", " + std::to_string(index));
}
auto TextSink::Insert(IrType aggregate, Ref value, IrType elementType, Ref element, size_t index) -> Ref
{
    return Instruction("insertvalue " + aggregate.Text() + " " + Spelling(value) + ", " + elementType.Text() + " " +
                       Spelling(element) + ", " + std::to_string(index));
}
auto TextSink::Phi(IrType type, const std::vector<std::pair<Ref, std::string>>& incoming) -> Ref
{
    std::string instructionText = "phi " + type.Text();
    for (size_t i = 0; i < incoming.size(); ++i)
    {
        instructionText += i ? ", [ " : " [ ";
        instructionText += Spelling(incoming[i].first);
        instructionText += ", %";
        instructionText += incoming[i].second;
        instructionText += " ]";
    }
    return Instruction(instructionText);
}
auto TextSink::Call(const Callee& callee, const std::vector<Ref>& arguments, Ref sret) -> Ref
{
    return CallText(callee, FunctionName(SymbolOf(callee)), arguments, sret);
}
auto TextSink::Vtable(const std::string& name, bool comdat, const std::vector<Callee>& slots,
                      const std::vector<uint64_t>& words) -> Ref
{
    const auto k_Spelled = FunctionName(name);
    if (comdat && m_Comdats)
    {
        m_Declarations << '$' << k_Spelled.substr(1) << " = comdat any\n";
    }
    const size_t k_Count = slots.size() + words.size();
    m_Globals << k_Spelled << " = " << (comdat ? "linkonce_odr hidden" : "internal") << " constant [" << k_Count
              << " x ptr] ";
    if (k_Count == 0)
    {
        m_Globals << "zeroinitializer";
    }
    for (size_t i = 0; i < slots.size(); ++i)
    {
        m_Globals << (i ? ", " : "[") << "ptr "
                  << (slots[i].m_Name.empty() ? std::string("null") : FunctionName(SymbolOf(slots[i])));
    }
    for (size_t i = 0; i < words.size(); ++i)
    {
        m_Globals << (i || !slots.empty() ? ", " : "[") << "ptr inttoptr (i64 " << words[i] << " to ptr)";
    }
    m_Globals << (k_Count == 0 ? "" : "]") << (comdat && m_Comdats ? ", comdat\n" : "\n");
    return Named(k_Spelled);
}
auto TextSink::FunctionAddress(const Callee& callee) -> Ref
{
    return Named(FunctionName(SymbolOf(callee)));
}
auto TextSink::CallIndirect(const Callee& callee, Ref target, const std::vector<Ref>& arguments, Ref sret) -> Ref
{
    return CallText(callee, Spelling(target), arguments, sret);
}
auto TextSink::CallText(const Callee& callee, const std::string& target, const std::vector<Ref>& arguments, Ref sret)
    -> Ref
{
    std::string args;
    if (callee.m_Sret)
    {
        args = SretText(callee) + " " + Spelling(sret);
    }
    for (size_t i = 0; i < arguments.size(); ++i)
    {
        args.append(args.empty() ? "" : ", ").append(ParamText(callee, i)).append(" ").append(Spelling(arguments[i]));
    }
    std::string shape;
    if (callee.m_Variadic)
    {
        // H9.1a: a variadic call spells the callee's function type: `call i32 (ptr,
        // ...) @f(..)`.
        shape = " (";
        if (callee.m_Sret)
        {
            shape += "ptr, ";
        }
        for (size_t i = 0; i < callee.m_Fixed; ++i)
        {
            shape += callee.m_Params[i].Text() + ", ";
        }
        shape += "...)";
    }
    const auto k_InstructionText = "call " + ResultText(callee) + shape + ' ' + target + "(" + args + ")";
    if (callee.m_Result == m_Types.VoidType())
    {
        Line(k_InstructionText);
        return {};
    }
    return Instruction(k_InstructionText);
}

void TextSink::Br(const std::string& target)
{
    Line("br label %" + target);
}
void TextSink::CondBr(Ref condition, const std::string& yes, const std::string& no)
{
    Line("br i1 " + Spelling(condition) + ", label %" + yes + ", label %" + no);
}
void TextSink::CondBrWeighted(Ref condition, const std::string& yes, const std::string& no, uint32_t yesWeight,
                              uint32_t noWeight)
{
    const auto [k_It, k_Inserted] =
        m_BranchWeightIds.emplace(std::make_pair(yesWeight, noWeight), m_BranchWeights.size());
    if (k_Inserted)
    {
        m_BranchWeights.emplace_back(yesWeight, noWeight);
    }
    Line("br i1 " + Spelling(condition) + ", label %" + yes + ", label %" + no + ", !prof !" +
         std::to_string(k_It->second));
}
void TextSink::Switch(IrType type, Ref value, const std::string& otherwise,
                      const std::vector<std::pair<Ref, std::string>>& cases)
{
    std::string instructionText = "switch " + type.Text() + " " + Spelling(value) + ", label %" + otherwise + " [";
    for (const auto& [k_Match, k_Target] : cases)
    {
        instructionText += " " + type.Text() + " " + Spelling(k_Match) + ", label %" + k_Target;
    }
    Line(instructionText + " ]");
}
void TextSink::Ret(IrType type, Ref value)
{
    Line("ret " + type.Text() + " " + Spelling(value));
}
void TextSink::RetVoid()
{
    Line("ret void");
}
void TextSink::Unreachable()
{
    Line("unreachable");
}
} // namespace Agni::Lowering
