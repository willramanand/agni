#include "sema/body/Completion.hpp"

#include <exception>
#include <iostream>
#include <string>

#include "analysis/ResolutionIndex.hpp"
#include "CheckedModule.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "sema/body/BindingScopes.hpp"
#include "sema/body/Symbols.hpp"
#include "source/SourceFile.hpp"

namespace Agni
{
namespace
{
using Testing::Require;
void TestProbeScope()
{
    ResolutionIndex index;
    auto program = Testing::CheckModule("");
    auto& unit = *program.m_Units.front();
    const Unit k_Other;
    Source source;
    source.m_Text = "value";
    BindingScopes scopes;
    BodySymbols symbols(program, unit, source, scopes);
    const std::string k_Probe(k_ProbeIdentifier);
    Require(!OpenProbe(program, unit, k_Probe), "probe without an editor index");
    program.m_Resolutions = &index;
    Require(!OpenProbe(program, unit, k_Probe), "probe during ordinary checking");
    index.m_Probing = true;
    Require(!OpenProbe(program, k_Other, k_Probe) && !OpenProbe(program, unit, k_Probe + ".part") &&
                OpenProbe(program, unit, "prefix." + k_Probe),
            "probe admitted a non-root or non-final segment");
    symbols.Bind("module_level", Type{"u32"}, false, {});
    scopes.Push();
    symbols.Bind("value", Type{"u32"}, false, {0, 5});
    symbols.Bind("outer", Type{"u32"}, false, {});
    scopes.Push();
    symbols.Bind("value", Type{"bool"}, true, {0, 5});
    symbols.Bind("alpha", Type{"bool"}, false, {});
    ProbeName(program, unit, scopes, symbols, k_Probe);
    const auto& locals = index.m_Probe.m_Locals;
    Require(index.m_Probe.m_Kind == CompletionProbe::Kind::Scope && locals.size() == 3 && locals[0].m_Name == "alpha" &&
                locals[1].m_Detail == "var value: bool" && locals[2].m_Name == "outer",
            "completion lost lexical shadowing, sorting or declaration details");
    ProbeMember(program, unit, Type{"u32"}, k_Probe);
    Require(index.m_Probe.m_Kind == CompletionProbe::Kind::Scope, "a later failure replaced the first result");
}
void TestProbeKinds()
{
    ResolutionIndex index;
    auto program = Testing::CheckModule("");
    const auto& unit = *program.m_Units.front();
    program.m_Resolutions = &index;
    index.m_Probing = true;
    const std::string k_Probe(k_ProbeIdentifier);
    ProbeMember(program, unit, Type::Compose(Type::Form::SharedReference, Type{"u32"}), k_Probe);
    Require(index.m_Probe.m_Kind == CompletionProbe::Kind::Member && !index.m_Probe.m_Array &&
                index.m_Probe.m_Type == "u32",
            "member probe retained a reference wrapper");
    index.m_Probe = {};
    Enumeration enumeration;
    enumeration.m_Type = Type{"demo.State"};
    ProbeVariant(program, unit, enumeration, k_Probe);
    Require(index.m_Probe.m_Kind == CompletionProbe::Kind::Variant && index.m_Probe.m_Type == "demo.State",
            "variant probe lost the nominal key");
    index.m_Probe = {};
    Expr initializer;
    initializer.m_Type = Type{"demo.Pair"};
    initializer.m_FieldNames = {"beta", k_Probe, "alpha"};
    ProbeInitializer(program, unit, initializer, 1);
    const auto& result = index.m_Probe;
    Require(result.m_Kind == CompletionProbe::Kind::InitializerField && result.m_Type == "demo.Pair" &&
                result.m_Given.size() == 2 && result.m_Given[0] == "beta" && result.m_Given[1] == "alpha",
            "initializer probe lost field order");
}
} // namespace
} // namespace Agni
auto main() -> int
{
    try
    {
        Agni::TestProbeScope();
        Agni::TestProbeKinds();
    }
    catch (const std::exception& error)
    {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
