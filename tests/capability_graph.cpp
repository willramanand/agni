#include "capability_graph.hpp"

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
#include <memory>
#include <stdexcept>
#include <unordered_map>
#include <utility>
#include <vector>

namespace {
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

void require(bool value, const char* message) {
    if (!value) {
        throw std::runtime_error(message);
    }
}

Type nominal(const char* name) {
    Type type{name};
    type.m_Traits = std::make_shared<TypeTraits>();
    return type;
}

void late_failure() {
    // A phantom linear argument sees a recursive owner. Only the second
    // enum payload reveals the obligation that makes the instance fail Copy.
    Structure token, wrapper, instance;
    Enumeration cycle;
    token.m_Type = nominal("Token");
    token.m_Linear = true;
    wrapper.m_Generics.emplace_back().m_Linear = true;
    cycle.m_Type = nominal("Cycle");
    cycle.m_Type.m_Traits->m_Enumeration = true;
    instance.m_Type = nominal("Wrapper<own Cycle>");
    instance.m_InstanceOf = &wrapper;
    instance.m_InstanceArgs = {Type::Compose(Type::Form::Owner, cycle.m_Type)};
    auto& variant = cycle.m_Variants.emplace_back();
    variant.m_Fields.push_back({"back", instance.m_Type, {}});
    variant.m_Fields.push_back({"late", Type::Result(Type{"i32"}, token.m_Type), {}});

    CapabilityGraph graph;
    graph.add(instance);
    graph.add(cycle);
    graph.add(token);
    const auto work = graph.settle();
    require(work.nodes == 3 && work.edges == 3 && work.components == 2,
            "recursive instance and enum must settle together");
    require(work.evaluations > work.nodes && work.evaluations <= 5,
            "late failure must revisit the recursive reader");
    require(!instance.m_Type.Copyable() && instance.m_Type.m_Traits->m_LinearRoot &&
                cycle.m_Type.ContainsLinear() && cycle.m_Type.ContainsResult(),
            "failure after the back edge must reach the phantom argument");

    // A stale true on either side of the cycle could sustain the other.
    token.m_Linear = false;
    graph.settle();
    require(instance.m_Type.Copyable() && cycle.m_Type.Copyable() && !cycle.m_Type.ContainsLinear(),
            "a new pass must restart recursive obligations");
    token.m_Linear = true;
    graph.settle();
    require(!instance.m_Type.Copyable(), "restoring the root must restore the failure");
}

void scoped_instances() {
    Structure wrapper, first, second;
    first.m_Type = nominal("Box<T>");
    second.m_Type = nominal("Box<T>");
    first.m_InstanceOf = second.m_InstanceOf = &wrapper;
    auto bounded = nominal("T");
    bounded.m_Form = Type::Form::Parameter;
    bounded.m_ParameterScope = "a";
    auto opaque = nominal("T");
    opaque.m_Form = Type::Form::Parameter;
    opaque.m_ParameterScope = "b";
    opaque.m_Traits->m_Copyable = false;
    first.m_InstanceArgs = {bounded};
    second.m_InstanceArgs = {opaque};
    first.m_Fields.push_back({"value", bounded, {}});
    second.m_Fields.push_back({"value", opaque, {}});
    settle_instance_traits(first);
    settle_instance_traits(second);
    require(first.m_Type.Copyable() && !second.m_Type.Copyable(), "provisional bounds");

    Structure tuple;
    tuple.m_Tuple = true;
    tuple.m_Type = nominal("(Box<T>, Box<T>)");
    tuple.m_Fields = {{"0", first.m_Type, {}}, {"1", second.m_Type, {}}};
    CapabilityGraph graph;
    graph.add(tuple);
    graph.add(first);
    graph.add(second);
    const auto work = graph.settle();
    require(work.edges == 2 && work.components == 3 && !tuple.m_Type.Copyable() &&
                first.m_Type.Copyable() && !second.m_Type.Copyable(),
            "identically spelled instances with different bounds must stay distinct");

    Function drop;
    wrapper.m_Destructor = &drop;
    graph.settle();
    require(tuple.m_Type.NeedsCleanup() && !first.m_Type.Copyable() && second.m_Type.NeedsCleanup(),
            "the template can acquire a destructor during signatures");
    wrapper.m_Destructor = nullptr;
    graph.settle();
    require(!tuple.m_Type.NeedsCleanup() && first.m_Type.Copyable() && !second.m_Type.Copyable(),
            "a later request must forget a removed destructor");
}

void tuple_loans() {
    Structure tuple, view;
    tuple.m_Type = nominal("tuple");
    tuple.m_Tuple = true;
    view.m_Type = nominal("View");
    view.m_RefStruct = true;
    view.m_Type.m_Traits->m_Borrows = true;
    view.m_Type.m_Traits->m_Destructor = true;
    view.m_Fields.push_back({"field", Type::Compose(Type::Form::MutableReference, Type{"i32"}), {}});
    tuple.m_Fields.push_back({"0", Type::Compose(Type::Form::Optional, view.m_Type), {}});
    CapabilityGraph graph;
    graph.add(tuple);
    graph.add(view);
    graph.settle();
    require(tuple.m_RefStruct && tuple.m_Type.ContainsBorrow() &&
                tuple.m_Type.ContainsMutableBorrow() && tuple.m_Type.DropReadsLoans(),
            "tuple borrows, exclusive loans and destructor reads propagate together");
    tuple.m_Fields.front().m_Type = Type::Compose(Type::Form::SharedReference, view.m_Type);
    graph.settle();
    require(tuple.m_Fields.front().m_Type.Copyable() && tuple.m_Type.ContainsMutableBorrow(),
            "shared references retain the exclusive loans of their referent");
    view.m_Fields.front().m_Type = Type::Compose(Type::Form::SharedReference, Type{"i32"});
    graph.settle();
    require(tuple.m_Type.ContainsBorrow() && !tuple.m_Type.ContainsMutableBorrow(),
            "changing the referent to shared-only must clear the propagated exclusive loan");
    view.m_Fields.front().m_Type = Type::Compose(Type::Form::MutableReference, Type{"i32"});
    graph.settle();
    require(tuple.m_Type.ContainsMutableBorrow(), "changing the referent must restore the loan");
    tuple.m_Fields.front().m_Type = Type::Compose(Type::Form::Pointer, view.m_Type);
    const auto work = graph.settle();
    require(work.edges == 0 && !tuple.m_RefStruct && !tuple.m_Type.ContainsBorrow() &&
                !tuple.m_Type.ContainsMutableBorrow() && !tuple.m_Type.DropReadsLoans(),
            "rebuild edges when a field becomes a raw pointer");
}

void late_singleton() {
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
    require(source.m_Diagnostics.empty(), "recursive singleton must check");
    for (const auto& instance : program.m_StructureInstances) {
        if (instance->m_Name == "Cell" && !instance->m_Type.m_Traits->m_Parametric) {
            require(instance->m_Type.ContainsLinear() && instance->m_Type.ContainsReleasedLinear(),
                    "the owner of Self must release the late linear obligation");
            return;
        }
    }
    require(false, "missing body-made singleton");
}

void shared_suffix() {
    // Every level reads the same suffix twice, in reverse dependency order.
    // Names deliberately coincide so distinct objects cannot key on spelling.
    std::vector<Structure> items(4096);
    CapabilityGraph graph;
    for (auto& item : items) {
        item.m_Type = nominal("Item");
        graph.add(item);
    }
    for (size_t i = 1; i < items.size(); ++i) {
        const auto& suffix = items[i].m_Type;
        items[i - 1].m_Fields = {{"a", suffix, {}}, {"b", Type::Array(suffix, 2), {}}};
    }
    items.back().m_Type.m_Traits->m_Destructor = true;
    const auto work = graph.settle();
    require(work.nodes == items.size() && work.edges + 1 == work.nodes &&
                work.components == work.nodes && work.evaluations == work.nodes,
            "shared acyclic dependencies require one evaluation per object");
    require(items.front().m_Type.NeedsCleanup() && !items.front().m_Type.Copyable(),
            "suffix facts must reach the first declaration");
}

void per_property_and_formulas() {
    // 1. Cross-property reverse edge: `&Inner` derives `Transfer` from `Inner.Share`.
    Structure holder, inner;
    holder.m_Type = nominal("Holder");
    holder.m_RefStruct = true;
    holder.m_Type.m_Traits->m_Borrows = true;
    inner.m_Type = nominal("Inner");
    inner.m_Fields.push_back({"holder", Type::Compose(Type::Form::SharedReference, holder.m_Type), {}});
    holder.m_Fields.push_back({"inner", Type::Compose(Type::Form::SharedReference, inner.m_Type), {}});

    CapabilityGraph marker_graph;
    marker_graph.add(holder);
    marker_graph.add(inner);
    auto w1 = marker_graph.settle();
    require(holder.m_Type.Caps().m_Share && holder.m_Type.Caps().m_Transfer &&
                !holder.m_Type.Caps().m_ReloadSafe,
            "cyclic &T markers must remain Share and Transfer");
    require(w1.prop_edges > 0, "per-property dependency edges must be recorded");

    inner.m_Type.m_Traits->m_InteriorRoot = true;
    marker_graph.settle();
    require(!inner.m_Type.Caps().m_Share && !holder.m_Type.Caps().m_Share && !holder.m_Type.Caps().m_Transfer,
            "Share failure on Inner must propagate across Share -> Transfer edge to Holder");

    // 2. Shared CapFormulaGraph across generic templates & nested instances.
    Structure token;
    token.m_Type = nominal("Token");
    token.m_Linear = true;

    Structure pair_box;
    pair_box.m_Type = nominal("PairBox");
    GenericParam gp_t, gp_u;
    gp_t.m_Name = "T";
    gp_t.m_Type = Type{"T"};
    gp_t.m_Type.m_Form = Type::Form::Parameter;
    gp_t.m_Type.m_ParameterScope = "pair";
    gp_u.m_Name = "U";
    gp_u.m_Type = Type{"U"};
    gp_u.m_Type.m_Form = Type::Form::Parameter;
    gp_u.m_Type.m_ParameterScope = "pair";
    pair_box.m_Generics = {gp_t, gp_u};
    pair_box.m_Fields = {
        {"first", gp_t.m_Type, {}},
        {"second", gp_t.m_Type, {}},
        {"third", Type::Compose(Type::Form::Optional, gp_t.m_Type), {}},
        {"fourth", gp_u.m_Type, {}},
    };

    Structure outer;
    outer.m_Type = nominal("Outer");
    GenericParam gp_a;
    gp_a.m_Name = "A";
    gp_a.m_Type = Type{"A"};
    gp_a.m_Type.m_Form = Type::Form::Parameter;
    gp_a.m_Type.m_ParameterScope = "outer";
    outer.m_Generics = {gp_a};

    Structure pair_a_i32;
    pair_a_i32.m_Type = nominal("PairBox<A, i32>");
    pair_a_i32.m_Type.m_Traits->m_Parametric = true;
    pair_a_i32.m_InstanceOf = &pair_box;
    pair_a_i32.m_InstanceArgs = {gp_a.m_Type, Type{"i32"}};
    pair_a_i32.m_Fields = {
        {"first", gp_a.m_Type, {}},
        {"second", gp_a.m_Type, {}},
        {"third", Type::Compose(Type::Form::Optional, gp_a.m_Type), {}},
        {"fourth", Type{"i32"}, {}},
    };
    outer.m_Fields = {
        {"left", pair_a_i32.m_Type, {}},
        {"right", pair_a_i32.m_Type, {}},
    };

    auto fgraph = std::make_shared<CapFormulaGraph>();
    CapabilityGraph fg;
    fg.set_formula_graph(fgraph);
    fg.add(token);
    fg.add(pair_box);
    fg.add(pair_a_i32);
    fg.add(outer);
    const auto fw = fg.settle();
    require(pair_box.m_CapFormulas.m_Valid && outer.m_CapFormulas.m_Valid,
            "generic templates must build CapFormulas");
    require(fw.formula_nodes > 2 && fw.formula_nodes < 80,
            "repeated fields and nested templates must share formula DAG nodes");

    const auto eval_u32 = outer.m_CapFormulas.EvalAll({Type{"u32"}});
    require(eval_u32[static_cast<size_t>(CapProp::Copyable)] &&
                eval_u32[static_cast<size_t>(CapProp::Share)] &&
                eval_u32[static_cast<size_t>(CapProp::Transfer)] &&
                !eval_u32[static_cast<size_t>(CapProp::Linear)] &&
                !eval_u32[static_cast<size_t>(CapProp::Plain)],
            "Outer<u32> formula must allow Copy/Share/Transfer and reject Plain (Optional)");

    const auto eval_tok = outer.m_CapFormulas.EvalAll({token.m_Type});
    require(!eval_tok[static_cast<size_t>(CapProp::Copyable)] &&
                eval_tok[static_cast<size_t>(CapProp::Linear)],
            "Outer<Token> formula must propagate linear through nested PairBox");

    const Type ptr_u8 = Type::Compose(Type::Form::Pointer, Type{"u8"});
    const auto eval_ptr = outer.m_CapFormulas.EvalAll({ptr_u8});
    require(eval_ptr[static_cast<size_t>(CapProp::Copyable)] &&
                !eval_ptr[static_cast<size_t>(CapProp::Share)] &&
                !eval_ptr[static_cast<size_t>(CapProp::Transfer)] &&
                !eval_ptr[static_cast<size_t>(CapProp::ReloadSafe)],
            "Outer<u8*> formula must remain Copyable and reject Share/Transfer/ReloadSafe");
}

void review_regressions() {
    // 1. Foreign CapFormulaGraph substitution must index src.nodes (no OOB on smaller dst graph).
    auto foreign_g = std::make_shared<CapFormulaGraph>();
    uint32_t f_root = foreign_g->MakeParam(0, CapProp::Share);
    for (uint16_t p = 0; p < 16; ++p) {
        f_root = foreign_g->MakeAnd(f_root, foreign_g->MakeParam(0, CapProp::Share));
        f_root = foreign_g->MakeOr(f_root, foreign_g->MakeParam(0, CapProp::Transfer));
    }
    Structure hydrated_tmpl;
    hydrated_tmpl.m_Type = nominal("Hydrated");
    hydrated_tmpl.m_SnapshotHydrated = true;
    GenericParam hp;
    hp.m_Name = "H";
    hp.m_Type = nominal("H");
    hp.m_Type.m_Form = Type::Form::Parameter;
    hydrated_tmpl.m_Generics = {hp};
    hydrated_tmpl.m_CapFormulas.m_Valid = true;
    hydrated_tmpl.m_CapFormulas.m_Graph = foreign_g;
    hydrated_tmpl.m_CapFormulas.m_Props.fill(CapFormulaGraph::k_False);
    hydrated_tmpl.m_CapFormulas.m_Props[static_cast<size_t>(CapProp::Share)] = f_root;
    hydrated_tmpl.m_CapFormulas.m_Props[static_cast<size_t>(CapProp::Transfer)] = f_root;

    Structure local_tmpl;
    local_tmpl.m_Type = nominal("Local");
    GenericParam lp;
    lp.m_Name = "L";
    lp.m_Type = nominal("L");
    lp.m_Type.m_Form = Type::Form::Parameter;
    local_tmpl.m_Generics = {lp};

    Structure hydrated_inst;
    hydrated_inst.m_Type = nominal("Hydrated<L>");
    hydrated_inst.m_Type.m_Traits->m_Parametric = true;
    hydrated_inst.m_InstanceOf = &hydrated_tmpl;
    hydrated_inst.m_InstanceArgs = {lp.m_Type};
    hydrated_inst.m_Fields = {{"h", lp.m_Type, {}}};
    local_tmpl.m_Fields = {{"inner", hydrated_inst.m_Type, {}}};

    auto local_g = std::make_shared<CapFormulaGraph>();
    CapabilityGraph fg;
    fg.set_formula_graph(local_g);
    fg.add(hydrated_inst);
    fg.add(local_tmpl);
    fg.settle();
    require(local_tmpl.m_CapFormulas.m_Valid, "foreign hydrated graph substitution must succeed");
    const auto local_ptr =
        local_tmpl.m_CapFormulas.EvalAll({Type::Compose(Type::Form::Pointer, Type{"u8"})});
    require(!local_ptr[static_cast<size_t>(CapProp::Share)],
            "foreign formula substitution must preserve Share semantics");

    // 2. Multi-member template SCC (A<T> <-> B<T>) must expose SCC peer formulas cleanly.
    Structure scc_a, scc_b, inst_a_t, inst_b_t, tok;
    tok.m_Type = nominal("Tok");
    tok.m_Linear = true;
    GenericParam gp_t;
    gp_t.m_Name = "T";
    gp_t.m_Type = nominal("T");
    gp_t.m_Type.m_Form = Type::Form::Parameter;
    gp_t.m_Type.m_ParameterScope = "scc";
    scc_a.m_Type = nominal("SccA");
    scc_a.m_Generics = {gp_t};
    scc_b.m_Type = nominal("SccB");
    scc_b.m_Generics = {gp_t};
    inst_b_t.m_Type = nominal("SccB<T>");
    inst_b_t.m_Type.m_Traits->m_Parametric = true;
    inst_b_t.m_InstanceOf = &scc_b;
    inst_b_t.m_InstanceArgs = {gp_t.m_Type};
    inst_a_t.m_Type = nominal("SccA<T>");
    inst_a_t.m_Type.m_Traits->m_Parametric = true;
    inst_a_t.m_InstanceOf = &scc_a;
    inst_a_t.m_InstanceArgs = {gp_t.m_Type};
    scc_a.m_Fields = {{"b", Type::Compose(Type::Form::Owner, inst_b_t.m_Type), {}}};
    scc_b.m_Fields = {
        {"a", Type::Compose(Type::Form::Optional, Type::Compose(Type::Form::Owner, inst_a_t.m_Type)), {}},
        {"v", gp_t.m_Type, {}}};
    inst_b_t.m_Fields = scc_b.m_Fields;
    inst_a_t.m_Fields = scc_a.m_Fields;

    auto scc_g = std::make_shared<CapFormulaGraph>();
    CapabilityGraph sg;
    sg.set_formula_graph(scc_g);
    sg.add(tok);
    sg.add(scc_a);
    sg.add(scc_b);
    sg.add(inst_a_t);
    sg.add(inst_b_t);
    sg.settle();
    require(scc_a.m_CapFormulas.m_Valid && scc_b.m_CapFormulas.m_Valid,
            "multi-member template SCC must build valid formulas for all members");
    const auto a_tok = scc_a.m_CapFormulas.EvalAll({tok.m_Type});
    const auto b_tok = scc_b.m_CapFormulas.EvalAll({tok.m_Type});
    require(a_tok[static_cast<size_t>(CapProp::Linear)] &&
                b_tok[static_cast<size_t>(CapProp::Linear)],
            "multi-member SCC must propagate Linear from SccB to SccA");

    // 3. Unmatched Parameter (e.g. T.Item projection) and non-formula parametric nominal must
    // abort.
    Structure proj_box;
    proj_box.m_Type = nominal("ProjBox");
    proj_box.m_Generics = {gp_t};
    Type unmatched{"T.Item"};
    unmatched.m_Form = Type::Form::Parameter;
    unmatched.m_ParameterScope = "scc";
    proj_box.m_Fields = {{"p", unmatched, {}}};
    auto proj_g = std::make_shared<CapFormulaGraph>();
    CapabilityGraph pg;
    pg.set_formula_graph(proj_g);
    pg.add(proj_box);
    pg.settle();
    require(!proj_box.m_CapFormulas.m_Valid,
            "unmatched Parameter projection must abort formula building");

    // 4. Formula Plain must still verify concrete nested generic field padding.
    Structure inner_pad, outer_pad, inner_u64, outer_u64;
    inner_pad.m_Type = nominal("InnerPad");
    inner_pad.m_Generics = {gp_t};
    inner_pad.m_Fields = {{"a", Type{"u8"}, {}}, {"b", gp_t.m_Type, {}}};
    outer_pad.m_Type = nominal("OuterPad");
    outer_pad.m_Generics = {gp_t};
    Structure inner_pad_t;
    inner_pad_t.m_Type = nominal("InnerPad<T>");
    inner_pad_t.m_Type.m_Traits->m_Parametric = true;
    inner_pad_t.m_InstanceOf = &inner_pad;
    inner_pad_t.m_InstanceArgs = {gp_t.m_Type};
    inner_pad_t.m_Fields = inner_pad.m_Fields;
    outer_pad.m_Fields = {{"inner", inner_pad_t.m_Type, {}}};
    auto pad_g = std::make_shared<CapFormulaGraph>();
    CapabilityGraph pad_cg;
    pad_cg.set_formula_graph(pad_g);
    pad_cg.add(inner_pad);
    pad_cg.add(inner_pad_t);
    pad_cg.add(outer_pad);
    pad_cg.settle();
    require(inner_pad.m_CapFormulas.m_Valid && outer_pad.m_CapFormulas.m_Valid,
            "padding templates must have structural formulas");

    inner_u64.m_Type = nominal("InnerPad<u64>");
    inner_u64.m_InstanceOf = &inner_pad;
    inner_u64.m_InstanceArgs = {Type{"u64"}};
    inner_u64.m_Fields = {{"a", Type{"u8"}, {}}, {"b", Type{"u64"}, {}}};
    settle_instance_traits(inner_u64, false);
    outer_u64.m_Type = nominal("OuterPad<u64>");
    outer_u64.m_InstanceOf = &outer_pad;
    outer_u64.m_InstanceArgs = {Type{"u64"}};
    outer_u64.m_Fields = {{"inner", inner_u64.m_Type, {}}};
    settle_instance_traits(outer_u64, true); // outer wrapper itself has no inter-field padding
    require(!inner_u64.m_Type.Caps().m_Plain && !outer_u64.m_Type.Caps().m_Plain,
            "formula Plain must reject outer when nested generic field has padding");

    // 5. Nested Nominal LoanDrop must include target borrows && destructor.
    Structure ref_drop, ref_drop_t, outer_ref;
    Function dtor;
    ref_drop.m_Type = nominal("RefDrop");
    ref_drop.m_Generics = {gp_t};
    ref_drop.m_RefStruct = true;
    ref_drop.m_Type.m_Traits->m_Borrows = true;
    ref_drop.m_Destructor = &dtor;
    ref_drop.m_Type.m_Traits->m_Destructor = true;
    ref_drop.m_Fields = {{"x", gp_t.m_Type, {}}};
    ref_drop_t.m_Type = nominal("RefDrop<T>");
    ref_drop_t.m_Type.m_Traits->m_Parametric = true;
    ref_drop_t.m_Type.m_Traits->m_Borrows = true;
    ref_drop_t.m_Type.m_Traits->m_Destructor = true;
    ref_drop_t.m_RefStruct = true;
    ref_drop_t.m_Destructor = &dtor;
    ref_drop_t.m_InstanceOf = &ref_drop;
    ref_drop_t.m_InstanceArgs = {gp_t.m_Type};
    ref_drop_t.m_Fields = ref_drop.m_Fields;
    outer_ref.m_Type = nominal("OuterRef");
    outer_ref.m_Generics = {gp_t};
    outer_ref.m_RefStruct = true;
    outer_ref.m_Type.m_Traits->m_Borrows = true;
    outer_ref.m_Fields = {{"inner", ref_drop_t.m_Type, {}}};
    auto ld_g = std::make_shared<CapFormulaGraph>();
    CapabilityGraph ldg;
    ldg.set_formula_graph(ld_g);
    ldg.add(ref_drop);
    ldg.add(ref_drop_t);
    ldg.add(outer_ref);
    ldg.settle();
    require(outer_ref.m_CapFormulas.m_Valid, "LoanDrop outer template must build formulas");
    const auto ld_res =
        outer_ref.m_CapFormulas.EvalAll({Type::Compose(Type::Form::SharedReference, Type{"i32"})});
    require(ld_res[static_cast<size_t>(CapProp::LoanDrop)],
            "nested RefDrop with destructor must make OuterRef LoanDrop");

    // 6. Deep DAG iterative substitute & invert_formula (chain > 2000) without stack overflow.
    CapFormulaGraph deep;
    uint32_t chain = deep.MakeParam(0, CapProp::Linear);
    for (int i = 0; i < 2500; ++i) {
        const uint32_t leaf = deep.MakeParam(1, CapProp::Linear);
        chain = (i % 2 == 0) ? deep.MakeAnd(chain, leaf) : deep.MakeOr(chain, leaf);
    }
    const uint32_t not_lin = deep.MakeParamNotLinear(0);
    std::vector<std::array<uint32_t, k_CapPropCount>> deep_args(2);
    deep_args[0].fill(CapFormulaGraph::k_False);
    deep_args[1].fill(CapFormulaGraph::k_False);
    deep_args[0][static_cast<size_t>(CapProp::Linear)] = chain;
    std::unordered_map<uint32_t, uint32_t> sub_memo;
    const uint32_t inverted = deep.Substitute(deep, not_lin, deep_args, {}, {}, sub_memo);
    std::vector<uint8_t> eval_memo;
    Caps lin_caps;
    lin_caps.m_Linear = true;
    Caps copy_caps;
    copy_caps.m_Linear = false;
    require(deep.Eval(inverted, {copy_caps, copy_caps}, {0, 0}, eval_memo),
            "deep iterative De Morgan inversion must evaluate true for non-linear args");
    eval_memo.clear();
    require(!deep.Eval(inverted, {lin_caps, lin_caps}, {0, 0}, eval_memo),
            "deep iterative De Morgan inversion must evaluate false for linear args");
}
} // namespace

int main() {
    try {
        late_failure();
        scoped_instances();
        tuple_loans();
        late_singleton();
        shared_suffix();
        per_property_and_formulas();
        review_regressions();
    } catch (const std::exception& error) {
        std::fprintf(stderr, "%s\n", error.what());
        return 1;
    }
}
