#include "sema/DeclarationIndex.hpp"

#include <exception>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>

#include "arch_intrinsics.hpp"
#include "language/BuiltinRoles.hpp"
#include "model/Function.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/Unit.hpp"
#include "sema/Context.hpp"
#include "source/SourceFile.hpp"

namespace Agni
{
namespace
{

static_assert(std::is_same_v<decltype(Program::m_CheckIndex), const CheckIndex*>);
static_assert(!std::is_copy_constructible_v<CheckIndex>);
static_assert(!std::is_move_constructible_v<CheckIndex>);
static_assert(!std::is_copy_constructible_v<DeclarationIndex>);

void Require(bool condition, const char* message)
{
    if (!condition)
    {
        throw std::runtime_error(message);
    }
}

auto AddUnit(Program& program, std::string_view name, bool shipped = false) -> Unit&
{
    auto& unit = *program.m_Units.emplace_back(std::make_unique<Unit>());
    unit.m_Module.m_Name = name;
    unit.m_ShippedStd = shipped;
    return unit;
}

void TestDeclarations()
{
    Program program;
    auto& first = AddUnit(program, "shared");
    auto& second = AddUnit(program, "shared");
    const auto& arch = AddUnit(program, arch_modules.front().path, true);
    AddUnit(program, arch_modules.front().path);
    const auto& fast = AddUnit(program, k_FastMathModule, true);
    AddUnit(program, k_FastMathModule);
    auto& module = first.m_Module;
    module.m_Functions.resize(2);
    auto& function = module.m_Functions[0];
    function.m_Name = "Item.visit";
    function.m_ConformanceStatement = 0;
    module.m_Functions[1].m_Name = "visit";
    auto& other = second.m_Module.m_Functions.emplace_back();
    other.m_Name = function.m_Name;

    CheckIndex scope(program);
    const DeclarationIndex& index = scope.Declarations();
    Require(program.m_CheckIndex == &scope && !scope.BodyDeclarations(),
            "body tables published before conformance registration");
    const auto k_Units = index.UnitsNamed("shared");
    Require(k_Units.size() == 2 && k_Units.front() == &first && k_Units.back() == &second,
            "duplicate module order changed");
    Require(index.UnitsNamed("missing").empty(), "unknown module matched");
    Require(index.ArchOwner(0) == &arch.m_Module && index.FastMathOwner() == &fast.m_Module,
            "overlay acquired a shipped module role");
    Require(index.UnitFor(module) == &first && index.UnitFor(&other) == &second &&
                index.UnitFor(&module.m_Functions.back()) == &first,
            "function range ownership mismatch");
    Require(!DeclarationIndex::IsDeclaredFunction(module, &other) &&
                !DeclarationIndex::IsDeclaredFunction(fast.m_Module, &function),
            "unrelated function matched a declaration range");

    // Registration can synthesize methods between construction and body checking.
    auto& synthesized = *module.m_SynthesizedMethods.emplace_back(std::make_unique<Function>());
    synthesized.m_Name = function.m_Name;
    synthesized.m_ConformanceStatement = 1;
    program.m_ConformanceMethods[{nullptr, "Item", "impl", "visit"}] = {&function, &module};
    scope.PrepareBodies();
    Require(scope.BodyDeclarations() == &index, "body index missing");
    const auto k_Matches = index.FunctionsNamed(&module, "Item.visit");
    const auto k_Methods = index.ImplementationsNamed(&module, "visit");
    Require(k_Matches.size() == 2 && k_Matches.front() == &function && k_Matches.back() == &synthesized &&
                k_Methods.size() == 2 && k_Methods.front() == &function && k_Methods.back() == &synthesized,
            "method lookup changed declaration or synthesis order");
    Require(index.FunctionsNamed(&module, "visit").size() == 1 &&
                index.ImplementationsNamed(&second.m_Module, "visit").empty(),
            "method and function lookup were conflated");
    Require(!index.UnitFor(&synthesized) && !DeclarationIndex::IsDeclaredFunction(module, &synthesized),
            "synthesized function acquired a declaration slot");
    Require(index.HasConformanceMethod("Item", "visit") && !index.HasConformanceMethod("Other", "visit"),
            "conformance lookup ignored target");
}

void TestLifetime()
{
    Program program;
    Source source;
    source.m_Text = "first";
    std::string original;
    {
        const CheckIndex k_Outer(program);
        original = k_Outer.EditHash(source);
        struct Interrupted : std::exception
        {
        };
        try
        {
            const CheckIndex k_Inner(program, CheckIndex::Start::Bodies);
            Require(program.m_CheckIndex == &k_Inner && k_Inner.BodyDeclarations(),
                    "body-only check did not install its own index");
            throw Interrupted{};
        }
        catch (const Interrupted&)
        {
            Require(program.m_CheckIndex == &k_Outer && !k_Outer.BodyDeclarations(),
                    "failed nested check did not restore the enclosing scope");
        }
        Require(original == k_Outer.EditHash(source), "diagnostic memo changed");
    }
    Require(!program.m_CheckIndex, "dangling index after check");
    source.m_Text = "second";
    const CheckIndex k_Next(program);
    Require(k_Next.EditHash(source) != original, "editor check reused a hash from an earlier scope");
}

} // namespace
} // namespace Agni

auto main() -> int
{
    try
    {
        Agni::TestDeclarations();
        Agni::TestLifetime();
    }
    catch (const std::exception& error)
    {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
