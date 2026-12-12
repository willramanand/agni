#include "capability_graph.hpp"

#include "crux.hpp"

#include <cstdio>
#include <memory>
#include <stdexcept>
#include <vector>

namespace {
using namespace crux;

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
    Source source{"singleton.cx",
                  "module main; linear struct Token { value: i32; } "
                  "struct Cell<T> { next: own Cell<T>?; token: Token; v: T; } "
                  "drop fn Cell(self: &mut Self) {} "
                  "fn main() { let start: Cell<u8>? = null; }",
                  {}};
    auto program = load_program(source, parse(source, lex(source)), ".");
    check(program, true);
    require(source.diagnostics.empty(), "recursive singleton must check");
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
} // namespace

int main() {
    try {
        late_failure();
        scoped_instances();
        tuple_loans();
        late_singleton();
        shared_suffix();
    } catch (const std::exception& error) {
        std::fprintf(stderr, "%s\n", error.what());
        return 1;
    }
}
