#include "sema/const_eval/Internal.hpp"

#include "model/TypeIdentity.hpp"
#include "sema/reflection.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace Agni::const_eval::internal {

const Machine::MetaScope* Machine::find_meta_scope(int sym) const {
    for (auto it = meta_scopes.rbegin(); it != meta_scopes.rend(); ++it) {
        if (it->symbol == sym) {
            return &(*it);
        }
    }
    return nullptr;
}

Type Machine::substitute_meta(const Type& t) const {
    if (t.form == Type::Parameter) {
        for (auto it = meta_scopes.rbegin(); it != meta_scopes.rend(); ++it) {
            if (!it->param_name.empty() && it->param_name == t.name) {
                return it->field_type;
            }
        }
        return t;
    }
    if (t.form == Type::Array && t.element) {
        return Type::array(substitute_meta(*t.element), t.length, t.length_text);
    }
    if ((t.form == Type::Optional || t.form == Type::SharedReference ||
         t.form == Type::MutableReference || t.form == Type::Pointer ||
         t.form == Type::ConstPointer || t.form == Type::Owner) &&
        t.element) {
        return Type::compose(t.form, substitute_meta(*t.element));
    }
    if (t.form == Type::Result && t.element && t.error) {
        return Type::result(substitute_meta(*t.element), substitute_meta(*t.error));
    }
    return t;
}

Type Machine::concrete(const Type& t) const {
    const Type substituted =
        instance_of ? generics->substitute(*instance_of, instance_args, t) : t;
    return substitute_meta(substituted);
}

void Machine::fail(std::string why, Span at) {
    if (!failure) {
        failure.emplace(std::move(why), at);
    }
}

// Charges `n` steps at once: an aggregate built or copied costs one step per scalar cell,
// so the step budget bounds memory and per-step work too.
bool Machine::charge(uint64_t n, Span at) {
    if (failed()) {
        return false;
    }
    if (n > step_budget - steps) {
        fail("const fn evaluation ran over its budget of " + std::to_string(step_budget) +
                 " steps (an endless loop?)",
             at);
        return false;
    }
    steps += n;
    return true;
}

bool Machine::tick(Span at) {
    return charge(1, at);
}

uint64_t Machine::cells(const Value& v) {
    if (v.text) {
        return std::max<uint64_t>(1, v.text->size());
    }
    if (v.parts.empty()) {
        return 1;
    }
    uint64_t n = 0;
    for (const Value& part : v.parts) {
        n += cells(part);
    }
    return n;
}

// A copy of a local / place: an aggregate is charged by its scalar cells (a scalar's copy
// is in the read's own step).
Value Machine::copied(const Value& v, Span at) {
    if (!v.parts.empty() && !charge(cells(v), at)) {
        return {};
    }
    return v;
}

Value Machine::zero_value(const Type& t, Span at) {
    if (!tick(at)) {
        return {};
    }
    if (t.form == Type::Array && t.element && t.length != Type::unsized) {
        Value out;
        if (t.length > 0) {
            Value elem = zero_value(*t.element, at);
            if (failed()) {
                return {};
            }
            const uint64_t each = cells(elem);
            if (each > step_budget / t.length) {
                charge(step_budget + 1, at);
                return {};
            }
            if (!charge(each * t.length, at)) {
                return {};
            }
            out.parts.assign(static_cast<size_t>(t.length), elem);
        }
        return out;
    }
    if (t.form == Type::Optional) {
        return Value{0};
    }
    if (generics && generics->allow_uninit_raw && (t.pointer() || t.fn_pointer())) {
        return Value{0};
    }
    if (t.form == Type::Named) {
        if (t.integer() || t.floating() || t.name == "bool" || t.character()) {
            return Value{0};
        }
        if (t.string_view()) {
            Value out;
            out.text = "";
            return out;
        }
        if (generics && generics->program) {
            const Program& prog = *generics->program;
            if (prog.structures) {
                if (const auto it = prog.structures->find(t.name);
                    it != prog.structures->end() && !it->second->c_union) {
                    Value out;
                    out.parts.reserve(it->second->fields.size());
                    for (const auto& fld : it->second->fields) {
                        out.parts.push_back(zero_value(fld.type, at));
                        if (failed()) {
                            return {};
                        }
                    }
                    return out;
                }
            }
            if (prog.enumerations) {
                if (const auto it = prog.enumerations->find(t.name);
                    it != prog.enumerations->end()) {
                    const auto& variants = it->second->variants;
                    for (size_t vi = 0; vi < variants.size(); ++vi) {
                        if (variants[vi].inactive) {
                            continue;
                        }
                        Value out{static_cast<Wide>(vi)};
                        out.parts.reserve(variants[vi].fields.size());
                        for (const auto& fld : variants[vi].fields) {
                            out.parts.push_back(zero_value(fld.type, at));
                            if (failed()) {
                                return {};
                            }
                        }
                        return out;
                    }
                }
            }
        }
    }
    fail("uninit_value<" + display_type(t) + ">() cannot run in const fn evaluation", at);
    return {};
}

Wide Machine::checked(Wide v, const Type& t, const std::string& op, Span at) {
    if (v < low_of(t) || v > high_of(t)) {
        fail("'" + op + "' overflows " + t.name.str() + " in const fn evaluation", at);
        return 0;
    }
    return v;
}

Wide Machine::binary(const Expr& e) {
    const std::string& op = e.text;
    if (op == "&&" || op == "||") {
        const Wide a = value(*e.args[0]);
        if (failed()) {
            return 0;
        }
        if ((op == "&&") == (a == 0)) {
            return a != 0;
        }
        return value(*e.args[1]) != 0;
    }
    const Wide a = value(*e.args[0]);
    if (failed()) {
        return 0;
    }
    const Wide b = value(*e.args[1]);
    if (failed()) {
        return 0;
    }
    const Type& t = e.args[0]->type;
    if (floating(t)) {
        return float_binary(e, float_value(a), float_value(b));
    }
    if (op == "==") {
        return a == b;
    }
    if (op == "!=") {
        return a != b;
    }
    if (op == "<") {
        return a < b;
    }
    if (op == "<=") {
        return a <= b;
    }
    if (op == ">") {
        return a > b;
    }
    if (op == ">=") {
        return a >= b;
    }
    if (op == "+%" || op == "-%" || op == "*%") {
        return wrap(op == "+%" ? a + b : op == "-%" ? a - b : a * b, t);
    }
    if (op == "+") {
        return checked(a + b, t, op, e.span);
    }
    if (op == "-") {
        return checked(a - b, t, op, e.span);
    }
    if (op == "*") {
        // Operands fit 64 bits, so the 256-bit product is exact.
        return checked(a * b, t, op, e.span);
    }
    if (op == "/" || op == "%") {
        if (b == 0) {
            fail("division by zero in const fn evaluation", e.span);
            return 0;
        }
        return checked(op == "/" ? a / b : a % b, t, op, e.span);
    }
    if (op == "<<" || op == ">>") {
        if (b < 0 || b >= t.bits()) {
            fail("shift by " + std::to_string(static_cast<long long>(b)) +
                     " out of range for " + t.name.str(),
                 e.span);
            return 0;
        }
        return op == "<<" ? wrap(a << static_cast<int>(b), t) : a >> static_cast<int>(b);
    }
    if (op == "&") {
        return a & b;
    }
    if (op == "|") {
        return a | b;
    }
    if (op == "^") {
        return a ^ b;
    }
    fail("operator '" + op + "' is not supported in const fn evaluation", e.span);
    return 0;
}

Wide Machine::float_binary(const Expr& e, double a, double b) {
    const std::string& op = e.text;
    if (op == "==" || op == "!=" || op == "<" || op == "<=" || op == ">" || op == ">=") {
        return op == "=="   ? a == b
               : op == "!=" ? a != b
               : op == "<"  ? a < b
               : op == "<=" ? a <= b
               : op == ">"  ? a > b
                            : a >= b;
    }
    if (op == "+" || op == "-" || op == "*" || op == "/" || op == "%") {
        const double r = op == "+"   ? a + b
                         : op == "-" ? a - b
                         : op == "*" ? a * b
                         : op == "/" ? a / b
                                     : std::fmod(a, b);
        return encode(r, e.type);
    }
    fail("operator '" + op + "' is not supported on floats in const fn evaluation", e.span);
    return 0;
}

Wide Machine::value(const Expr& e) {
    return eval(e).bits;
}

// L-7 slice 4b: the local a place chain (`x`, `x.f`, `x[i].g`) names, or nullptr when `e`
// is no place rooted at a local. Index operands run (and are bounds-checked) here.
Value* Machine::place(const Expr& e) {
    if (e.kind == Expr::Name) {
        if (locals) {
            if (const auto found = locals->find(e.symbol); found != locals->end()) {
                return &found->second;
            }
        }
        return nullptr;
    }
    if ((e.kind == Expr::Member || e.kind == Expr::Index) && !e.args.empty() && e.args[0]) {
        Value* base = place(*e.args[0]);
        return base ? part(*base, e) : nullptr;
    }
    return nullptr;
}

// The field / element of aggregate `base` that Member / Index `e` selects.
Value* Machine::part(Value& base, const Expr& e) {
    const Wide at = e.kind == Expr::Member
                        ? Wide(e.field_indices.empty() ? -1 : Wide(e.field_indices[0]))
                        : value(*e.args[1]);
    if (failed()) {
        return nullptr;
    }
    if (at < 0 || at >= Wide(base.parts.size())) {
        if (e.kind == Expr::Index) {
            fail("index " + std::to_string(static_cast<long long>(at)) +
                     " out of bounds for length " + std::to_string(base.parts.size()) +
                     " in const fn evaluation",
                 e.span);
            return nullptr;
        }
        fail("this field has no value in const fn evaluation", e.span);
        return nullptr;
    }
    return &base.parts[static_cast<size_t>(at)];
}

Value Machine::aggregate(const Expr& e) {
    Value out;
    if (e.kind == Expr::ArrayRepeat) {
        const Value element = eval(*e.args[0]);
        if (failed()) {
            return {};
        }
        // Every scalar cell of the result counts against the budget before anything is
        // allocated: nested repeats multiply, so `[[[0u8; 1000]; 1000]; 1000]` fails here
        // instead of allocating 1e9 cells.
        const uint64_t each = cells(element);
        if (e.type.length != 0 && each > step_budget / e.type.length) {
            charge(step_budget + 1, e.span); // the product alone is over the budget
            return {};
        }
        if (!charge(each * e.type.length, e.span)) {
            return {};
        }
        out.parts.assign(static_cast<size_t>(e.type.length), element);
        return out;
    }
    out.parts.resize(e.args.size());
    for (size_t i = 0; i < e.args.size(); ++i) {
        const size_t at = e.kind == Expr::Initializer ? e.field_indices[i] : i;
        if (at >= out.parts.size()) {
            fail("a `c union` value cannot run in const fn evaluation", e.span);
            return {};
        }
        out.parts[at] = eval(*e.args[i]);
        if (failed()) {
            return {};
        }
    }
    return out;
}

Value Machine::eval(const Expr& e) {
    if (!tick(e.span)) {
        return {};
    }
    if (e.constant) {
        return *e.constant;
    }
    if (e.floating_constant) {
        return encode(*e.floating_constant, e.type);
    }
    switch (e.kind) {
    case Expr::Integer:
        if (e.literal == Expr::Literal::Text && e.type.string_view()) {
            if (!charge(std::max<uint64_t>(1, e.text.size()), e.span)) {
                return {};
            }
            Value v;
            v.text = e.text;
            return v;
        }
        break;
    case Expr::Boolean:
        return e.text == "true";
    case Expr::Null:
        return Value{0};
    case Expr::OptionalTest:
        if (e.args.size() == 1 && e.args[0]) {
            const bool present = eval(*e.args[0]).bits != 0;
            if (failed()) {
                return {};
            }
            return Value{Wide{(e.text == "!=" ? present : !present) ? 1 : 0}};
        }
        break;
    case Expr::Present:
        if (e.args.size() == 1 && e.args[0]) {
            Value v(1);
            v.parts.push_back(eval(*e.args[0]));
            if (failed()) {
                return {};
            }
            return v;
        }
        break;
    case Expr::PlaceValue:
        if (e.args.empty() && place_value) {
            return copied(*place_value, e.span);
        }
        if (e.args.size() == 1) {
            return eval(*e.args[0]);
        }
        break;
    case Expr::Name:
        if (const Value* local = place(e)) {
            return copied(*local, e.span);
        }
        break;
    case Expr::Move:
    case Expr::Temporary: // the checker's slot for an rvalue base (`f().xs[i]`)
        if (e.args.size() == 1 && e.args[0]) {
            return eval(*e.args[0]);
        }
        break;
    case Expr::Member:
    case Expr::Index:
        if (e.args.empty() || !e.args[0]) {
            break;
        }
        // A local's field / element reads in place; any other base (a call result, a
        // literal) is evaluated first.
        if (const Value* at = place(e)) {
            return copied(*at, e.span);
        } else {
            if (failed()) {
                return {};
            }
            Value base = eval(*e.args[0]);
            if (failed()) {
                return {};
            }
            Value* elem = part(base, e);
            return elem ? std::move(*elem) : Value{};
        }
    case Expr::Initializer:
    case Expr::ArrayLiteral:
    case Expr::ArrayRepeat:
        return aggregate(e);
    case Expr::Unary: {
        const Wide a = value(*e.args[0]);
        if (failed()) {
            return {};
        }
        if (e.text == "!") {
            return a == 0;
        }
        if (e.text == "-") {
            return floating(e.type) ? encode(-float_value(a), e.type)
                                    : checked(-a, e.type, "-", e.span);
        }
        if (e.text == "~") {
            return wrap(~a, e.type);
        }
        break;
    }
    case Expr::Binary:
        return binary(e);
    case Expr::Cast:
        if (scalar(e.type) && scalar(e.args[0]->type)) {
            const Wide a = value(*e.args[0]);
            if (failed()) {
                return {};
            }
            const bool from_float = floating(e.args[0]->type);
            if (floating(e.type)) {
                // Integer operands fit 64 bits (no wider integer type).
                const double as_float = from_float ? float_value(a)
                                        : a < 0 ? static_cast<double>(static_cast<int64_t>(a))
                                                : static_cast<double>(static_cast<uint64_t>(a));
                return encode(as_float, e.type);
            }
            if (from_float) {
                // Spec section 5: float -> integer `as` truncates toward zero, then traps
                // on NaN, infinities and out-of-range values.
                const double f = std::trunc(float_value(a));
                if (!std::isfinite(f) || f >= 0x1p64 || f < -0x1p63) {
                    fail("'as' of " + std::to_string(float_value(a)) + " overflows " +
                             e.type.name.str() + " in const fn evaluation",
                         e.span);
                    return {};
                }
                const Wide whole =
                    f < 0 ? Wide(static_cast<int64_t>(f)) : Wide(static_cast<uint64_t>(f));
                return checked(whole, e.type, "as", e.span);
            }
            // Spec section 5: integer `as` is a checked conversion (traps when out of range).
            return e.type.name == "bool" ? Wide(a != 0) : checked(a, e.type, "as", e.span);
        }
        break;
    case Expr::Call:
        if (is_std_meta_builtin(e, generics ? generics->program : nullptr)) {
            return meta_call(e);
        }
        if (const Function* f = resolve(e)) {
            std::vector<Value> args;
            args.reserve(e.args.size());
            for (const auto& arg : e.args) {
                args.push_back(eval(*arg));
                if (failed()) {
                    return {};
                }
            }
            std::vector<Type> type_args;
            if (!f->generics.empty()) {
                if (!generics || !e.instance_call) {
                    fail("a generic const fn call cannot run here at compile time", e.span);
                    return {};
                }
                for (const Type& t : e.instance_call->args) {
                    type_args.push_back(concrete(t));
                }
            }
            return invoke(*f, std::move(args), e.span, std::move(type_args));
        }
        break;
    case Expr::PointerMethod:
        // L-7 slice 6: a layout query over a type parameter, answered per instance.
        if (e.layout_query && generics && (e.text == "size_of" || e.text == "align_of")) {
            if (const auto laid = generics->layout(e.text, concrete(e.cast_type))) {
                return *laid;
            }
        }
        if (e.text == "uninit_value") {
            const Type target = generics ? concrete(e.cast_type) : e.cast_type.get();
            return zero_value(target, e.span);
        }
        if (e.text == "type_id") {
            const Type target = generics ? concrete(e.cast_type) : e.cast_type.get();
            if (target.form == Type::Parameter) {
                fail("type_id over an unresolved type parameter cannot run at compile time",
                     e.span);
                return {};
            }
            const auto [hi, lo] = ReflectTypeId(target);
            Value out;
            out.parts.emplace_back(Wide(hi));
            out.parts.emplace_back(Wide(lo));
            return out;
        }
        if (e.text == "meta_has_hidden") {
            if (!generics || !generics->program) {
                fail("meta::has_hidden cannot run here at compile time", e.span);
                return {};
            }
            return meta_has_hidden(*generics->program, concrete(e.cast_type),
                                   generics->site_module)
                       ? Wide{1}
                       : Wide{0};
        }
        if (e.text == "meta_fn_annotation" || e.text == "meta_fn_has_annotation") {
            if (!generics || !generics->program) {
                fail("meta::annotation cannot run here at compile time", e.span);
                return {};
            }
            const Type ann = concrete(e.cast_type);
            const std::vector<UserAnnotation>* list = nullptr;
            for (const auto& unit : generics->program->units) {
                for (const auto& fn_item : unit->module.functions) {
                    if (fn_item.link_name == e.link_name) {
                        list = &fn_item.user_annotations;
                        break;
                    }
                }
                if (list) {
                    break;
                }
            }
            return annotation_lookup(list, ann, e.text == "meta_fn_has_annotation");
        }
        if (e.text == "distinct_repr" && e.args.size() == 1 && e.args[0]) {
            Value v = eval(*e.args[0]);
            if (failed()) {
                return {};
            }
            const Type from = generics ? concrete(e.args[0]->type) : e.args[0]->type;
            if (generics && generics->program && generics->program->enumerations &&
                from.form == Type::Named) {
                if (const auto en = generics->program->enumerations->find(from.name);
                    en != generics->program->enumerations->end() &&
                    en->second->has_backing_int()) {
                    const auto idx = static_cast<size_t>(v.bits);
                    if (idx < en->second->variants.size()) {
                        return Value{en->second->variants[idx].discriminant_value};
                    }
                }
            }
            return v;
        }
        if (e.text == "enum_from_raw" && e.args.size() == 1 && e.args[0]) {
            const Wide raw = value(*e.args[0]);
            if (failed()) {
                return {};
            }
            if (!generics || !generics->program || !generics->program->enumerations) {
                fail("enum from_raw cannot run here at compile time", e.span);
                return {};
            }
            const Type target = generics ? concrete(e.cast_type) : e.cast_type.get();
            const auto en = generics->program->enumerations->find(target.name);
            if (en == generics->program->enumerations->end()) {
                fail("enum from_raw target was not resolved at compile time", e.span);
                return {};
            }
            for (size_t i = 0; i < en->second->variants.size(); ++i) {
                const auto& var = en->second->variants[i];
                if (!var.inactive && var.has_discriminant && var.discriminant_value == raw) {
                    Value out(1);
                    out.parts.emplace_back(Wide{i});
                    return out;
                }
            }
            return Value{0};
        }
        break;
    case Expr::Variant: {
        // RF2.d.6 (D1098): an enum value = its tag in `bits`, payload fields in `parts`
        // (declared field order).
        if (e.symbol < 0) {
            break;
        }
        Value v(Wide{e.symbol});
        v.parts.resize(e.args.size());
        for (size_t i = 0; i < e.args.size() && i < e.field_indices.size(); ++i) {
            if (e.field_indices[i] >= v.parts.size()) {
                fail("invalid enum variant field index in const fn evaluation", e.span);
                return {};
            }
            v.parts[e.field_indices[i]] = eval(*e.args[i]);
            if (failed()) {
                return {};
            }
        }
        return v;
    }
    case Expr::Match:
        if (const MatchArm* arm = select(e); arm && arm->expr) {
            if (arm->body) { // D1107: an `if` arm's straight-line statements first
                for (const auto& st : arm->body->statements) {
                    const Flow flow = statement(*st);
                    if (failed()) {
                        return {};
                    }
                    if (flow != Flow::Normal) {
                        fail("this `if` arm leaves in const fn evaluation", st->span);
                        return {};
                    }
                }
            }
            return eval(*arm->expr);
        }
        if (!failed()) {
            fail("this match arm has no value in const fn evaluation", e.span);
        }
        return {};
    default:
        break;
    }
    fail("this expression is not a compile-time value", e.span);
    return {};
}

// RF2.d.6 (D1098): the arm a match over an enum / integer value takes, its bindings set
// (payload fields copied into locals) and its guard true.
const MatchArm* Machine::select(const Expr& e) {
    if (e.args.empty() || !e.args[0]) {
        fail("this match cannot run in const fn evaluation", e.span);
        return nullptr;
    }
    const Value scrutinee = eval(*e.args[0]);
    if (failed()) {
        return nullptr;
    }
    for (const auto& owned : e.arms) {
        const MatchArm& arm = *owned;
        bool hit = arm.wildcard;
        if (!hit && !arm.values.empty()) {
            for (const auto& pattern : arm.values) {
                hit = hit || (pattern.low && pattern.low->constant &&
                              scrutinee.bits >= Wide(*pattern.low->constant) &&
                              scrutinee.bits <= pattern.last());
            }
        } else if (!hit) {
            hit = scrutinee.bits == static_cast<Wide>(arm.variant_index);
            for (size_t i = 0; hit && i < arm.symbols.size(); ++i) {
                if (arm.symbols[i] < 0 || i >= arm.field_indices.size() ||
                    arm.field_indices[i] >= scrutinee.parts.size()) {
                    continue;
                }
                Value field_val = copied(scrutinee.parts[arm.field_indices[i]], arm.span);
                if (failed()) {
                    return nullptr;
                }
                (*locals)[arm.symbols[i]] = std::move(field_val);
            }
        }
        if (hit && (!arm.guard || value(*arm.guard) != 0)) {
            if (failed()) {
                return nullptr;
            }
            return &arm;
        }
        if (failed()) {
            return nullptr;
        }
    }
    fail("no match arm takes this value in const fn evaluation", e.span);
    return nullptr;
}

Value Machine::invoke(const Function& f, std::vector<Value> args, Span at,
                      std::vector<Type> type_args) {
    if (++depth > depth_budget) {
        --depth;
        fail("const fn evaluation nested deeper than " + std::to_string(depth_budget) +
                 " calls (endless recursion?)",
             at);
        return {};
    }
    const Function* saved_instance =
        std::exchange(instance_of, f.generics.empty() ? nullptr : &f);
    std::vector<Type> saved_args = std::exchange(instance_args, std::move(type_args));
    std::unordered_map<int, Value> frame;
    for (size_t i = 0; i < f.parameters.size() && i < args.size(); ++i) {
        frame[f.parameters[i].symbol] = std::move(args[i]);
    }
    auto* saved = std::exchange(locals, &frame);
    const Flow flow = f.body ? statement(*f.body) : Flow::Normal;
    locals = saved;
    instance_of = saved_instance;
    instance_args = std::move(saved_args);
    --depth;
    if (failed()) {
        return {};
    }
    if (flow != Flow::Return) {
        fail("const fn '" + f.name + "' ended without returning a value", f.span);
        return {};
    }
    return std::move(returned);
}

Flow Machine::statements(const std::vector<S>& list) {
    for (const auto& st : list) {
        const Flow flow = statement(*st);
        if (failed() || flow != Flow::Normal) {
            return flow;
        }
    }
    return Flow::Normal;
}

Flow Machine::statement(const Stmt& st) {
    if (!tick(st.span)) {
        return Flow::Normal;
    }
    switch (st.kind) {
    case Stmt::Block:
        return statements(st.statements);
    case Stmt::Binding: {
        Value bound = st.expr ? eval(*st.expr) : Value{};
        if (failed()) {
            return Flow::Normal;
        }
        (*locals)[st.symbol] = std::move(bound);
        return Flow::Normal;
    }
    case Stmt::Expression:
        if (st.expr) {
            value(*st.expr);
        }
        return Flow::Normal;
    case Stmt::Assign: {
        // A local or a field / element chain of one (slice 4b). The target is found
        // first; the value cannot move it (calls run in their own frames).
        Value* target = place(*st.place);
        if (failed()) {
            return Flow::Normal;
        }
        if (!target) {
            fail("assignment target is not a local in const fn evaluation", st.place->span);
            return Flow::Normal;
        }
        // `x op= v` checked into `x = PlaceValue op v` (the empty PlaceValue = x's value).
        const Value* saved = std::exchange(place_value, target);
        Value v = eval(*st.expr);
        place_value = saved;
        if (failed()) {
            return Flow::Normal;
        }
        *target = std::move(v);
        return Flow::Normal;
    }
    case Stmt::If: {
        const Wide cond = value(*st.condition);
        if (failed()) {
            return Flow::Normal;
        }
        if (cond != 0) {
            return st.body ? statement(*st.body) : Flow::Normal;
        }
        return st.otherwise ? statement(*st.otherwise) : Flow::Normal;
    }
    case Stmt::IfLet: {
        Value opt = eval(*st.condition);
        if (failed()) {
            return Flow::Normal;
        }
        if (opt.bits != 0 && !opt.parts.empty()) {
            Value inner = copied(opt.parts[0], st.span);
            if (failed()) {
                return Flow::Normal;
            }
            (*locals)[st.symbol] = std::move(inner);
            return st.body ? statement(*st.body) : Flow::Normal;
        }
        return st.otherwise ? statement(*st.otherwise) : Flow::Normal;
    }
    case Stmt::ConstFor:
        return const_for_statement(st);
    case Stmt::While:
        while (true) {
            const Wide cond = value(*st.condition);
            if (failed() || cond == 0) {
                break;
            }
            const Flow flow = st.body ? statement(*st.body) : Flow::Normal;
            if (failed()) {
                break;
            }
            if (flow == Flow::Break) {
                break;
            }
            if (flow == Flow::Return) {
                return flow;
            }
        }
        return Flow::Normal;
    case Stmt::Break:
        return Flow::Break;
    case Stmt::Continue:
        return Flow::Continue;
    case Stmt::Return: {
        Value val = st.expr ? eval(*st.expr) : Value{};
        if (failed()) {
            return Flow::Normal;
        }
        returned = std::move(val);
        return Flow::Return;
    }
    case Stmt::Match:
        if (st.expr && st.expr->kind == Expr::Match) {
            const MatchArm* arm = select(*st.expr);
            if (failed() || !arm) {
                return Flow::Normal;
            }
            if (arm->body) {
                return statement(*arm->body);
            }
            if (arm->expr) {
                eval(*arm->expr);
            }
            return Flow::Normal;
        }
        break;
    default:
        break;
    }
    fail("this statement cannot run in const fn evaluation", st.span);
    return Flow::Normal;
}

} // namespace Agni::const_eval::internal
