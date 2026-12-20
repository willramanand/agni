#include <cstddef>
#include <cstdio>
#include <exception>
#include <memory>
#include <string>
#include <type_traits>
#include <utility>

#include "language/BuiltinRoles.hpp"
#include "language/LangItems.hpp"
#include "model/Arena.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/Traits.hpp"
#include "model/Type.hpp"
#include "model/TypeName.hpp"
#include "model/Unit.hpp"
#include "model/WideConstant.hpp"
#include "source/SourceFile.hpp"

namespace
{
using Agni::AstArena;
using Agni::BuiltinFamily;
using Agni::Expr;
using Agni::Function;
using Agni::Program;
using Agni::Type;

static_assert(sizeof(Agni::TypeName) == sizeof(void*));
static_assert(sizeof(Agni::CompactType) == sizeof(void*));
static_assert(sizeof(Agni::E) == sizeof(void*));
static_assert(alignof(Agni::WideConstant) == 16);
static_assert(!std::is_copy_constructible_v<Agni::E>);
static_assert(std::is_nothrow_move_constructible_v<Agni::E>);
static_assert(!std::is_move_constructible_v<AstArena>);
static_assert(std::is_aggregate_v<Program>);

auto TypeIdentity() -> bool
{
    Agni::ResetTypeInterning();
    Type lane("i32");
    const auto k_First = Type::Array(lane, 4);
    const auto k_Second = Type::Array(lane, 4);
    if (k_First.m_Element != k_Second.m_Element || k_First.m_Length != 4 || !k_First.m_Element ||
        k_First.m_Element->m_Name != "i32")
    {
        return false;
    }
    Type text("example.Text");
    if (text.StringView())
    {
        return false;
    }
    text.m_Traits = std::make_shared<Agni::TypeTraits>();
    text.m_Traits->m_Literal = Agni::LiteralRole::Text;
    auto result = Type::Result(k_First, text);
    Agni::ResetTypeInterning();
    return Agni::InternedTypeNameBytes() == 0 && result.m_Element && result.m_Element->m_Element == k_First.m_Element &&
           result.m_Error && result.m_Error->StringView() && !result.m_Error->CString();
}

auto DeclarationIdentity() -> bool
{
    Program program;
    auto& unit = *program.m_Units.emplace_back(std::make_unique<Agni::Unit>());
    unit.m_Storage = std::make_unique<Agni::Source>();
    unit.m_Source = unit.m_Storage.get();
    auto& declarations = unit.m_Module.m_Functions;
    declarations.resize(2);
    for (Function& fn : declarations)
    {
        fn.m_Name = Agni::k_BuiltinRoles.front().m_Name;
        fn.m_Builtin = true;
        fn.m_BuiltinSlot = 0;
    }
    const Function* original = &declarations.front();
    program.m_BuiltinDeclarations[0] = original;
    auto& interfaces = unit.m_Module.m_Interfaces;
    interfaces.resize(2);
    constexpr auto k_Role = Agni::LangItem::Add;
    program.m_LangInterfaces[static_cast<std::size_t>(k_Role)] = &interfaces[0];

    Program moved = std::move(program);
    if (moved.m_Units.front().get() != &unit || unit.m_Source != unit.m_Storage.get() ||
        moved.BuiltinFamily(*original) != BuiltinFamily::Memory ||
        moved.BuiltinFamily(declarations.back()) != BuiltinFamily::None ||
        moved.OperatorRole(&interfaces[0]) != k_Role || moved.OperatorRole(&interfaces[1]) != Agni::LangItem::Count)
    {
        return false;
    }
    // A recheck can bind the same slot to a different declaration.
    moved.m_BuiltinDeclarations[0] = &declarations.back();
    return moved.BuiltinFamily(*original) == BuiltinFamily::None &&
           moved.BuiltinFamily(declarations.back()) == BuiltinFamily::Memory;
}

auto ArenaLifetime() -> bool
{
    std::weak_ptr<AstArena> current;
    std::weak_ptr<AstArena> retained;
    bool releasedBeforeArenas = false;
    {
        Agni::Module module;
        current = Agni::EnsureArena(module);
        retained = module.m_RetainedArenas.emplace_back(std::make_shared<AstArena>());
        auto& function = module.m_Functions.emplace_back();
        {
            Agni::AstArenaScope scope(module.m_Arena.get());
            function.m_Body = Agni::MakeStmt();
            function.m_Body->m_Kind = Agni::Stmt::Kind::Return;
            function.m_Body->m_Expr = Agni::MakeExpr();
            function.m_Body->m_Expr->m_Kind = Expr::Kind::Integer;
            function.m_Body->m_Expr->m_Text = "7";
        }
        auto* node = function.m_Body->m_Expr.Get();
        // Heap-owned nodes must be destroyed while both arenas still exist.
        auto& root = module.m_Constants.emplace_back().m_Expr;
        root = Agni::MakeExpr();
        root->m_Count = std::shared_ptr<const Expr>(new Expr(),
                                                    [&](const Expr* expr)
                                                    {
                                                        releasedBeforeArenas =
                                                            !current.expired() && !retained.expired();
                                                        delete expr;
                                                    });
        Agni::Module moved = std::move(module);
        auto& body = moved.m_Functions.front().m_Body;
        if (!body.IsArena() || body->m_Expr.Get() != node || node->m_Text != "7" ||
            moved.m_Constants.front().m_Expr.IsArena())
        {
            return false;
        }
    }
    return releasedBeforeArenas && current.expired() && retained.expired();
}
} // namespace

auto main() -> int
{
    try
    {
        if (!TypeIdentity())
        {
            std::fputs("type identity or reset lifetime failed\n", stderr);
            return 1;
        }
        if (!DeclarationIdentity())
        {
            std::fputs("declaration binding failed\n", stderr);
            return 1;
        }
        if (!ArenaLifetime())
        {
            std::fputs("module arena lifetime failed\n", stderr);
            return 1;
        }
        return 0;
    }
    catch (const std::exception& error)
    {
        std::fprintf(stderr, "%s\n", error.what());
        return 1;
    }
}
