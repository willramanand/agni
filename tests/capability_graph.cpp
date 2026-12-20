#include "capability_graph.hpp"

#include "language/Capabilities.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/GenericParam.hpp"
#include "model/Traits.hpp"
#include "model/Type.hpp"
#include "modules/Load.hpp"
#include "sema/check_program.h"
#include "source/SourceFile.hpp"
#include "syntax/Lexer.hpp"
#include "syntax/Parser.hpp"

#include <array>
#include <cstdio>
#include <memory>
#include <stdexcept>
#include <unordered_map>
#include <vector>

namespace {
using namespace Agni;

// The std snapshot stores these ordinal values directly. Keep this list
// independent of the rows that generate Type::Form and the rule table.
static_assert(Type::Named == 0 && Type::Optional == 1 && Type::SharedReference == 2 &&
              Type::MutableReference == 3 && Type::Owner == 4 && Type::Result == 5 &&
              Type::Array == 6 && Type::Parameter == 7 && Type::Pointer == 8 &&
              Type::ConstPointer == 9 && Type::Interface == 10 && Type::FnPointer == 11 &&
              Type::Tuple == 12);

void require(bool value, const char* message) {
    if (!value) {
        throw std::runtime_error(message);
    }
}

Type nominal(const char* name) {
    Type type{name};
    type.traits = std::make_shared<TypeTraits>();
    return type;
}

void late_failure() {
    // A phantom linear argument sees a recursive owner. Only the second
    // enum payload reveals the obligation that makes the instance fail Copy.
    Structure token, wrapper, instance;
    Enumeration cycle;
    token.type = nominal("Token");
    token.linear = true;
    wrapper.generics.emplace_back().linear = true;
    cycle.type = nominal("Cycle");
    cycle.type.traits->enumeration = true;
    instance.type = nominal("Wrapper<own Cycle>");
    instance.instance_of = &wrapper;
    instance.instance_args = {Type::compose(Type::Owner, cycle.type)};
    auto& variant = cycle.variants.emplace_back();
    variant.fields.push_back({"back", instance.type, {}});
    variant.fields.push_back({"late", Type::result(Type{"i32"}, token.type), {}});

    CapabilityGraph graph;
    graph.add(instance);
    graph.add(cycle);
    graph.add(token);
    const auto work = graph.settle();
    require(work.nodes == 3 && work.edges == 3 && work.components == 2,
            "recursive instance and enum must settle together");
    require(work.evaluations > work.nodes && work.evaluations <= 5,
            "late failure must revisit the recursive reader");
    require(!instance.type.copyable() && instance.type.traits->linear_root &&
                cycle.type.contains_linear() && cycle.type.contains_result(),
            "failure after the back edge must reach the phantom argument");

    // A stale true on either side of the cycle could sustain the other.
    token.linear = false;
    graph.settle();
    require(instance.type.copyable() && cycle.type.copyable() && !cycle.type.contains_linear(),
            "a new pass must restart recursive obligations");
    token.linear = true;
    graph.settle();
    require(!instance.type.copyable(), "restoring the root must restore the failure");
}

void scoped_instances() {
    Structure wrapper, first, second;
    first.type = nominal("Box<T>");
    second.type = nominal("Box<T>");
    first.instance_of = second.instance_of = &wrapper;
    auto bounded = nominal("T");
    bounded.form = Type::Parameter;
    bounded.parameter_scope = "a";
    auto opaque = nominal("T");
    opaque.form = Type::Parameter;
    opaque.parameter_scope = "b";
    opaque.traits->copyable = false;
    first.instance_args = {bounded};
    second.instance_args = {opaque};
    first.fields.push_back({"value", bounded, {}});
    second.fields.push_back({"value", opaque, {}});
    settle_instance_traits(first);
    settle_instance_traits(second);
    require(first.type.copyable() && !second.type.copyable(), "provisional bounds");

    Structure tuple;
    tuple.tuple = true;
    tuple.type = nominal("(Box<T>, Box<T>)");
    tuple.fields = {{"0", first.type, {}}, {"1", second.type, {}}};
    CapabilityGraph graph;
    graph.add(tuple);
    graph.add(first);
    graph.add(second);
    const auto work = graph.settle();
    require(work.edges == 2 && work.components == 3 && !tuple.type.copyable() &&
                first.type.copyable() && !second.type.copyable(),
            "identically spelled instances with different bounds must stay distinct");

    Function drop;
    wrapper.destructor = &drop;
    graph.settle();
    require(tuple.type.needs_cleanup() && !first.type.copyable() && second.type.needs_cleanup(),
            "the template can acquire a destructor during signatures");
    wrapper.destructor = nullptr;
    graph.settle();
    require(!tuple.type.needs_cleanup() && first.type.copyable() && !second.type.copyable(),
            "a later request must forget a removed destructor");
}

void tuple_loans() {
    Structure tuple, view;
    tuple.type = nominal("tuple");
    tuple.tuple = true;
    view.type = nominal("View");
    view.ref_struct = true;
    view.type.traits->borrows = true;
    view.type.traits->destructor = true;
    view.fields.push_back({"field", Type::compose(Type::MutableReference, Type{"i32"}), {}});
    tuple.fields.push_back({"0", Type::compose(Type::Optional, view.type), {}});
    CapabilityGraph graph;
    graph.add(tuple);
    graph.add(view);
    graph.settle();
    require(tuple.ref_struct && tuple.type.contains_borrow() &&
                tuple.type.contains_mutable_borrow() && tuple.type.drop_reads_loans(),
            "tuple borrows, exclusive loans and destructor reads propagate together");
    tuple.fields.front().type = Type::compose(Type::SharedReference, view.type);
    graph.settle();
    require(tuple.fields.front().type.copyable() && tuple.type.contains_mutable_borrow(),
            "shared references retain the exclusive loans of their referent");
    view.fields.front().type = Type::compose(Type::SharedReference, Type{"i32"});
    graph.settle();
    require(tuple.type.contains_borrow() && !tuple.type.contains_mutable_borrow(),
            "changing the referent to shared-only must clear the propagated exclusive loan");
    view.fields.front().type = Type::compose(Type::MutableReference, Type{"i32"});
    graph.settle();
    require(tuple.type.contains_mutable_borrow(), "changing the referent must restore the loan");
    tuple.fields.front().type = Type::compose(Type::Pointer, view.type);
    const auto work = graph.settle();
    require(work.edges == 0 && !tuple.ref_struct && !tuple.type.contains_borrow() &&
                !tuple.type.contains_mutable_borrow() && !tuple.type.drop_reads_loans(),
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
    check(program, true);
    require(source.m_Diagnostics.empty(), "recursive singleton must check");
    for (const auto& instance : program.structure_instances) {
        if (instance->name == "Cell" && !instance->type.traits->parametric) {
            require(instance->type.contains_linear() && instance->type.contains_released_linear(),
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
        item.type = nominal("Item");
        graph.add(item);
    }
    for (size_t i = 1; i < items.size(); ++i) {
        const auto& suffix = items[i].type;
        items[i - 1].fields = {{"a", suffix, {}}, {"b", Type::array(suffix, 2), {}}};
    }
    items.back().type.traits->destructor = true;
    const auto work = graph.settle();
    require(work.nodes == items.size() && work.edges + 1 == work.nodes &&
                work.components == work.nodes && work.evaluations == work.nodes,
            "shared acyclic dependencies require one evaluation per object");
    require(items.front().type.needs_cleanup() && !items.front().type.copyable(),
            "suffix facts must reach the first declaration");
}

void per_property_and_formulas() {
    // 1. Cross-property reverse edge: `&Inner` derives `Transfer` from `Inner.Share`.
    Structure holder, inner;
    holder.type = nominal("Holder");
    holder.ref_struct = true;
    holder.type.traits->borrows = true;
    inner.type = nominal("Inner");
    inner.fields.push_back({"holder", Type::compose(Type::SharedReference, holder.type), {}});
    holder.fields.push_back({"inner", Type::compose(Type::SharedReference, inner.type), {}});

    CapabilityGraph marker_graph;
    marker_graph.add(holder);
    marker_graph.add(inner);
    auto w1 = marker_graph.settle();
    require(holder.type.caps().m_Share && holder.type.caps().m_Transfer &&
                !holder.type.caps().m_ReloadSafe,
            "cyclic &T markers must remain Share and Transfer");
    require(w1.prop_edges > 0, "per-property dependency edges must be recorded");

    inner.type.traits->interior_root = true;
    marker_graph.settle();
    require(!inner.type.caps().m_Share && !holder.type.caps().m_Share && !holder.type.caps().m_Transfer,
            "Share failure on Inner must propagate across Share -> Transfer edge to Holder");

    // 2. Shared CapFormulaGraph across generic templates & nested instances.
    Structure token;
    token.type = nominal("Token");
    token.linear = true;

    Structure pair_box;
    pair_box.type = nominal("PairBox");
    GenericParam gp_t, gp_u;
    gp_t.name = "T";
    gp_t.type = Type{"T"};
    gp_t.type.form = Type::Parameter;
    gp_t.type.parameter_scope = "pair";
    gp_u.name = "U";
    gp_u.type = Type{"U"};
    gp_u.type.form = Type::Parameter;
    gp_u.type.parameter_scope = "pair";
    pair_box.generics = {gp_t, gp_u};
    pair_box.fields = {
        {"first", gp_t.type, {}},
        {"second", gp_t.type, {}},
        {"third", Type::compose(Type::Optional, gp_t.type), {}},
        {"fourth", gp_u.type, {}},
    };

    Structure outer;
    outer.type = nominal("Outer");
    GenericParam gp_a;
    gp_a.name = "A";
    gp_a.type = Type{"A"};
    gp_a.type.form = Type::Parameter;
    gp_a.type.parameter_scope = "outer";
    outer.generics = {gp_a};

    Structure pair_a_i32;
    pair_a_i32.type = nominal("PairBox<A, i32>");
    pair_a_i32.type.traits->parametric = true;
    pair_a_i32.instance_of = &pair_box;
    pair_a_i32.instance_args = {gp_a.type, Type{"i32"}};
    pair_a_i32.fields = {
        {"first", gp_a.type, {}},
        {"second", gp_a.type, {}},
        {"third", Type::compose(Type::Optional, gp_a.type), {}},
        {"fourth", Type{"i32"}, {}},
    };
    outer.fields = {
        {"left", pair_a_i32.type, {}},
        {"right", pair_a_i32.type, {}},
    };

    auto fgraph = std::make_shared<CapFormulaGraph>();
    CapabilityGraph fg;
    fg.set_formula_graph(fgraph);
    fg.add(token);
    fg.add(pair_box);
    fg.add(pair_a_i32);
    fg.add(outer);
    const auto fw = fg.settle();
    require(pair_box.cap_formulas.m_Valid && outer.cap_formulas.m_Valid,
            "generic templates must build CapFormulas");
    require(fw.formula_nodes > 2 && fw.formula_nodes < 80,
            "repeated fields and nested templates must share formula DAG nodes");

    const auto eval_u32 = outer.cap_formulas.EvalAll({Type{"u32"}});
    require(eval_u32[static_cast<size_t>(CapProp::Copyable)] &&
                eval_u32[static_cast<size_t>(CapProp::Share)] &&
                eval_u32[static_cast<size_t>(CapProp::Transfer)] &&
                !eval_u32[static_cast<size_t>(CapProp::Linear)] &&
                !eval_u32[static_cast<size_t>(CapProp::Plain)],
            "Outer<u32> formula must allow Copy/Share/Transfer and reject Plain (Optional)");

    const auto eval_tok = outer.cap_formulas.EvalAll({token.type});
    require(!eval_tok[static_cast<size_t>(CapProp::Copyable)] &&
                eval_tok[static_cast<size_t>(CapProp::Linear)],
            "Outer<Token> formula must propagate linear through nested PairBox");

    const Type ptr_u8 = Type::compose(Type::Pointer, Type{"u8"});
    const auto eval_ptr = outer.cap_formulas.EvalAll({ptr_u8});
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
    hydrated_tmpl.type = nominal("Hydrated");
    hydrated_tmpl.snapshot_hydrated = true;
    GenericParam hp;
    hp.name = "H";
    hp.type = nominal("H");
    hp.type.form = Type::Parameter;
    hydrated_tmpl.generics = {hp};
    hydrated_tmpl.cap_formulas.m_Valid = true;
    hydrated_tmpl.cap_formulas.m_Graph = foreign_g;
    hydrated_tmpl.cap_formulas.m_Props.fill(CapFormulaGraph::k_False);
    hydrated_tmpl.cap_formulas.m_Props[static_cast<size_t>(CapProp::Share)] = f_root;
    hydrated_tmpl.cap_formulas.m_Props[static_cast<size_t>(CapProp::Transfer)] = f_root;

    Structure local_tmpl;
    local_tmpl.type = nominal("Local");
    GenericParam lp;
    lp.name = "L";
    lp.type = nominal("L");
    lp.type.form = Type::Parameter;
    local_tmpl.generics = {lp};

    Structure hydrated_inst;
    hydrated_inst.type = nominal("Hydrated<L>");
    hydrated_inst.type.traits->parametric = true;
    hydrated_inst.instance_of = &hydrated_tmpl;
    hydrated_inst.instance_args = {lp.type};
    hydrated_inst.fields = {{"h", lp.type, {}}};
    local_tmpl.fields = {{"inner", hydrated_inst.type, {}}};

    auto local_g = std::make_shared<CapFormulaGraph>();
    CapabilityGraph fg;
    fg.set_formula_graph(local_g);
    fg.add(hydrated_inst);
    fg.add(local_tmpl);
    fg.settle();
    require(local_tmpl.cap_formulas.m_Valid, "foreign hydrated graph substitution must succeed");
    const auto local_ptr =
        local_tmpl.cap_formulas.EvalAll({Type::compose(Type::Pointer, Type{"u8"})});
    require(!local_ptr[static_cast<size_t>(CapProp::Share)],
            "foreign formula substitution must preserve Share semantics");

    // 2. Multi-member template SCC (A<T> <-> B<T>) must expose SCC peer formulas cleanly.
    Structure scc_a, scc_b, inst_a_t, inst_b_t, tok;
    tok.type = nominal("Tok");
    tok.linear = true;
    GenericParam gp_t;
    gp_t.name = "T";
    gp_t.type = nominal("T");
    gp_t.type.form = Type::Parameter;
    gp_t.type.parameter_scope = "scc";
    scc_a.type = nominal("SccA");
    scc_a.generics = {gp_t};
    scc_b.type = nominal("SccB");
    scc_b.generics = {gp_t};
    inst_b_t.type = nominal("SccB<T>");
    inst_b_t.type.traits->parametric = true;
    inst_b_t.instance_of = &scc_b;
    inst_b_t.instance_args = {gp_t.type};
    inst_a_t.type = nominal("SccA<T>");
    inst_a_t.type.traits->parametric = true;
    inst_a_t.instance_of = &scc_a;
    inst_a_t.instance_args = {gp_t.type};
    scc_a.fields = {{"b", Type::compose(Type::Owner, inst_b_t.type), {}}};
    scc_b.fields = {
        {"a", Type::compose(Type::Optional, Type::compose(Type::Owner, inst_a_t.type)), {}},
        {"v", gp_t.type, {}}};
    inst_b_t.fields = scc_b.fields;
    inst_a_t.fields = scc_a.fields;

    auto scc_g = std::make_shared<CapFormulaGraph>();
    CapabilityGraph sg;
    sg.set_formula_graph(scc_g);
    sg.add(tok);
    sg.add(scc_a);
    sg.add(scc_b);
    sg.add(inst_a_t);
    sg.add(inst_b_t);
    sg.settle();
    require(scc_a.cap_formulas.m_Valid && scc_b.cap_formulas.m_Valid,
            "multi-member template SCC must build valid formulas for all members");
    const auto a_tok = scc_a.cap_formulas.EvalAll({tok.type});
    const auto b_tok = scc_b.cap_formulas.EvalAll({tok.type});
    require(a_tok[static_cast<size_t>(CapProp::Linear)] &&
                b_tok[static_cast<size_t>(CapProp::Linear)],
            "multi-member SCC must propagate Linear from SccB to SccA");

    // 3. Unmatched Parameter (e.g. T.Item projection) and non-formula parametric nominal must
    // abort.
    Structure proj_box;
    proj_box.type = nominal("ProjBox");
    proj_box.generics = {gp_t};
    Type unmatched{"T.Item"};
    unmatched.form = Type::Parameter;
    unmatched.parameter_scope = "scc";
    proj_box.fields = {{"p", unmatched, {}}};
    auto proj_g = std::make_shared<CapFormulaGraph>();
    CapabilityGraph pg;
    pg.set_formula_graph(proj_g);
    pg.add(proj_box);
    pg.settle();
    require(!proj_box.cap_formulas.m_Valid,
            "unmatched Parameter projection must abort formula building");

    // 4. Formula Plain must still verify concrete nested generic field padding.
    Structure inner_pad, outer_pad, inner_u64, outer_u64;
    inner_pad.type = nominal("InnerPad");
    inner_pad.generics = {gp_t};
    inner_pad.fields = {{"a", Type{"u8"}, {}}, {"b", gp_t.type, {}}};
    outer_pad.type = nominal("OuterPad");
    outer_pad.generics = {gp_t};
    Structure inner_pad_t;
    inner_pad_t.type = nominal("InnerPad<T>");
    inner_pad_t.type.traits->parametric = true;
    inner_pad_t.instance_of = &inner_pad;
    inner_pad_t.instance_args = {gp_t.type};
    inner_pad_t.fields = inner_pad.fields;
    outer_pad.fields = {{"inner", inner_pad_t.type, {}}};
    auto pad_g = std::make_shared<CapFormulaGraph>();
    CapabilityGraph pad_cg;
    pad_cg.set_formula_graph(pad_g);
    pad_cg.add(inner_pad);
    pad_cg.add(inner_pad_t);
    pad_cg.add(outer_pad);
    pad_cg.settle();
    require(inner_pad.cap_formulas.m_Valid && outer_pad.cap_formulas.m_Valid,
            "padding templates must have structural formulas");

    inner_u64.type = nominal("InnerPad<u64>");
    inner_u64.instance_of = &inner_pad;
    inner_u64.instance_args = {Type{"u64"}};
    inner_u64.fields = {{"a", Type{"u8"}, {}}, {"b", Type{"u64"}, {}}};
    settle_instance_traits(inner_u64, false);
    outer_u64.type = nominal("OuterPad<u64>");
    outer_u64.instance_of = &outer_pad;
    outer_u64.instance_args = {Type{"u64"}};
    outer_u64.fields = {{"inner", inner_u64.type, {}}};
    settle_instance_traits(outer_u64, true); // outer wrapper itself has no inter-field padding
    require(!inner_u64.type.caps().m_Plain && !outer_u64.type.caps().m_Plain,
            "formula Plain must reject outer when nested generic field has padding");

    // 5. Nested Nominal LoanDrop must include target borrows && destructor.
    Structure ref_drop, ref_drop_t, outer_ref;
    Function dtor;
    ref_drop.type = nominal("RefDrop");
    ref_drop.generics = {gp_t};
    ref_drop.ref_struct = true;
    ref_drop.type.traits->borrows = true;
    ref_drop.destructor = &dtor;
    ref_drop.type.traits->destructor = true;
    ref_drop.fields = {{"x", gp_t.type, {}}};
    ref_drop_t.type = nominal("RefDrop<T>");
    ref_drop_t.type.traits->parametric = true;
    ref_drop_t.type.traits->borrows = true;
    ref_drop_t.type.traits->destructor = true;
    ref_drop_t.ref_struct = true;
    ref_drop_t.destructor = &dtor;
    ref_drop_t.instance_of = &ref_drop;
    ref_drop_t.instance_args = {gp_t.type};
    ref_drop_t.fields = ref_drop.fields;
    outer_ref.type = nominal("OuterRef");
    outer_ref.generics = {gp_t};
    outer_ref.ref_struct = true;
    outer_ref.type.traits->borrows = true;
    outer_ref.fields = {{"inner", ref_drop_t.type, {}}};
    auto ld_g = std::make_shared<CapFormulaGraph>();
    CapabilityGraph ldg;
    ldg.set_formula_graph(ld_g);
    ldg.add(ref_drop);
    ldg.add(ref_drop_t);
    ldg.add(outer_ref);
    ldg.settle();
    require(outer_ref.cap_formulas.m_Valid, "LoanDrop outer template must build formulas");
    const auto ld_res =
        outer_ref.cap_formulas.EvalAll({Type::compose(Type::SharedReference, Type{"i32"})});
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
