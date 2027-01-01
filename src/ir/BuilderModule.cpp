#include "ir/Builder.hpp"

#include <cstddef>
#include <cstdint>
#include <iomanip>
#include <optional>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include "ir/Sink.hpp"

namespace Agni::Lowering
{
namespace
{
auto Integer(IrType type) -> bool
{
    return type->m_Kind == IrTypeNode::Kind::Int;
}
auto Floating(IrType type) -> bool
{
    return type->m_Kind == IrTypeNode::Kind::Float || type->m_Kind == IrTypeNode::Kind::Double ||
           type->m_Kind == IrTypeNode::Kind::Half || type->m_Kind == IrTypeNode::Kind::BFloat;
}
} // namespace
// Every byte as `\hh`, then the terminating NUL.
static auto EscapeBytes(const std::string& bytes) -> std::string
{
    std::ostringstream out;
    for (const char k_Raw : bytes)
    {
        out << '\\' << std::hex << std::setw(2) << std::setfill('0')
            << static_cast<unsigned>(static_cast<unsigned char>(k_Raw));
    }
    out << "\\00";
    return out.str();
}
static void InitMismatch(const IrTypes& types, const std::string& expected, IrType got)
{
    types.Fail("internal error: IR type mismatch: initializer: expected " + expected + ", got " + got.Text());
}
auto CheckInit(const IrTypes& types, IrType type, const Init& init) -> bool
{
    if (types.HasError())
    {
        return false;
    }
    if (!type)
    {
        types.FailNullType();
        return false;
    }
    switch (init.m_Kind)
    {
    case Init::Kind::Integer:
        if (!Integer(type))
        {
            InitMismatch(types, "an integer type", type);
            return false;
        }
        return true;
    case Init::Kind::Floating:
        if (!Floating(type))
        {
            InitMismatch(types, "float or double", type);
            return false;
        }
        return true;
    case Init::Kind::Zero:
        if (type->m_Kind == IrTypeNode::Kind::Void)
        {
            InitMismatch(types, "a sized type", type);
            return false;
        }
        return true;
    case Init::Kind::Bytes:
        if (type->m_Kind != IrTypeNode::Kind::Array || type->m_Element != types.I8() ||
            type->m_Length != init.m_Text.size() + 1)
        {
            InitMismatch(types, "[" + std::to_string(init.m_Text.size() + 1) + " x i8]", type);
            return false;
        }
        return true;
    case Init::Kind::Array:
        if (type->m_Kind != IrTypeNode::Kind::Array || type->m_Element != init.m_Element ||
            type->m_Length != init.m_Elements.size())
        {
            InitMismatch(types,
                         "[" + std::to_string(init.m_Elements.size()) + " x " +
                             (init.m_Element ? init.m_Element.Text() : std::string("nothing")) + "]",
                         type);
            return false;
        }
        for (const auto& element : init.m_Elements)
        {
            if (!CheckInit(types, init.m_Element, element))
            {
                return false;
            }
        }
        return true;
    case Init::Kind::Address:
        if (type != types.Ptr())
        {
            InitMismatch(types, "ptr", type);
            return false;
        }
        return true;
    case Init::Kind::Struct:
        if (!init.m_Element || init.m_Element->m_Kind != IrTypeNode::Kind::Struct || type != init.m_Element ||
            type->m_Fields.size() != init.m_Elements.size())
        {
            InitMismatch(types, init.m_Element ? init.m_Element.Text() : std::string("struct"), type);
            return false;
        }
        for (size_t i = 0; i < init.m_Elements.size(); ++i)
        {
            if (!CheckInit(types, type->m_Fields[i], init.m_Elements[i]))
            {
                return false;
            }
        }
        return true;
    }
    types.Fail("internal error: unknown initializer kind");
    return false;
}
auto InitSpelling(const Init& init) -> std::optional<std::string>
{
    switch (init.m_Kind)
    {
    case Init::Kind::Integer:
    case Init::Kind::Floating:
        return init.m_Text;
    case Init::Kind::Zero:
        return std::string("zeroinitializer");
    case Init::Kind::Bytes:
        return "c\"" + EscapeBytes(init.m_Text) + "\"";
    case Init::Kind::Array:
    {
        std::string text = "[";
        for (size_t i = 0; i < init.m_Elements.size(); ++i)
        {
            const auto k_Element = InitSpelling(init.m_Elements[i]);
            if (!k_Element)
            {
                return std::nullopt;
            }
            text.append(i ? ", " : "").append(init.m_Element.Text()).append(" ").append(*k_Element);
        }
        return text + "]";
    }
    case Init::Kind::Address:
        return init.m_Text;
    case Init::Kind::Struct:
    {
        std::string text = "{ ";
        for (size_t i = 0; i < init.m_Elements.size(); ++i)
        {
            const auto k_Field = InitSpelling(init.m_Elements[i]);
            if (!k_Field)
            {
                return std::nullopt;
            }
            text.append(i ? ", " : "").append(init.m_Element->m_Fields[i].Text()).append(" ").append(*k_Field);
        }
        return text + " }";
    }
    }
    return std::nullopt;
}
auto InitText(const IrTypes& types, IrType type, const Init& init) -> std::string
{
    if (!CheckInit(types, type, init))
    {
        return {};
    }
    const auto k_Spelled = InitSpelling(init);
    if (!k_Spelled)
    {
        types.Fail("internal error: unknown initializer kind");
        return {};
    }
    return *k_Spelled;
}
auto ModuleBuilder::Global(const std::string& name, const std::string& linkage, IrType type, const Init& init) -> Addr
{
    if (!CheckInit(m_Types, type, init))
    {
        return {};
    }
    const auto k_Ref = m_Sink.Global(name, linkage, type, init);
    return {k_Ref, type, k_Ref};
}
auto ModuleBuilder::ExternalGlobal(const std::string& name, IrType type, bool dllimport) -> Addr
{
    if (HasError())
    {
        return {};
    }
    if (!type)
    {
        m_Types.FailNullType();
        return {};
    }
    const auto k_Ref = m_Sink.ExternalGlobal(name, type, dllimport);
    return {k_Ref, type, k_Ref};
}
auto ModuleBuilder::StaticStorage(const std::string& name, IrType value, uint64_t size, const std::string* image,
                                  bool define, bool writable, uint64_t align, ThreadLocal tls) -> Addr
{
    if (HasError())
    {
        return {};
    }
    if (!value)
    {
        m_Types.FailNullType();
        return {};
    }
    const auto k_Storage = m_Types.Array(size, m_Types.I8());
    // The image byte by byte (Init::bytes would append a NUL); an empty image is
    // all zero.
    Init init = Init::Zero();
    if (define)
    {
        if (image && !image->empty())
        {
            std::vector<Init> bytes;
            bytes.reserve(image->size());
            for (const char k_Byte : *image)
            {
                bytes.push_back(Init::Integer(std::to_string(static_cast<unsigned char>(k_Byte))));
            }
            init = Init::Array(m_Types.I8(), std::move(bytes));
        }
        if (!CheckInit(m_Types, k_Storage, init))
        {
            return {};
        }
    }
    const auto k_Ref = m_Sink.StaticStorage(name, k_Storage, define ? &init : nullptr, writable, align, tls);
    return {k_Ref, value, k_Ref};
}
auto ModuleBuilder::Vtable(const std::string& name, bool comdat, const std::vector<Callee>& slots,
                           const std::vector<uint64_t>& words) -> Addr
{
    if (HasError())
    {
        return {};
    }
    const auto k_Type = m_Types.Array(slots.size() + words.size(), m_Types.Ptr());
    const auto k_Ref = m_Sink.Vtable(name, comdat, slots, words);
    return {k_Ref, k_Type, k_Ref};
}
auto ModuleBuilder::FunctionAddress(const struct Callee& callee) -> Value
{
    if (HasError())
    {
        return {};
    }
    return {m_Types.Ptr(), m_Sink.FunctionAddress(callee)};
}
void ModuleBuilder::EntryPoint(const struct Callee& main, const StartupHooks& hooks)
{
    if (HasError())
    {
        return;
    }
    const bool k_ReturnsStatus = main.m_Result && main.m_Result->m_Kind == IrTypeNode::Kind::Int;
    if (!main.m_Params.empty() || main.m_Sret || (!k_ReturnsStatus && main.m_Result != m_Types.VoidType()))
    {
        TypeMismatch(m_Types, "entry point @" + main.m_Name, "() -> void or an integer",
                     main.m_Result ? main.m_Result.Text() : "nothing", "main");
        return;
    }
    // `define i32 @main()`: the call and the `ret`, plus one call per startup
    // hook.
    ++m_Counted.m_Functions;
    const bool k_Converts = k_ReturnsStatus && main.m_Result->m_Bits != 32; // sext / zext / trunc
    m_Counted.m_Instructions += 2 + static_cast<size_t>(k_Converts) + static_cast<size_t>(hooks.m_Args) +
                                static_cast<size_t>(hooks.m_IgnoreSigpipe) + static_cast<size_t>(hooks.m_MainThread) +
                                static_cast<size_t>(hooks.m_Executable) +
                                static_cast<size_t>(!hooks.m_PanicHook.empty());
    m_Sink.EntryPoint(main, m_EveryFunction, hooks);
}
void ModuleBuilder::TestEntryPoint(const std::vector<Callee>& tests, const std::string& list)
{
    if (HasError())
    {
        return;
    }
    for (const auto& test : tests)
    {
        if (!test.m_Params.empty() || test.m_Sret || test.m_Result != m_Types.VoidType())
        {
            TypeMismatch(m_Types, "test @" + test.m_Name, "() -> void",
                         test.m_Result ? test.m_Result.Text() : "nothing", "main");
            return;
        }
    }
    // `define i32 @main(i32, ptr)`: the runtime call and the `ret`; the table +
    // list globals.
    ++m_Counted.m_Functions;
    m_Counted.m_Instructions += 2;
    m_Sink.TestEntryPoint(tests, list, m_EveryFunction);
}
void ModuleBuilder::BenchEntryPoint(const std::vector<Callee>& benches, const std::string& list)
{
    if (HasError())
    {
        return;
    }
    for (const auto& bench : benches)
    {
        if (bench.m_Params.size() != 1 || bench.m_Params[0] != m_Types.Ptr() || bench.m_Sret ||
            bench.m_Result != m_Types.VoidType())
        {
            TypeMismatch(m_Types, "bench @" + bench.m_Name, "(ptr) -> void",
                         bench.m_Result ? bench.m_Result.Text() : "nothing", "main");
            return;
        }
    }
    ++m_Counted.m_Functions;
    m_Counted.m_Instructions += 2;
    m_Sink.BenchEntryPoint(benches, list, m_EveryFunction);
}
void ModuleBuilder::FuzzEntryPoint(const struct Callee& target)
{
    if (HasError())
    {
        return;
    }
    // A Slice<u8> view parameter is split into `(ptr, i64)`.
    if (target.m_Params.size() != 2 || target.m_Params[0] != m_Types.Ptr() || target.m_Params[1] != m_Types.I64() ||
        target.m_Sret || target.m_Result != m_Types.VoidType())
    {
        TypeMismatch(m_Types, "fuzz target @" + target.m_Name, "(ptr, i64) -> void",
                     target.m_Result ? target.m_Result.Text() : "nothing", "LLVMFuzzerTestOneInput");
        return;
    }
    // The call and the `ret`.
    ++m_Counted.m_Functions;
    m_Counted.m_Instructions += 2;
    m_Sink.FuzzEntryPoint(target, m_EveryFunction);
}
void ModuleBuilder::DefineType(IrType named, IrType body)
{
    if (HasError())
    {
        return;
    }
    if (!named || !body)
    {
        m_Types.FailNullType();
        return;
    }
    const auto* fields = m_Types.Fields(body);
    if (!fields || body->m_Named)
    {
        m_Types.Fail("internal error: IR type mismatch: body of " + named.Text() + ": expected a literal struct, got " +
                     body.Text());
        return;
    }
    m_Types.SetBody(named, *fields);
    if (HasError())
    {
        return;
    }
    m_Sink.NamedType(named, body);
}
void ModuleBuilder::Declare(const struct Callee& callee)
{
    if (HasError())
    {
        return;
    }
    auto [found, inserted] = m_Callees.emplace(callee.m_Name, callee);
    if (!inserted && !(found->second == callee))
    {
        m_Types.Fail("internal error: IR type mismatch: two signatures for @" + callee.m_Name);
    }
}
auto ModuleBuilder::LookupCallee(const std::string& name) -> const struct Callee&
{
    if (HasError())
    {
        return m_InvalidCallee;
    }
    auto found = m_Callees.find(name);
    if (found == m_Callees.end())
    {
        auto external = m_Resolve ? m_Resolve(name) : std::nullopt;
        if (!external)
        {
            // RF1.i (D-C376): resolve may instead register a definition of this
            // module itself (a whole-program function lowered on first reference).
            if (const auto k_Local = m_Callees.find(name); k_Local != m_Callees.end())
            {
                return k_Local->second;
            }
            m_Types.Fail("internal error: IR type mismatch: call to undeclared @" + name);
            return m_InvalidCallee;
        }
        // resolve() may register further signatures (none under this name): emplace
        // after it.
        found = m_Callees.emplace(name, std::move(*external)).first;
        m_Sink.DeclareExternal(found->second);
    }
    return found->second;
}
auto ModuleBuilder::External(const struct Callee& callee) -> const struct Callee&
{
    if (HasError())
    {
        return m_InvalidCallee;
    }
    auto [found, inserted] = m_Callees.emplace(callee.m_Name, callee);
    if (inserted)
    {
        m_Sink.DeclareExternal(callee);
    }
    else if (!(found->second == callee))
    {
        m_Types.Fail("internal error: IR type mismatch: two signatures for @" + callee.m_Name);
        return m_InvalidCallee;
    }
    return found->second;
}
auto ModuleBuilder::Intrinsic(const struct Callee& callee) -> const struct Callee&
{
    if (HasError())
    {
        return m_InvalidCallee;
    }
    auto [found, inserted] = m_Callees.emplace(callee.m_Name, callee);
    if (inserted)
    {
        m_Sink.Declare(callee);
    }
    else if (!(found->second == callee))
    {
        m_Types.Fail("internal error: IR type mismatch: two signatures for @" + callee.m_Name);
        return m_InvalidCallee;
    }
    return found->second;
}
} // namespace Agni::Lowering
