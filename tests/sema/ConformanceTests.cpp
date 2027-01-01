#include <cstddef>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "CheckedModule.hpp"
#include "diagnostics/Recovery.hpp"
#include "language/LangItems.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Display.hpp"
#include "model/Function.hpp"
#include "model/GenericParam.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "sema/conformance/Delegation.hpp"
#include "sema/conformance/InterfaceGraph.hpp"
#include "sema/conformance/Requirements.hpp"
#include "sema/conformance/Rules.hpp"
#include "sema/conformance/Targets.hpp"
#include "sema/generics/CallableBounds.hpp"
#include "sema/generics/InterfaceBounds.hpp"
#include "sema/generics/Parameters.hpp"
#include "sema/types/EnumBacking.hpp"
#include "source/SourceFile.hpp"

namespace Agni
{
namespace
{
using Testing::Require;
void TestConditionalConformance()
{
    Interface order;
    order.m_Name = "Order";
    Interface conditional;
    conditional.m_Name = "Conditional";
    auto program = Testing::CheckModule("");
    program.m_LangInterfaces[static_cast<size_t>(LangItem::Order)] = &order;
    const Type k_Integer{"u32"};
    const Type k_Real{"f32"};
    const Type k_Ordered = Type::Compose(Type::Form::Optional, k_Integer);
    const Type k_Unordered = Type::Compose(Type::Form::Optional, k_Real);
    Require(IsBackingInteger(k_Integer) && !IsBackingInteger(k_Real) && !BackedEnumeration(program, k_Integer),
            "invalid backing rules");
    Require(ConformanceKey(program, k_Ordered) == "Option" && ConformanceKey(program, k_Unordered) == "Option",
            "instance did not use template key");
    program.m_Conformances.emplace(&conditional, "Option");
    auto& heads = program.m_ConformanceConditions[{&conditional, "Option"}];
    heads[""] = {{{&order, {}}}};
    Require(SatisfiesBound(program, k_Ordered, &conditional, {}) &&
                !SatisfiesBound(program, k_Unordered, &conditional, {}),
            "conditional head did not inspect argument");
    conditional.m_Generics.emplace_back();
    conditional.m_Generics[0].m_DefaultType = Type{"Self"};
    const auto k_Self = BoundArgumentsText(conditional, {}, k_Ordered);
    const auto k_Other = BoundArgumentsText(conditional, {k_Real}, k_Ordered);
    Require(!k_Self.empty() && k_Self != k_Other && k_Self == BoundArgumentsText(conditional, {k_Ordered}, k_Ordered),
            "omitted Self substitution changed identity");
    program.m_ConformanceHomes[{&conditional, "Option", k_Self}] = nullptr;
    Require(SatisfiesBound(program, k_Ordered, &conditional, {}) &&
                !SatisfiesBound(program, k_Ordered, &conditional, {k_Real}),
            "specialization key did not select exact operand");
}
void TestCallableKind()
{
    auto program = Testing::CheckModule("");
    const Type k_Value{"u32"};
    const Type k_Signature = Type::FunctionPointer({k_Value}, k_Value);
    GenericParam p;
    Require(SatisfiesFnBound(program, p, k_Signature, k_Signature) &&
                !SatisfiesFnBound(program, p, k_Signature, Type::FunctionPointer({k_Value}, k_Value, true)) &&
                !SatisfiesFnBound(program, p, k_Signature, Type::FunctionPointer({}, k_Value)),
            "callable ABI or arity mismatch");
    const Type k_Fn = Type::FnInterfaceType("FnMut", {k_Value}, k_Value);
    const Type k_Shared = Type::Compose(Type::Form::SharedReference, k_Fn);
    const Type k_Exclusive = Type::Compose(Type::Form::MutableReference, k_Fn);
    p.m_FnBoundMutable = true;
    Require(!SatisfiesFnBound(program, p, k_Signature, k_Shared) &&
                SatisfiesFnBound(program, p, k_Signature, k_Exclusive),
            "shared view acquired exclusive access");
    p.m_FnBoundLending = true;
    Require(!SatisfiesFnBound(program, p, k_Signature, k_Exclusive), "interface view admitted as lending");
}
void TestClosure()
{
    Function closure;
    auto program = Testing::CheckModule("struct Environment{value:u32;}");
    auto& env = program.m_Units[0]->m_Module.m_Structures[0];
    const Type k_Value{"u32"};
    const Type k_Signature = Type::FunctionPointer({}, k_Value);
    closure.m_Parameters.emplace_back();
    closure.m_Parameters[0].m_Name = "$env";
    closure.m_Parameters[0].m_Type = Type::Compose(Type::Form::SharedReference, env.m_Type);
    closure.m_BorrowSource = 0;
    closure.m_Result = k_Value;
    env.m_Closure = &closure;
    env.m_ClosureOnce = true;
    GenericParam p;
    p.m_FnBoundOnce = true;
    Require(!SatisfiesFnBound(program, p, k_Signature, env.m_Type), "non-lending callback admitted environment borrow");
    p.m_FnBoundLending = true;
    Require(SatisfiesFnBound(program, p, k_Signature, env.m_Type), "lending once callback rejected");
    p.m_FnBoundOnce = false;
    Require(!SatisfiesFnBound(program, p, k_Signature, env.m_Type), "once closure admitted repeated calls");
    const auto k_Result = ClosureFnConformance(program, env.m_Type);
    Require(k_Result && k_Result->m_Signature == k_Signature && k_Result->m_Literal == &closure && k_Result->m_OnceBody,
            "closure signature leaked environment");
}
void TestInterfaceGraphDepthAndMemoization()
{
    const auto k_MakeChain = [](size_t depth) -> std::string
    {
        std::string src = "interface I0 { fn f0(): u32; }\n";
        for (size_t i = 1; i <= depth; ++i)
        {
            src += "interface I" + std::to_string(i) + ": I" + std::to_string(i - 1) + " { fn f" + std::to_string(i) +
                   "(): u32; }\n";
        }
        return src;
    };
    for (const size_t k_Depth : {size_t{31}, size_t{32}, size_t{33}})
    {
        auto program = Testing::CheckModule(k_MakeChain(k_Depth));
        const auto& unit = *program.m_Units.front();
        Require(unit.m_Source->m_Diagnostics.empty(), "acyclic chain produced diagnostic");
        const auto& leaf = unit.m_Module.m_Interfaces.at(k_Depth);
        Require(!leaf.m_Poisoned, "acyclic chain leaf poisoned");
        const auto k_Parents = CollectTransitiveParents(leaf, {}, program);
        Require(k_Parents.size() == k_Depth, "acyclic chain dropped ancestors");
        for (size_t i = 0; i < k_Depth; ++i)
        {
            Require(k_Parents[i].m_Interface->m_Name == "I" + std::to_string(k_Depth - 1 - i),
                    "acyclic chain ancestors not in ancestor-first BFS order");
        }
        Require(leaf.m_EffectiveSlots.size() == k_Depth + 1, "flattened slots missing deep ancestors");
        // Verify root traversal stays clean as well.
        const auto& root = unit.m_Module.m_Interfaces.at(0);
        Require(!root.m_Poisoned && CollectTransitiveParents(root, {}, program).empty(),
                "root of acyclic chain invalid");
    }
    // Generic diamond and distinct generic parent instantiations (CR-157).
    auto diamond = Testing::CheckModule(R"(
struct Box<T> { v: T; }
interface D<T> { fn get(): T; }
interface B<T>: D<T> {}
interface C<T>: D<T> {}
interface A<T>: B<T>, C<T> {}
interface E<T>: D<T>, D<Box<T>> {}
)");
    Require(diamond.m_Units.front()->m_Source->m_Diagnostics.empty(), "generic diamond produced diagnostic");
    const auto& ifaces = diamond.m_Units.front()->m_Module.m_Interfaces;
    const auto k_DiamondParents = CollectTransitiveParents(ifaces.at(3), {Type{"u32"}}, diamond);
    Require(k_DiamondParents.size() == 3, "generic diamond did not deduplicate shared parent");
    const auto k_DistinctParents = CollectTransitiveParents(ifaces.at(4), {Type{"u32"}}, diamond);
    Require(k_DistinctParents.size() == 2, "distinct generic parent instantiations collapsed");
    // Real cycle (CR-170).
    auto cycle = Testing::CheckModule("interface CycA: CycB {} interface CycB: CycA {}", true);
    const auto& cycleDiags = cycle.m_Units.front()->m_Source->m_Diagnostics;
    Require(!cycleDiags.empty() && cycleDiags.front().m_Code == "E0102" &&
                cycleDiags.front().m_Message.find("cycle detected") != std::string::npos,
            "real cycle lost cycle diagnostic");
    // Expanding generic recursion hits limit diagnostic rather than masquerading as a cycle (CR-170).
    auto expanding = Testing::CheckModule("struct Wrap<T> { v: T; } interface Exp<T>: Exp<Wrap<T>> {}", true);
    const auto& expDiags = expanding.m_Units.front()->m_Source->m_Diagnostics;
    Require(!expDiags.empty() && expDiags.front().m_Code == "E0102" &&
                expDiags.front().m_Message.find("exceeds expansion limit") != std::string::npos,
            "expanding generic interface did not report expansion limit");
}
void TestUnknownAndConditionalTargets()
{
    // CR-166: unknown conformance target must not register an empty conformance entry.
    auto unknown = Testing::CheckModule(R"(
interface Show { fn show(): u32; }
Missing impl Show;
struct Good: Show {}
fn Good.show(): u32 { return 1; }
)",
                                        true);
    const auto& unknownDiags = unknown.m_Units.front()->m_Source->m_Diagnostics;
    Require(!unknownDiags.empty() && unknownDiags.front().m_Code == "E0100", "unknown target missed E0100");
    for (const auto& [k_Iface, k_Key] : unknown.m_Conformances)
    {
        Require(!k_Key.empty(), "unknown target registered empty conformance key");
    }
    const auto& unknownUnit = *unknown.m_Units.front();
    Require(unknown.m_Conformances.size() == 1 && unknownUnit.m_Module.m_Structures.size() == 1,
            "valid conformance after unknown target was lost");
    // CR-162: conditional conformance on foreign generic template (D-C294) is intentionally allowed
    // when the current module owns the interface; unconditional foreign generic stays E0901.
    auto owned = Testing::CheckModule(R"(
interface Mark {}
struct Holder<T> { v: T; }
Holder<T: Mark> impl Mark;
struct Item: Mark {}
)");
    Require(owned.m_Units.front()->m_Source->m_Diagnostics.empty(), "owned conditional conformance failed");
    Program foreign;
    foreign.m_Units.push_back(Testing::ParseModule("import other; interface Local {}", "test", false));
    foreign.m_Units.push_back(Testing::ParseModule("pub struct ForeignBox<T> { v: T; }", "other", false));
    foreign.m_Order = {1, 0};
    foreign.m_Units[0]->m_Imports.emplace("other", 1);
    ClearThreadBail();
    Check(foreign, false);
    ClearThreadBail();
    auto& fUnitRef = *foreign.m_Units[0];
    fUnitRef.m_ImportedSymbols.emplace(
        "ForeignBox", Unit::ImportedSymbol{Unit::ImportedSymbol::Kind::Structure, 1, "ForeignBox", {}, {}, false});
    const auto k_UncondForeign = ResolveConformanceTargetNonThrowing(foreign, fUnitRef, Type{"ForeignBox"}, {0, 10});
    Require(!k_UncondForeign.has_value() && !fUnitRef.m_Source->m_Diagnostics.empty() &&
                fUnitRef.m_Source->m_Diagnostics.back().m_Code == "E0901",
            "unconditional foreign generic target did not fail with E0901");
    ClearThreadBail();
    StatementRecord condForeign;
    condForeign.m_Target = Type{"ForeignBox"};
    condForeign.m_TargetSpan = {0, 10};
    condForeign.m_StatementGenerics.emplace_back();
    condForeign.m_StatementGenerics[0].m_Name = "T";
    condForeign.m_StatementGenerics[0].m_Type = ScopedParameter(fUnitRef, {0, 1}, "T");
    const auto k_CondForeign = ResolveStatementTargetNonThrowing(foreign, fUnitRef, condForeign);
    Require(k_CondForeign.has_value() && k_CondForeign->m_Name.Str().find("ForeignBox") != std::string::npos,
            "conditional foreign generic template (D-C294) unexpectedly rejected");
}
void TestUnconditionalMemberBounds()
{
    Source source{"bounds.agni", "fn Box<T: X>.m() {}", {}};
    const std::vector<GenericParam> k_NoConds;
    for (const char* marker : {"Copy", "ReloadSafe", "Record", "Enum", "NoDrop", "Owned", "meta.Record", "meta.Enum"})
    {
        Function f;
        f.m_Name = "Box.m";
        f.m_Generics.emplace_back();
        f.m_Generics[0].m_Name = "T";
        f.m_OwnerBounds.emplace_back();
        f.m_OwnerBounds[0].m_Name = "T";
        f.m_OwnerBounds[0].m_Bounds.emplace_back(marker);
        ClearThreadBail();
        const size_t k_Before = source.m_Diagnostics.size();
        const auto k_Bail = CheckRequirementBounds(source, "I", f, k_NoConds);
        Require(k_Bail != SemaBailKind::None && source.m_Diagnostics.size() == k_Before + 1 &&
                    source.m_Diagnostics.back().m_Code == "E0419",
                (std::string("marker bound passed unconditional check: ") + marker).c_str());
        ClearThreadBail();
    }
    Function unbounded;
    unbounded.m_Name = "Box.m";
    unbounded.m_Generics.emplace_back();
    unbounded.m_Generics[0].m_Name = "T";
    unbounded.m_OwnerBounds.emplace_back();
    unbounded.m_OwnerBounds[0].m_Name = "T";
    const size_t k_Before = source.m_Diagnostics.size();
    Require(CheckRequirementBounds(source, "I", unbounded, k_NoConds) == SemaBailKind::None &&
                source.m_Diagnostics.size() == k_Before,
            "unbounded member rejected by CheckRequirementBounds");
}
void TestDelegationFixes()
{
    // CR-167, CR-168, CR-169 via direct SynthesizeDelegatedMethod verification.
    auto program = Testing::CheckModule(R"(
interface Bound<X> {}
interface I<T> {
    type Item;
    fn pick(): u32;
    fn map_item(cb: fn(Self::Item): Self::Item): Self::Item;
}
struct Wrap<F: I<u32>> {
    inner: F;
}
)");
    auto& unit = *program.m_Units.front();
    auto& iface = unit.m_Module.m_Interfaces.at(1);
    const auto& owner = unit.m_Module.m_Structures.at(0);
    const auto& field = owner.m_Fields.at(0);
    const ValidatedDelegation k_Validated{&owner, &field, 0, field.m_Type};
    const RequirementMatcher k_Matcher(program);
    const std::vector<Type> k_IfaceArgs{Type{"u32"}};
    const std::map<std::string, Type> k_NamedArgs{{"T", Type{"u32"}}};
    const std::map<std::string, Type> k_AssocTypes{{"Item", Type{"i32"}}};

    // Attach a generic method param `<U: Bound<T>>` onto `pick` directly (Declare.cpp:318 refuses
    // source-written generic interface requirements, so exercise SynthesizeDelegatedMethod directly).
    auto& pickReq = iface.m_Requirements.at(0);
    GenericParam uParam;
    uParam.m_Name = "U";
    uParam.m_Type = Type{"U"};
    uParam.m_Type.m_Form = Type::Form::Parameter;
    uParam.m_Bounds = {"Bound"};
    auto uBoundArgs = std::make_shared<TypeArguments>();
    uBoundArgs->push_back(TypeArgument{Type{"T"}, nullptr, owner.m_Span});
    uParam.m_BoundArgs.push_back(std::move(uBoundArgs));
    pickReq.m_Generics.push_back(std::move(uParam));
    pickReq.m_Result = Type{"U"};
    pickReq.m_Result.m_Form = Type::Form::Parameter;

    // CR-167 + CR-168: generic-field delegation preserves method generic args and substitutes T in bounds.
    Function* pick = SynthesizeDelegatedMethod(program, unit, k_Matcher, owner, k_Validated, iface, &unit, pickReq,
                                               owner.m_Type, "Wrap", "agni_fn_wrap_pick", owner.m_Span, true,
                                               &owner.m_Generics, k_IfaceArgs, k_AssocTypes, k_NamedArgs);
    Require(pick != nullptr, "failed to synthesize delegated generic method");
    Require(pick->m_Generics.size() == 2 && pick->m_Generics[1].m_Interfaces.size() == 1 &&
                pick->m_Generics[1].m_InterfaceArgs.size() == 1 && pick->m_Generics[1].m_InterfaceArgs[0].size() == 1 &&
                pick->m_Generics[1].m_InterfaceArgs[0][0] == Type{"u32"},
            "delegated method bound retained interface parameter T instead of u32");
    Require(pick->m_Body && pick->m_Body->m_Statements.size() == 1 && pick->m_Body->m_Statements[0]->m_Expr &&
                pick->m_Body->m_Statements[0]->m_Expr->m_TypeArgs &&
                pick->m_Body->m_Statements[0]->m_Expr->m_TypeArgs->size() == 1 &&
                (*pick->m_Body->m_Statements[0]->m_Expr->m_TypeArgs)[0].m_Type == pick->m_Generics[1].m_Type,
            "generic-field delegation dropped method generic argument");

    // CR-169: callback parameter & return mentioning Self.Item specialize both positions.
    Function* mapItem = SynthesizeDelegatedMethod(
        program, unit, k_Matcher, owner, k_Validated, iface, &unit, iface.m_Requirements.at(1), owner.m_Type, "Wrap",
        "agni_fn_wrap_map_item", owner.m_Span, true, &owner.m_Generics, k_IfaceArgs, k_AssocTypes, k_NamedArgs);
    Require(mapItem != nullptr && mapItem->m_Parameters.size() == 2, "failed to synthesize callback method");
    const Type& cbType = mapItem->m_Parameters[1].m_Type;
    Require(cbType.SignatureLeaf() && cbType.m_Params && cbType.m_Params->size() == 1 &&
                (*cbType.m_Params)[0] == Type{"i32"} && cbType.m_Element && *cbType.m_Element == Type{"i32"} &&
                mapItem->m_Result == Type{"i32"},
            "delegated callback failed to specialize Self.Item in input/return positions");
}
} // namespace
} // namespace Agni
auto main() -> int
{
    Agni::TestConditionalConformance();
    Agni::TestCallableKind();
    Agni::TestClosure();
    Agni::TestInterfaceGraphDepthAndMemoization();
    Agni::TestUnknownAndConditionalTargets();
    Agni::TestUnconditionalMemberBounds();
    Agni::TestDelegationFixes();
    return 0;
}
