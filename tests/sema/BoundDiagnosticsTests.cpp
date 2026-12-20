#include "sema/generics/BoundDiagnostics.hpp"

#include <exception>
#include <iostream>
#include <set>
#include <string>
#include <vector>

#include "CheckedModule.hpp"
#include "diagnostics/Diagnostic.hpp"
#include "diagnostics/Recovery.hpp"
#include "model/Declarations.hpp"
#include "model/GenericParam.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "sema/generics/InstanceBounds.hpp"
#include "sema/generics/MarkerBounds.hpp"
#include "sema/generics/ParameterLookup.hpp"
#include "sema/generics/Parameters.hpp"
#include "sema/generics/PlainBounds.hpp"
#include "sema/generics/TypeParameters.hpp"
#include "source/SourceFile.hpp"
namespace Agni
{
namespace
{
using Testing::Require;
void TestScope()
{
    Program program;
    const auto k_Unit = Testing::ParseModule("", "scope", false);
    std::vector<GenericParam> params(2);
    auto& first = params[0];
    auto& last = params[1];
    first.m_Name = last.m_Name = "T";
    first.m_Type = ScopedParameter(*k_Unit, {1, 2}, "T");
    last.m_Type = ScopedParameter(*k_Unit, {3, 4}, "T");
    last.m_PlainBound = true;
    first.m_Projections.emplace_back();
    auto& projection = first.m_Projections[0];
    projection.m_Name = "T.Item";
    projection.m_Type = ScopedParameter(*k_Unit, {1, 2}, "T.Item");
    const TypeParameters k_Active(program, params);
    Require(ScopeTypeParameter(program, first.m_Type) == &first && ScopeTypeParameter(program, last.m_Type) == &last,
            "collapsed same-name parameters");
    Require(ScopeTypeParameter(program, projection.m_Type) == &projection, "projection not in scope");
    Type bare{"T"};
    bare.m_Form = Type::Form::Parameter;
    Require(ScopeTypeParameter(program, bare) == &last, "last declaration did not shadow");
    std::vector<const GenericParam*> visits;
    EachNamedParameter(&params, "T",
                       [&](const GenericParam& p)
                       {
                           visits.push_back(&p);
                       });
    EachNamedParameter(&params, "T.Item",
                       [&](const GenericParam& p)
                       {
                           visits.push_back(&p);
                       });
    Require(visits == std::vector<const GenericParam*>({&first, &last, &projection}), "parameter order changed");
}
void TestPlain()
{
    auto program = Testing::CheckModule("struct Filled{a:u32;b:u32;} struct Padded{a:u8;b:u32;}");
    auto& structs = program.m_Units[0]->m_Module.m_Structures;
    Require(PlainType(program, structs[0].m_Type) && PlainFailure(program, structs[0].m_Type).empty(),
            "valid Plain rejected");
    Require(!PlainType(program, structs[1].m_Type) && !PlainFailure(program, structs[1].m_Type).empty(),
            "padding accepted");
    const Type k_Flag{"bool"};
    std::set<std::string> open;
    Require(ZeroValidFailure(program, k_Flag, open).empty() &&
                BoundFailureTail(program, "Plain", k_Flag) == ": " + PlainFailure(program, k_Flag) &&
                !PlainFailure(program, k_Flag).empty(),
            "Plain/zero validity conflated");
}
void TestOriginOrder()
{
    auto program = Testing::CheckModule("struct Inner{pointer:u32*?;} struct Outer{child:Inner;}", false, "values");
    program.m_Units.push_back(Testing::ParseModule("struct Box<T: Share>{value:T;}", "contract", false));
    auto& unit = *program.m_Units[0];
    auto& params = program.m_Units[1]->m_Module.m_Structures[0].m_Generics;
    // The second module supplies declaration spans without running a new
    // signature pass.
    params.at(0).m_ShareBound = true;
    const Type& outer = unit.m_Module.m_Structures[1].m_Type;
    Require(BoundOwner(program, params) == program.m_Units[1].get() && !MarkerType(program, outer, MarkerKind::Share),
            "bound declaration or marker mismatch");
    ClearThreadBail();
    CheckInstanceBounds(program, params, {outer}, "Box", unit, {2, 3});
    const bool k_Failed = CurrentThreadBail() == ThreadBailKind::Stop;
    ClearThreadBail();
    Require(k_Failed && unit.m_Source->m_Diagnostics.size() == 1, "missing marker error");
    const auto& diagnostic = unit.m_Source->m_Diagnostics[0];
    Require(diagnostic.m_Code == "E0863" && diagnostic.m_Facts && diagnostic.m_Facts->m_Operation == "instantiate-type",
            "marker diagnostic changed");
    const auto& origins = diagnostic.m_Facts->m_Origin;
    Require(origins.size() == 3 && origins[0].m_Role == "contract" && origins[0].m_Location.m_File == "contract.agni" &&
                origins[1].m_Role == "field" && origins[1].m_Location.m_File == "values.agni" &&
                origins[1].m_Message.find("child") != std::string::npos &&
                origins[2].m_Message.find("pointer") != std::string::npos,
            "wrong origin chain");
}
} // namespace
} // namespace Agni
auto main() -> int
{
    try
    {
        Agni::TestScope();
        Agni::TestPlain();
        Agni::TestOriginOrder();
    }
    catch (const std::exception& error)
    {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
