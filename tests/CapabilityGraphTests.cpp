#include "CapabilityGraph.hpp"

#include "language/Capabilities.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/GenericParam.hpp"
#include "model/Traits.hpp"
#include "model/Type.hpp"
#include "modules/Load.hpp"
#include "sema/CheckProgram.hpp"
#include "source/SourceFile.hpp"
#include "syntax/Lexer.hpp"
#include "syntax/Parser.hpp"

#include <array>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <unordered_map>
#include <utility>
#include <vector>

namespace
{
using namespace Agni;

// The std snapshot stores these ordinal values directly. Keep this list
// independent of the rows that generate Type::Form and the rule table.
static_assert(std::to_underlying(Type::Form::Named) == 0 && std::to_underlying(Type::Form::Optional) == 1 &&
              std::to_underlying(Type::Form::SharedReference) == 2 &&
              std::to_underlying(Type::Form::MutableReference) == 3 && std::to_underlying(Type::Form::Owner) == 4 &&
              std::to_underlying(Type::Form::Result) == 5 && std::to_underlying(Type::Form::Array) == 6 &&
              std::to_underlying(Type::Form::Parameter) == 7 && std::to_underlying(Type::Form::Pointer) == 8 &&
              std::to_underlying(Type::Form::ConstPointer) == 9 && std::to_underlying(Type::Form::Interface) == 10 &&
              std::to_underlying(Type::Form::FnPointer) == 11 && std::to_underlying(Type::Form::Tuple) == 12);

void Require(bool value, const char* message)
{
    if (!value)
    {
        std::fprintf(stderr, "%s\n", message);
        std::fflush(stderr);
        std::exit(1);
    }
}

auto Nominal(const char* name) -> Type
{
    Type type{name};
    type.m_Traits = std::make_shared<TypeTraits>();
    return type;
}

void LateFailure()
{
    // A phantom linear argument sees a recursive owner. Only the second
    // enum payload reveals the obligation that makes the instance fail Copy.
    Structure token;
    Structure wrapper;
    Structure instance;
    Enumeration cycle;
    token.m_Type = Nominal("Token");
    token.m_Linear = true;
    wrapper.m_Generics.emplace_back().m_Linear = true;
    cycle.m_Type = Nominal("Cycle");
    cycle.m_Type.m_Traits->m_Enumeration = true;
    instance.m_Type = Nominal("Wrapper<own Cycle>");
    instance.m_InstanceOf = &wrapper;
    instance.m_InstanceArgs = {Type::Compose(Type::Form::Owner, cycle.m_Type)};
    auto& variant = cycle.m_Variants.emplace_back();
    variant.m_Fields.push_back({"back", instance.m_Type, {}});
    variant.m_Fields.push_back({"late", Type::Result(Type{"i32"}, token.m_Type), {}});

    CapabilityGraph graph;
    graph.Add(instance);
    graph.Add(cycle);
    graph.Add(token);
    const auto k_Work = graph.Settle();
    Require(k_Work.m_Nodes == 3 && k_Work.m_Edges == 3 && k_Work.m_Components == 2,
            "recursive instance and enum must settle together");
    Require(k_Work.m_Evaluations > k_Work.m_Nodes && k_Work.m_Evaluations <= 5,
            "late failure must revisit the recursive reader");
    Require(!instance.m_Type.Copyable() && instance.m_Type.m_Traits->m_LinearRoot && cycle.m_Type.ContainsLinear() &&
                cycle.m_Type.ContainsResult(),
            "failure after the back edge must reach the phantom argument");

    // A stale true on either side of the cycle could sustain the other.
    token.m_Linear = false;
    static_cast<void>(graph.Settle());
    Require(instance.m_Type.Copyable() && cycle.m_Type.Copyable() && !cycle.m_Type.ContainsLinear(),
            "a new pass must restart recursive obligations");
    token.m_Linear = true;
    static_cast<void>(graph.Settle());
    Require(!instance.m_Type.Copyable(), "restoring the root must restore the failure");
}

void ScopedInstances()
{
    Structure wrapper;
    Structure first;
    Structure second;
    first.m_Type = Nominal("Box<T>");
    second.m_Type = Nominal("Box<T>");
    first.m_InstanceOf = second.m_InstanceOf = &wrapper;
    auto bounded = Nominal("T");
    bounded.m_Form = Type::Form::Parameter;
    bounded.m_ParameterScope = "a";
    auto opaque = Nominal("T");
    opaque.m_Form = Type::Form::Parameter;
    opaque.m_ParameterScope = "b";
    opaque.m_Traits->m_Copyable = false;
    first.m_InstanceArgs = {bounded};
    second.m_InstanceArgs = {opaque};
    first.m_Fields.push_back({"value", bounded, {}});
    second.m_Fields.push_back({"value", opaque, {}});
    SettleInstanceTraits(first);
    SettleInstanceTraits(second);
    Require(first.m_Type.Copyable() && !second.m_Type.Copyable(), "provisional bounds");

    Structure tuple;
    tuple.m_Tuple = true;
    tuple.m_Type = Nominal("(Box<T>, Box<T>)");
    tuple.m_Fields = {{"0", first.m_Type, {}}, {"1", second.m_Type, {}}};
    CapabilityGraph graph;
    graph.Add(tuple);
    graph.Add(first);
    graph.Add(second);
    const auto k_Work = graph.Settle();
    Require(k_Work.m_Edges == 2 && k_Work.m_Components == 3 && !tuple.m_Type.Copyable() && first.m_Type.Copyable() &&
                !second.m_Type.Copyable(),
            "identically spelled instances with different bounds must stay distinct");

    Function drop;
    wrapper.m_Destructor = &drop;
    static_cast<void>(graph.Settle());
    Require(tuple.m_Type.NeedsCleanup() && !first.m_Type.Copyable() && second.m_Type.NeedsCleanup(),
            "the template can acquire a destructor during signatures");
    wrapper.m_Destructor = nullptr;
    static_cast<void>(graph.Settle());
    Require(!tuple.m_Type.NeedsCleanup() && first.m_Type.Copyable() && !second.m_Type.Copyable(),
            "a later request must forget a removed destructor");
}

void TupleLoans()
{
    Structure tuple;
    Structure view;
    tuple.m_Type = Nominal("tuple");
    tuple.m_Tuple = true;
    view.m_Type = Nominal("View");
    view.m_RefStruct = true;
    view.m_Type.m_Traits->m_Borrows = true;
    view.m_Type.m_Traits->m_Destructor = true;
    view.m_Fields.push_back({"field", Type::Compose(Type::Form::MutableReference, Type{"i32"}), {}});
    tuple.m_Fields.push_back({"0", Type::Compose(Type::Form::Optional, view.m_Type), {}});
    CapabilityGraph graph;
    graph.Add(tuple);
    graph.Add(view);
    static_cast<void>(graph.Settle());
    Require(tuple.m_RefStruct && tuple.m_Type.ContainsBorrow() && tuple.m_Type.ContainsMutableBorrow() &&
                tuple.m_Type.DropReadsLoans(),
            "tuple borrows, exclusive loans and destructor reads propagate together");
    tuple.m_Fields.front().m_Type = Type::Compose(Type::Form::SharedReference, view.m_Type);
    static_cast<void>(graph.Settle());
    Require(tuple.m_Fields.front().m_Type.Copyable() && tuple.m_Type.ContainsMutableBorrow(),
            "shared references retain the exclusive loans of their referent");
    view.m_Fields.front().m_Type = Type::Compose(Type::Form::SharedReference, Type{"i32"});
    static_cast<void>(graph.Settle());
    Require(tuple.m_Type.ContainsBorrow() && !tuple.m_Type.ContainsMutableBorrow(),
            "changing the referent to shared-only must clear the propagated exclusive loan");
    view.m_Fields.front().m_Type = Type::Compose(Type::Form::MutableReference, Type{"i32"});
    static_cast<void>(graph.Settle());
    Require(tuple.m_Type.ContainsMutableBorrow(), "changing the referent must restore the loan");
    tuple.m_Fields.front().m_Type = Type::Compose(Type::Form::Pointer, view.m_Type);
    const auto k_Work = graph.Settle();
    Require(k_Work.m_Edges == 0 && !tuple.m_RefStruct && !tuple.m_Type.ContainsBorrow() &&
                !tuple.m_Type.ContainsMutableBorrow() && !tuple.m_Type.DropReadsLoans(),
            "rebuild edges when a field becomes a raw pointer");
}

void LateSingleton()
{
    // Resolve a real singleton through the checker. The later token makes
    // the optional owner of Self a released obligation. Looking only for
    // groups with more than one member would miss this cross-property edge.
    Source source{"singleton.agni",
                  "module main; linear struct Token { value: i32; } "
                  "struct Cell<T> { next: own Cell<T>?; token: Token; v: T; } "
                  "drop fn Cell(self: &mut Self) {} "
                  "fn main() { let start: Cell<u8>? = null; }",
                  {}};
    auto program = LoadProgram(source, Parse(source, Lex(source)), ".");
    Check(program, true);
    Require(source.m_Diagnostics.empty(), "recursive singleton must check");
    for (const auto& instance : program.m_StructureInstances)
    {
        if (instance->m_Name == "Cell" && !instance->m_Type.m_Traits->m_Parametric)
        {
            Require(instance->m_Type.ContainsLinear() && instance->m_Type.ContainsReleasedLinear(),
                    "the owner of Self must release the late linear obligation");
            return;
        }
    }
    Require(false, "missing body-made singleton");
}

void SharedSuffix()
{
    // Every level reads the same suffix twice, in reverse dependency order.
    // Names deliberately coincide so distinct objects cannot key on spelling.
    std::vector<Structure> items(4096);
    CapabilityGraph graph;
    for (auto& item : items)
    {
        item.m_Type = Nominal("Item");
        graph.Add(item);
    }
    for (size_t i = 1; i < items.size(); ++i)
    {
        const auto& suffix = items[i].m_Type;
        items[i - 1].m_Fields = {{"a", suffix, {}}, {"b", Type::Array(suffix, 2), {}}};
    }
    items.back().m_Type.m_Traits->m_Destructor = true;
    const auto k_Work = graph.Settle();
    Require(k_Work.m_Nodes == items.size() && k_Work.m_Edges + 1 == k_Work.m_Nodes &&
                k_Work.m_Components == k_Work.m_Nodes && k_Work.m_Evaluations == k_Work.m_Nodes,
            "shared acyclic dependencies require one evaluation per object");
    Require(items.front().m_Type.NeedsCleanup() && !items.front().m_Type.Copyable(),
            "suffix facts must reach the first declaration");
}

void PerPropertyAndFormulas()
{
    // 1. Cross-property reverse edge: `&Inner` derives `Transfer` from `Inner.Share`.
    Structure holder;
    Structure inner;
    holder.m_Type = Nominal("Holder");
    holder.m_RefStruct = true;
    holder.m_Type.m_Traits->m_Borrows = true;
    inner.m_Type = Nominal("Inner");
    inner.m_Fields.push_back({"holder", Type::Compose(Type::Form::SharedReference, holder.m_Type), {}});
    holder.m_Fields.push_back({"inner", Type::Compose(Type::Form::SharedReference, inner.m_Type), {}});

    CapabilityGraph markerGraph;
    markerGraph.Add(holder);
    markerGraph.Add(inner);
    const auto k_W1 = markerGraph.Settle();
    Require(holder.m_Type.Caps().m_Share && holder.m_Type.Caps().m_Transfer && !holder.m_Type.Caps().m_ReloadSafe,
            "cyclic &T markers must remain Share and Transfer");
    Require(k_W1.m_PropEdges > 0, "per-property dependency edges must be recorded");

    inner.m_Type.m_Traits->m_InteriorRoot = true;
    static_cast<void>(markerGraph.Settle());
    Require(!inner.m_Type.Caps().m_Share && !holder.m_Type.Caps().m_Share && !holder.m_Type.Caps().m_Transfer,
            "Share failure on Inner must propagate across Share -> Transfer edge to Holder");

    // 2. Shared CapFormulaGraph across generic templates & nested instances.
    Structure token;
    token.m_Type = Nominal("Token");
    token.m_Linear = true;

    Structure pairBox;
    pairBox.m_Type = Nominal("PairBox");
    GenericParam gpT;
    GenericParam gpU;
    gpT.m_Name = "T";
    gpT.m_Type = Type{"T"};
    gpT.m_Type.m_Form = Type::Form::Parameter;
    gpT.m_Type.m_ParameterScope = "pair";
    gpU.m_Name = "U";
    gpU.m_Type = Type{"U"};
    gpU.m_Type.m_Form = Type::Form::Parameter;
    gpU.m_Type.m_ParameterScope = "pair";
    pairBox.m_Generics = {gpT, gpU};
    pairBox.m_Fields = {
        {"first", gpT.m_Type, {}},
        {"second", gpT.m_Type, {}},
        {"third", Type::Compose(Type::Form::Optional, gpT.m_Type), {}},
        {"fourth", gpU.m_Type, {}},
    };

    Structure outer;
    outer.m_Type = Nominal("Outer");
    GenericParam gpA;
    gpA.m_Name = "A";
    gpA.m_Type = Type{"A"};
    gpA.m_Type.m_Form = Type::Form::Parameter;
    gpA.m_Type.m_ParameterScope = "outer";
    outer.m_Generics = {gpA};

    Structure pairAI32;
    pairAI32.m_Type = Nominal("PairBox<A, i32>");
    pairAI32.m_Type.m_Traits->m_Parametric = true;
    pairAI32.m_InstanceOf = &pairBox;
    pairAI32.m_InstanceArgs = {gpA.m_Type, Type{"i32"}};
    pairAI32.m_Fields = {
        {"first", gpA.m_Type, {}},
        {"second", gpA.m_Type, {}},
        {"third", Type::Compose(Type::Form::Optional, gpA.m_Type), {}},
        {"fourth", Type{"i32"}, {}},
    };
    outer.m_Fields = {
        {"left", pairAI32.m_Type, {}},
        {"right", pairAI32.m_Type, {}},
    };

    const auto k_Fgraph = std::make_shared<CapFormulaGraph>();
    CapabilityGraph fg;
    fg.SetFormulaGraph(k_Fgraph);
    fg.Add(token);
    fg.Add(pairBox);
    fg.Add(pairAI32);
    fg.Add(outer);
    const auto k_Fw = fg.Settle();
    Require(pairBox.m_CapFormulas.m_Valid && outer.m_CapFormulas.m_Valid, "generic templates must build CapFormulas");
    Require(k_Fw.m_FormulaNodes > 2 && k_Fw.m_FormulaNodes < 80,
            "repeated fields and nested templates must share formula DAG nodes");

    const auto k_EvalU32 = outer.m_CapFormulas.EvalAll({Type{"u32"}});
    Require(k_EvalU32[static_cast<size_t>(CapProp::Copyable)] && k_EvalU32[static_cast<size_t>(CapProp::Share)] &&
                k_EvalU32[static_cast<size_t>(CapProp::Transfer)] && !k_EvalU32[static_cast<size_t>(CapProp::Linear)] &&
                !k_EvalU32[static_cast<size_t>(CapProp::Plain)],
            "Outer<u32> formula must allow Copy/Share/Transfer and reject Plain (Optional)");

    const auto k_EvalTok = outer.m_CapFormulas.EvalAll({token.m_Type});
    Require(!k_EvalTok[static_cast<size_t>(CapProp::Copyable)] && k_EvalTok[static_cast<size_t>(CapProp::Linear)],
            "Outer<Token> formula must propagate linear through nested PairBox");

    const Type k_PtrU8 = Type::Compose(Type::Form::Pointer, Type{"u8"});
    const auto k_EvalPtr = outer.m_CapFormulas.EvalAll({k_PtrU8});
    Require(k_EvalPtr[static_cast<size_t>(CapProp::Copyable)] && !k_EvalPtr[static_cast<size_t>(CapProp::Share)] &&
                !k_EvalPtr[static_cast<size_t>(CapProp::Transfer)] &&
                !k_EvalPtr[static_cast<size_t>(CapProp::ReloadSafe)],
            "Outer<u8*> formula must remain Copyable and reject Share/Transfer/ReloadSafe");
}

void ReviewRegressions()
{
    // 1. Foreign CapFormulaGraph substitution must index src.nodes (no OOB on smaller dst graph).
    const auto k_ForeignG = std::make_shared<CapFormulaGraph>();
    uint32_t fRoot = k_ForeignG->MakeParam(0, CapProp::Share);
    for (uint16_t p = 0; p < 16; ++p)
    {
        fRoot = k_ForeignG->MakeAnd(fRoot, k_ForeignG->MakeParam(0, CapProp::Share));
        fRoot = k_ForeignG->MakeOr(fRoot, k_ForeignG->MakeParam(0, CapProp::Transfer));
    }
    Structure hydratedTmpl;
    hydratedTmpl.m_Type = Nominal("Hydrated");
    hydratedTmpl.m_SnapshotHydrated = true;
    GenericParam hp;
    hp.m_Name = "H";
    hp.m_Type = Nominal("H");
    hp.m_Type.m_Form = Type::Form::Parameter;
    hydratedTmpl.m_Generics = {hp};
    hydratedTmpl.m_CapFormulas.m_Valid = true;
    hydratedTmpl.m_CapFormulas.m_Graph = k_ForeignG;
    hydratedTmpl.m_CapFormulas.m_Props.fill(CapFormulaGraph::k_False);
    hydratedTmpl.m_CapFormulas.m_Props[static_cast<size_t>(CapProp::Share)] = fRoot;
    hydratedTmpl.m_CapFormulas.m_Props[static_cast<size_t>(CapProp::Transfer)] = fRoot;

    Structure localTmpl;
    localTmpl.m_Type = Nominal("Local");
    GenericParam lp;
    lp.m_Name = "L";
    lp.m_Type = Nominal("L");
    lp.m_Type.m_Form = Type::Form::Parameter;
    localTmpl.m_Generics = {lp};

    Structure hydratedInst;
    hydratedInst.m_Type = Nominal("Hydrated<L>");
    hydratedInst.m_Type.m_Traits->m_Parametric = true;
    hydratedInst.m_InstanceOf = &hydratedTmpl;
    hydratedInst.m_InstanceArgs = {lp.m_Type};
    hydratedInst.m_Fields = {{"h", lp.m_Type, {}}};
    localTmpl.m_Fields = {{"inner", hydratedInst.m_Type, {}}};

    const auto k_LocalG = std::make_shared<CapFormulaGraph>();
    CapabilityGraph fg;
    fg.SetFormulaGraph(k_LocalG);
    fg.Add(hydratedInst);
    fg.Add(localTmpl);
    static_cast<void>(fg.Settle());
    Require(localTmpl.m_CapFormulas.m_Valid, "foreign hydrated graph substitution must succeed");
    const auto k_LocalPtr = localTmpl.m_CapFormulas.EvalAll({Type::Compose(Type::Form::Pointer, Type{"u8"})});
    Require(!k_LocalPtr[static_cast<size_t>(CapProp::Share)],
            "foreign formula substitution must preserve Share semantics");

    // 2. Multi-member template SCC (A<T> <-> B<T>) must expose SCC peer formulas cleanly.
    Structure sccA;
    Structure sccB;
    Structure instAT;
    Structure instBT;
    Structure tok;
    tok.m_Type = Nominal("Tok");
    tok.m_Linear = true;
    GenericParam gpT;
    gpT.m_Name = "T";
    gpT.m_Type = Nominal("T");
    gpT.m_Type.m_Form = Type::Form::Parameter;
    gpT.m_Type.m_ParameterScope = "scc";
    sccA.m_Type = Nominal("SccA");
    sccA.m_Generics = {gpT};
    sccB.m_Type = Nominal("SccB");
    sccB.m_Generics = {gpT};
    instBT.m_Type = Nominal("SccB<T>");
    instBT.m_Type.m_Traits->m_Parametric = true;
    instBT.m_InstanceOf = &sccB;
    instBT.m_InstanceArgs = {gpT.m_Type};
    instAT.m_Type = Nominal("SccA<T>");
    instAT.m_Type.m_Traits->m_Parametric = true;
    instAT.m_InstanceOf = &sccA;
    instAT.m_InstanceArgs = {gpT.m_Type};
    sccA.m_Fields = {{"b", Type::Compose(Type::Form::Owner, instBT.m_Type), {}}};
    sccB.m_Fields = {{"a", Type::Compose(Type::Form::Optional, Type::Compose(Type::Form::Owner, instAT.m_Type)), {}},
                     {"v", gpT.m_Type, {}}};
    instBT.m_Fields = sccB.m_Fields;
    instAT.m_Fields = sccA.m_Fields;

    const auto k_SccG = std::make_shared<CapFormulaGraph>();
    CapabilityGraph sg;
    sg.SetFormulaGraph(k_SccG);
    sg.Add(tok);
    sg.Add(sccA);
    sg.Add(sccB);
    sg.Add(instAT);
    sg.Add(instBT);
    static_cast<void>(sg.Settle());
    Require(sccA.m_CapFormulas.m_Valid && sccB.m_CapFormulas.m_Valid,
            "multi-member template SCC must build valid formulas for all members");
    const auto k_ATok = sccA.m_CapFormulas.EvalAll({tok.m_Type});
    const auto k_BTok = sccB.m_CapFormulas.EvalAll({tok.m_Type});
    Require(k_ATok[static_cast<size_t>(CapProp::Linear)] && k_BTok[static_cast<size_t>(CapProp::Linear)],
            "multi-member SCC must propagate Linear from SccB to SccA");

    // 3. Unmatched Parameter (e.g. T.Item projection) and non-formula parametric nominal must
    // abort.
    Structure projBox;
    projBox.m_Type = Nominal("ProjBox");
    projBox.m_Generics = {gpT};
    Type unmatched{"T.Item"};
    unmatched.m_Form = Type::Form::Parameter;
    unmatched.m_ParameterScope = "scc";
    projBox.m_Fields = {{"p", unmatched, {}}};
    const auto k_ProjG = std::make_shared<CapFormulaGraph>();
    CapabilityGraph pg;
    pg.SetFormulaGraph(k_ProjG);
    pg.Add(projBox);
    static_cast<void>(pg.Settle());
    Require(!projBox.m_CapFormulas.m_Valid, "unmatched Parameter projection must abort formula building");

    // 4. Formula Plain must still verify concrete nested generic field padding.
    Structure innerPad;
    Structure outerPad;
    Structure innerU64;
    Structure outerU64;
    innerPad.m_Type = Nominal("InnerPad");
    innerPad.m_Generics = {gpT};
    innerPad.m_Fields = {{"a", Type{"u8"}, {}}, {"b", gpT.m_Type, {}}};
    outerPad.m_Type = Nominal("OuterPad");
    outerPad.m_Generics = {gpT};
    Structure innerPadT;
    innerPadT.m_Type = Nominal("InnerPad<T>");
    innerPadT.m_Type.m_Traits->m_Parametric = true;
    innerPadT.m_InstanceOf = &innerPad;
    innerPadT.m_InstanceArgs = {gpT.m_Type};
    innerPadT.m_Fields = innerPad.m_Fields;
    outerPad.m_Fields = {{"inner", innerPadT.m_Type, {}}};
    const auto k_PadG = std::make_shared<CapFormulaGraph>();
    CapabilityGraph padCg;
    padCg.SetFormulaGraph(k_PadG);
    padCg.Add(innerPad);
    padCg.Add(innerPadT);
    padCg.Add(outerPad);
    static_cast<void>(padCg.Settle());
    Require(innerPad.m_CapFormulas.m_Valid && outerPad.m_CapFormulas.m_Valid,
            "padding templates must have structural formulas");

    innerU64.m_Type = Nominal("InnerPad<u64>");
    innerU64.m_InstanceOf = &innerPad;
    innerU64.m_InstanceArgs = {Type{"u64"}};
    innerU64.m_Fields = {{"a", Type{"u8"}, {}}, {"b", Type{"u64"}, {}}};
    SettleInstanceTraits(innerU64, false);
    outerU64.m_Type = Nominal("OuterPad<u64>");
    outerU64.m_InstanceOf = &outerPad;
    outerU64.m_InstanceArgs = {Type{"u64"}};
    outerU64.m_Fields = {{"inner", innerU64.m_Type, {}}};
    SettleInstanceTraits(outerU64, true); // outer wrapper itself has no inter-field padding
    Require(!innerU64.m_Type.Caps().m_Plain && !outerU64.m_Type.Caps().m_Plain,
            "formula Plain must reject outer when nested generic field has padding");

    // 5. Nested Nominal LoanDrop must include target borrows && destructor.
    Structure refDrop;
    Structure refDropT;
    Structure outerRef;
    Function dtor;
    refDrop.m_Type = Nominal("RefDrop");
    refDrop.m_Generics = {gpT};
    refDrop.m_RefStruct = true;
    refDrop.m_Type.m_Traits->m_Borrows = true;
    refDrop.m_Destructor = &dtor;
    refDrop.m_Type.m_Traits->m_Destructor = true;
    refDrop.m_Fields = {{"x", gpT.m_Type, {}}};
    refDropT.m_Type = Nominal("RefDrop<T>");
    refDropT.m_Type.m_Traits->m_Parametric = true;
    refDropT.m_Type.m_Traits->m_Borrows = true;
    refDropT.m_Type.m_Traits->m_Destructor = true;
    refDropT.m_RefStruct = true;
    refDropT.m_Destructor = &dtor;
    refDropT.m_InstanceOf = &refDrop;
    refDropT.m_InstanceArgs = {gpT.m_Type};
    refDropT.m_Fields = refDrop.m_Fields;
    outerRef.m_Type = Nominal("OuterRef");
    outerRef.m_Generics = {gpT};
    outerRef.m_RefStruct = true;
    outerRef.m_Type.m_Traits->m_Borrows = true;
    outerRef.m_Fields = {{"inner", refDropT.m_Type, {}}};
    const auto k_LdG = std::make_shared<CapFormulaGraph>();
    CapabilityGraph ldg;
    ldg.SetFormulaGraph(k_LdG);
    ldg.Add(refDrop);
    ldg.Add(refDropT);
    ldg.Add(outerRef);
    static_cast<void>(ldg.Settle());
    Require(outerRef.m_CapFormulas.m_Valid, "LoanDrop outer template must build formulas");
    const auto k_LdRes = outerRef.m_CapFormulas.EvalAll({Type::Compose(Type::Form::SharedReference, Type{"i32"})});
    Require(k_LdRes[static_cast<size_t>(CapProp::LoanDrop)],
            "nested RefDrop with destructor must make OuterRef LoanDrop");

    // 6. Deep DAG iterative substitute & invert_formula (chain > 2000) without stack overflow.
    CapFormulaGraph deep;
    uint32_t chain = deep.MakeParam(0, CapProp::Linear);
    for (int i = 0; i < 2500; ++i)
    {
        const uint32_t k_Leaf = deep.MakeParam(1, CapProp::Linear);
        chain = (i % 2 == 0) ? deep.MakeAnd(chain, k_Leaf) : deep.MakeOr(chain, k_Leaf);
    }
    const uint32_t k_NotLin = deep.MakeParamNotLinear(0);
    std::vector<std::array<uint32_t, k_CapPropCount>> deepArgs(2);
    deepArgs[0].fill(CapFormulaGraph::k_False);
    deepArgs[1].fill(CapFormulaGraph::k_False);
    deepArgs[0][static_cast<size_t>(CapProp::Linear)] = chain;
    std::unordered_map<uint32_t, uint32_t> subMemo;
    const uint32_t k_Inverted = deep.Substitute(deep, k_NotLin, deepArgs, {}, {}, subMemo);
    std::vector<uint8_t> evalMemo;
    Caps linCaps;
    linCaps.m_Linear = true;
    Caps copyCaps;
    copyCaps.m_Linear = false;
    Require(deep.Eval(k_Inverted, {copyCaps, copyCaps}, {0, 0}, evalMemo),
            "deep iterative De Morgan inversion must evaluate true for non-linear args");
    evalMemo.clear();
    Require(!deep.Eval(k_Inverted, {linCaps, linCaps}, {0, 0}, evalMemo),
            "deep iterative De Morgan inversion must evaluate false for linear args");
}
} // namespace

auto main() -> int
{
    LateFailure();
    ScopedInstances();
    TupleLoans();
    LateSingleton();
    SharedSuffix();
    PerPropertyAndFormulas();
    ReviewRegressions();
    return 0;
}
