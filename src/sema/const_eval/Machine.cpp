#include "sema/const_eval/Internal.hpp"

#include "model/TypeIdentity.hpp"
#include "sema/Reflection.hpp"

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
    if (t.m_Form == Type::Form::Parameter) {
        for (auto it = meta_scopes.rbegin(); it != meta_scopes.rend(); ++it) {
            if (!it->param_name.empty() && it->param_name == t.m_Name) {
                return it->field_type;
            }
        }
        return t;
    }
    if (t.m_Form == Type::Form::Array && t.m_Element) {
        return Type::Array(substitute_meta(*t.m_Element), t.m_Length, t.m_LengthText);
    }
    if ((t.m_Form == Type::Form::Optional || t.m_Form == Type::Form::SharedReference ||
         t.m_Form == Type::Form::MutableReference || t.m_Form == Type::Form::Pointer ||
         t.m_Form == Type::Form::ConstPointer || t.m_Form == Type::Form::Owner) &&
        t.m_Element) {
        return Type::Compose(t.m_Form, substitute_meta(*t.m_Element));
    }
    if (t.m_Form == Type::Form::Result && t.m_Element && t.m_Error) {
        return Type::Result(substitute_meta(*t.m_Element), substitute_meta(*t.m_Error));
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
    if (t.m_Form == Type::Form::Array && t.m_Element && t.m_Length != Type::k_Unsized) {
        Value out;
        if (t.m_Length > 0) {
            Value elem = zero_value(*t.m_Element, at);
            if (failed()) {
                return {};
            }
            const uint64_t each = cells(elem);
            if (each > step_budget / t.m_Length) {
                charge(step_budget + 1, at);
                return {};
            }
            if (!charge(each * t.m_Length, at)) {
                return {};
            }
            out.parts.assign(static_cast<size_t>(t.m_Length), elem);
        }
        return out;
    }
    if (t.m_Form == Type::Form::Optional) {
        return Value{0};
    }
    if (generics && generics->allow_uninit_raw && (t.Pointer() || t.FnPointer())) {
        return Value{0};
    }
    if (t.m_Form == Type::Form::Named) {
        if (t.Integer() || t.Floating() || t.m_Name == "bool" || t.Character()) {
            return Value{0};
        }
        if (t.StringView()) {
            Value out;
            out.text = "";
            return out;
        }
        if (generics && generics->program) {
            const Program& prog = *generics->program;
            if (prog.m_Structures) {
                if (const auto it = prog.m_Structures->find(t.m_Name);
                    it != prog.m_Structures->end() && !it->second->m_CUnion) {
                    Value out;
                    out.parts.reserve(it->second->m_Fields.size());
                    for (const auto& fld : it->second->m_Fields) {
                        out.parts.push_back(zero_value(fld.m_Type, at));
                        if (failed()) {
                            return {};
                        }
                    }
                    return out;
                }
            }
            if (prog.m_Enumerations) {
                if (const auto it = prog.m_Enumerations->find(t.m_Name);
                    it != prog.m_Enumerations->end()) {
                    const auto& variants = it->second->m_Variants;
                    for (size_t vi = 0; vi < variants.size(); ++vi) {
                        if (variants[vi].m_Inactive) {
                            continue;
                        }
                        Value out{static_cast<Wide>(vi)};
                        out.parts.reserve(variants[vi].m_Fields.size());
                        for (const auto& fld : variants[vi].m_Fields) {
                            out.parts.push_back(zero_value(fld.m_Type, at));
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
    fail("uninit_value<" + DisplayType(t) + ">() cannot run in const fn evaluation", at);
    return {};
}

Wide Machine::checked(Wide v, const Type& t, const std::string& op, Span at) {
    if (v < low_of(t) || v > high_of(t)) {
        fail("'" + op + "' overflows " + t.m_Name.Str() + " in const fn evaluation", at);
        return 0;
    }
    return v;
}

Wide Machine::binary(const Expr& e) {
    const std::string& op = e.m_Text;
    if (op == "&&" || op == "||") {
        const Wide a = value(*e.m_Args[0]);
        if (failed()) {
            return 0;
        }
        if ((op == "&&") == (a == 0)) {
            return a != 0;
        }
        return value(*e.m_Args[1]) != 0;
    }
    const Wide a = value(*e.m_Args[0]);
    if (failed()) {
        return 0;
    }
    const Wide b = value(*e.m_Args[1]);
    if (failed()) {
        return 0;
    }
    const Type& t = e.m_Args[0]->m_Type;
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
        return checked(a + b, t, op, e.m_Span);
    }
    if (op == "-") {
        return checked(a - b, t, op, e.m_Span);
    }
    if (op == "*") {
        // Operands fit 64 bits, so the 256-bit product is exact.
        return checked(a * b, t, op, e.m_Span);
    }
    if (op == "/" || op == "%") {
        if (b == 0) {
            fail("division by zero in const fn evaluation", e.m_Span);
            return 0;
        }
        return checked(op == "/" ? a / b : a % b, t, op, e.m_Span);
    }
    if (op == "<<" || op == ">>") {
        if (b < 0 || b >= t.Bits()) {
            fail("shift by " + std::to_string(static_cast<long long>(b)) +
                     " out of range for " + t.m_Name.Str(),
                 e.m_Span);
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
    fail("operator '" + op + "' is not supported in const fn evaluation", e.m_Span);
    return 0;
}

Wide Machine::float_binary(const Expr& e, double a, double b) {
    const std::string& op = e.m_Text;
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
        return encode(r, e.m_Type);
    }
    fail("operator '" + op + "' is not supported on floats in const fn evaluation", e.m_Span);
    return 0;
}

Wide Machine::value(const Expr& e) {
    return eval(e).bits;
}

// L-7 slice 4b: the local a place chain (`x`, `x.f`, `x[i].g`) names, or nullptr when `e`
// is no place rooted at a local. Index operands run (and are bounds-checked) here.
Value* Machine::place(const Expr& e) {
    if (e.m_Kind == Expr::Kind::Name) {
        if (locals) {
            if (const auto found = locals->find(e.m_Symbol); found != locals->end()) {
                return &found->second;
            }
        }
        return nullptr;
    }
    if ((e.m_Kind == Expr::Kind::Member || e.m_Kind == Expr::Kind::Index) && !e.m_Args.empty() && e.m_Args[0]) {
        Value* base = place(*e.m_Args[0]);
        return base ? part(*base, e) : nullptr;
    }
    return nullptr;
}

// The field / element of aggregate `base` that Member / Index `e` selects.
Value* Machine::part(Value& base, const Expr& e) {
    const Wide at = e.m_Kind == Expr::Kind::Member
                        ? Wide(e.m_FieldIndices.empty() ? -1 : Wide(e.m_FieldIndices[0]))
                        : value(*e.m_Args[1]);
    if (failed()) {
        return nullptr;
    }
    if (at < 0 || at >= Wide(base.parts.size())) {
        if (e.m_Kind == Expr::Kind::Index) {
            fail("index " + std::to_string(static_cast<long long>(at)) +
                     " out of bounds for length " + std::to_string(base.parts.size()) +
                     " in const fn evaluation",
                 e.m_Span);
            return nullptr;
        }
        fail("this field has no value in const fn evaluation", e.m_Span);
        return nullptr;
    }
    return &base.parts[static_cast<size_t>(at)];
}

Value Machine::aggregate(const Expr& e) {
    Value out;
    if (e.m_Kind == Expr::Kind::ArrayRepeat) {
        const Value element = eval(*e.m_Args[0]);
        if (failed()) {
            return {};
        }
        // Every scalar cell of the result counts against the budget before anything is
        // allocated: nested repeats multiply, so `[[[0u8; 1000]; 1000]; 1000]` fails here
        // instead of allocating 1e9 cells.
        const uint64_t each = cells(element);
        if (e.m_Type.m_Length != 0 && each > step_budget / e.m_Type.m_Length) {
            charge(step_budget + 1, e.m_Span); // the product alone is over the budget
            return {};
        }
        if (!charge(each * e.m_Type.m_Length, e.m_Span)) {
            return {};
        }
        out.parts.assign(static_cast<size_t>(e.m_Type.m_Length), element);
        return out;
    }
    out.parts.resize(e.m_Args.size());
    for (size_t i = 0; i < e.m_Args.size(); ++i) {
        const size_t at = e.m_Kind == Expr::Kind::Initializer ? e.m_FieldIndices[i] : i;
        if (at >= out.parts.size()) {
            fail("a `c union` value cannot run in const fn evaluation", e.m_Span);
            return {};
        }
        out.parts[at] = eval(*e.m_Args[i]);
        if (failed()) {
            return {};
        }
    }
    return out;
}

Value Machine::eval(const Expr& e) {
    if (!tick(e.m_Span)) {
        return {};
    }
    if (e.m_Constant) {
        return *e.m_Constant;
    }
    if (e.m_FloatingConstant) {
        return encode(*e.m_FloatingConstant, e.m_Type);
    }
    switch (e.m_Kind) {
    case Expr::Kind::Integer:
        if (e.m_Literal == Expr::Literal::Text && e.m_Type.StringView()) {
            if (!charge(std::max<uint64_t>(1, e.m_Text.size()), e.m_Span)) {
                return {};
            }
            Value v;
            v.text = e.m_Text;
            return v;
        }
        break;
    case Expr::Kind::Boolean:
        return e.m_Text == "true";
    case Expr::Kind::Null:
        return Value{0};
    case Expr::Kind::OptionalTest:
        if (e.m_Args.size() == 1 && e.m_Args[0]) {
            const bool present = eval(*e.m_Args[0]).bits != 0;
            if (failed()) {
                return {};
            }
            return Value{Wide{(e.m_Text == "!=" ? present : !present) ? 1 : 0}};
        }
        break;
    case Expr::Kind::Present:
        if (e.m_Args.size() == 1 && e.m_Args[0]) {
            Value v(1);
            v.parts.push_back(eval(*e.m_Args[0]));
            if (failed()) {
                return {};
            }
            return v;
        }
        break;
    case Expr::Kind::PlaceValue:
        if (e.m_Args.empty() && place_value) {
            return copied(*place_value, e.m_Span);
        }
        if (e.m_Args.size() == 1) {
            return eval(*e.m_Args[0]);
        }
        break;
    case Expr::Kind::Name:
        if (const Value* local = place(e)) {
            return copied(*local, e.m_Span);
        }
        break;
    case Expr::Kind::Move:
    case Expr::Kind::Temporary: // the checker's slot for an rvalue base (`f().xs[i]`)
        if (e.m_Args.size() == 1 && e.m_Args[0]) {
            return eval(*e.m_Args[0]);
        }
        break;
    case Expr::Kind::Member:
    case Expr::Kind::Index:
        if (e.m_Args.empty() || !e.m_Args[0]) {
            break;
        }
        // A local's field / element reads in place; any other base (a call result, a
        // literal) is evaluated first.
        if (const Value* at = place(e)) {
            return copied(*at, e.m_Span);
        } else {
            if (failed()) {
                return {};
            }
            Value base = eval(*e.m_Args[0]);
            if (failed()) {
                return {};
            }
            Value* elem = part(base, e);
            return elem ? std::move(*elem) : Value{};
        }
    case Expr::Kind::Initializer:
    case Expr::Kind::ArrayLiteral:
    case Expr::Kind::ArrayRepeat:
        return aggregate(e);
    case Expr::Kind::Unary: {
        const Wide a = value(*e.m_Args[0]);
        if (failed()) {
            return {};
        }
        if (e.m_Text == "!") {
            return a == 0;
        }
        if (e.m_Text == "-") {
            return floating(e.m_Type) ? encode(-float_value(a), e.m_Type)
                                    : checked(-a, e.m_Type, "-", e.m_Span);
        }
        if (e.m_Text == "~") {
            return wrap(~a, e.m_Type);
        }
        break;
    }
    case Expr::Kind::Binary:
        return binary(e);
    case Expr::Kind::Cast:
        if (scalar(e.m_Type) && scalar(e.m_Args[0]->m_Type)) {
            const Wide a = value(*e.m_Args[0]);
            if (failed()) {
                return {};
            }
            const bool from_float = floating(e.m_Args[0]->m_Type);
            if (floating(e.m_Type)) {
                // Integer operands fit 64 bits (no wider integer type).
                const double as_float = from_float ? float_value(a)
                                        : a < 0 ? static_cast<double>(static_cast<int64_t>(a))
                                                : static_cast<double>(static_cast<uint64_t>(a));
                return encode(as_float, e.m_Type);
            }
            if (from_float) {
                // Spec section 5: float -> integer `as` truncates toward zero, then traps
                // on NaN, infinities and out-of-range values.
                const double f = std::trunc(float_value(a));
                if (!std::isfinite(f) || f >= 0x1p64 || f < -0x1p63) {
                    fail("'as' of " + std::to_string(float_value(a)) + " overflows " +
                             e.m_Type.m_Name.Str() + " in const fn evaluation",
                         e.m_Span);
                    return {};
                }
                const Wide whole =
                    f < 0 ? Wide(static_cast<int64_t>(f)) : Wide(static_cast<uint64_t>(f));
                return checked(whole, e.m_Type, "as", e.m_Span);
            }
            // Spec section 5: integer `as` is a checked conversion (traps when out of range).
            return e.m_Type.m_Name == "bool" ? Wide(a != 0) : checked(a, e.m_Type, "as", e.m_Span);
        }
        break;
    case Expr::Kind::Call:
        if (is_std_meta_builtin(e, generics ? generics->program : nullptr)) {
            return meta_call(e);
        }
        if (const Function* f = resolve(e)) {
            std::vector<Value> args;
            args.reserve(e.m_Args.size());
            for (const auto& arg : e.m_Args) {
                args.push_back(eval(*arg));
                if (failed()) {
                    return {};
                }
            }
            std::vector<Type> type_args;
            if (!f->m_Generics.empty()) {
                if (!generics || !e.m_InstanceCall) {
                    fail("a generic const fn call cannot run here at compile time", e.m_Span);
                    return {};
                }
                for (const Type& t : e.m_InstanceCall->m_Args) {
                    type_args.push_back(concrete(t));
                }
            }
            return invoke(*f, std::move(args), e.m_Span, std::move(type_args));
        }
        break;
    case Expr::Kind::PointerMethod:
        // L-7 slice 6: a layout query over a type parameter, answered per instance.
        if (e.m_LayoutQuery && generics && (e.m_Text == "size_of" || e.m_Text == "align_of")) {
            if (const auto laid = generics->layout(e.m_Text, concrete(e.m_CastType))) {
                return *laid;
            }
        }
        if (e.m_Text == "uninit_value") {
            const Type target = generics ? concrete(e.m_CastType) : e.m_CastType.Get();
            return zero_value(target, e.m_Span);
        }
        if (e.m_Text == "type_id") {
            const Type target = generics ? concrete(e.m_CastType) : e.m_CastType.Get();
            if (target.m_Form == Type::Form::Parameter) {
                fail("type_id over an unresolved type parameter cannot run at compile time",
                     e.m_Span);
                return {};
            }
            const auto [hi, lo] = ReflectTypeId(target);
            Value out;
            out.parts.emplace_back(Wide(hi));
            out.parts.emplace_back(Wide(lo));
            return out;
        }
        if (e.m_Text == "meta_has_hidden") {
            if (!generics || !generics->program) {
                fail("meta::has_hidden cannot run here at compile time", e.m_Span);
                return {};
            }
            return meta_has_hidden(*generics->program, concrete(e.m_CastType),
                                   generics->site_module)
                       ? Wide{1}
                       : Wide{0};
        }
        if (e.m_Text == "meta_fn_annotation" || e.m_Text == "meta_fn_has_annotation") {
            if (!generics || !generics->program) {
                fail("meta::annotation cannot run here at compile time", e.m_Span);
                return {};
            }
            const Type ann = concrete(e.m_CastType);
            const std::vector<UserAnnotation>* list = nullptr;
            for (const auto& unit : generics->program->m_Units) {
                for (const auto& fn_item : unit->m_Module.m_Functions) {
                    if (fn_item.m_LinkName == e.m_LinkName) {
                        list = &fn_item.m_UserAnnotations;
                        break;
                    }
                }
                if (list) {
                    break;
                }
            }
            return annotation_lookup(list, ann, e.m_Text == "meta_fn_has_annotation");
        }
        if (e.m_Text == "distinct_repr" && e.m_Args.size() == 1 && e.m_Args[0]) {
            Value v = eval(*e.m_Args[0]);
            if (failed()) {
                return {};
            }
            const Type from = generics ? concrete(e.m_Args[0]->m_Type) : e.m_Args[0]->m_Type;
            if (generics && generics->program && generics->program->m_Enumerations &&
                from.m_Form == Type::Form::Named) {
                if (const auto en = generics->program->m_Enumerations->find(from.m_Name);
                    en != generics->program->m_Enumerations->end() &&
                    en->second->HasBackingInt()) {
                    const auto idx = static_cast<size_t>(v.bits);
                    if (idx < en->second->m_Variants.size()) {
                        return Value{en->second->m_Variants[idx].m_DiscriminantValue};
                    }
                }
            }
            return v;
        }
        if (e.m_Text == "enum_from_raw" && e.m_Args.size() == 1 && e.m_Args[0]) {
            const Wide raw = value(*e.m_Args[0]);
            if (failed()) {
                return {};
            }
            if (!generics || !generics->program || !generics->program->m_Enumerations) {
                fail("enum from_raw cannot run here at compile time", e.m_Span);
                return {};
            }
            const Type target = generics ? concrete(e.m_CastType) : e.m_CastType.Get();
            const auto en = generics->program->m_Enumerations->find(target.m_Name);
            if (en == generics->program->m_Enumerations->end()) {
                fail("enum from_raw target was not resolved at compile time", e.m_Span);
                return {};
            }
            for (size_t i = 0; i < en->second->m_Variants.size(); ++i) {
                const auto& var = en->second->m_Variants[i];
                if (!var.m_Inactive && var.m_HasDiscriminant && var.m_DiscriminantValue == raw) {
                    Value out(1);
                    out.parts.emplace_back(Wide{i});
                    return out;
                }
            }
            return Value{0};
        }
        break;
    case Expr::Kind::Variant: {
        // RF2.d.6 (D1098): an enum value = its tag in `bits`, payload fields in `parts`
        // (declared field order).
        if (e.m_Symbol < 0) {
            break;
        }
        Value v(Wide{e.m_Symbol});
        v.parts.resize(e.m_Args.size());
        for (size_t i = 0; i < e.m_Args.size() && i < e.m_FieldIndices.size(); ++i) {
            if (e.m_FieldIndices[i] >= v.parts.size()) {
                fail("invalid enum variant field index in const fn evaluation", e.m_Span);
                return {};
            }
            v.parts[e.m_FieldIndices[i]] = eval(*e.m_Args[i]);
            if (failed()) {
                return {};
            }
        }
        return v;
    }
    case Expr::Kind::Match:
        if (const MatchArm* arm = select(e); arm && arm->m_Expr) {
            if (arm->m_Body) { // D1107: an `if` arm's straight-line statements first
                for (const auto& st : arm->m_Body->m_Statements) {
                    const Flow flow = statement(*st);
                    if (failed()) {
                        return {};
                    }
                    if (flow != Flow::Normal) {
                        fail("this `if` arm leaves in const fn evaluation", st->m_Span);
                        return {};
                    }
                }
            }
            return eval(*arm->m_Expr);
        }
        if (!failed()) {
            fail("this match arm has no value in const fn evaluation", e.m_Span);
        }
        return {};
    default:
        break;
    }
    fail("this expression is not a compile-time value", e.m_Span);
    return {};
}

// RF2.d.6 (D1098): the arm a match over an enum / integer value takes, its bindings set
// (payload fields copied into locals) and its guard true.
const MatchArm* Machine::select(const Expr& e) {
    if (e.m_Args.empty() || !e.m_Args[0]) {
        fail("this match cannot run in const fn evaluation", e.m_Span);
        return nullptr;
    }
    const Value scrutinee = eval(*e.m_Args[0]);
    if (failed()) {
        return nullptr;
    }
    for (const auto& owned : e.m_Arms) {
        const MatchArm& arm = *owned;
        bool hit = arm.m_Wildcard;
        if (!hit && !arm.m_Values.empty()) {
            for (const auto& pattern : arm.m_Values) {
                hit = hit || (pattern.m_Low && pattern.m_Low->m_Constant &&
                              scrutinee.bits >= Wide(*pattern.m_Low->m_Constant) &&
                              scrutinee.bits <= pattern.Last());
            }
        } else if (!hit) {
            hit = scrutinee.bits == static_cast<Wide>(arm.m_VariantIndex);
            for (size_t i = 0; hit && i < arm.m_Symbols.size(); ++i) {
                if (arm.m_Symbols[i] < 0 || i >= arm.m_FieldIndices.size() ||
                    arm.m_FieldIndices[i] >= scrutinee.parts.size()) {
                    continue;
                }
                Value field_val = copied(scrutinee.parts[arm.m_FieldIndices[i]], arm.m_Span);
                if (failed()) {
                    return nullptr;
                }
                (*locals)[arm.m_Symbols[i]] = std::move(field_val);
            }
        }
        if (hit && (!arm.m_Guard || value(*arm.m_Guard) != 0)) {
            if (failed()) {
                return nullptr;
            }
            return &arm;
        }
        if (failed()) {
            return nullptr;
        }
    }
    fail("no match arm takes this value in const fn evaluation", e.m_Span);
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
        std::exchange(instance_of, f.m_Generics.empty() ? nullptr : &f);
    std::vector<Type> saved_args = std::exchange(instance_args, std::move(type_args));
    std::unordered_map<int, Value> frame;
    for (size_t i = 0; i < f.m_Parameters.size() && i < args.size(); ++i) {
        frame[f.m_Parameters[i].m_Symbol] = std::move(args[i]);
    }
    auto* saved = std::exchange(locals, &frame);
    const Flow flow = f.m_Body ? statement(*f.m_Body) : Flow::Normal;
    locals = saved;
    instance_of = saved_instance;
    instance_args = std::move(saved_args);
    --depth;
    if (failed()) {
        return {};
    }
    if (flow != Flow::Return) {
        fail("const fn '" + f.m_Name + "' ended without returning a value", f.m_Span);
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
    if (!tick(st.m_Span)) {
        return Flow::Normal;
    }
    switch (st.m_Kind) {
    case Stmt::Kind::Block:
        return statements(st.m_Statements);
    case Stmt::Kind::Binding: {
        Value bound = st.m_Expr ? eval(*st.m_Expr) : Value{};
        if (failed()) {
            return Flow::Normal;
        }
        (*locals)[st.m_Symbol] = std::move(bound);
        return Flow::Normal;
    }
    case Stmt::Kind::Expression:
        if (st.m_Expr) {
            value(*st.m_Expr);
        }
        return Flow::Normal;
    case Stmt::Kind::Assign: {
        // A local or a field / element chain of one (slice 4b). The target is found
        // first; the value cannot move it (calls run in their own frames).
        Value* target = place(*st.m_Place);
        if (failed()) {
            return Flow::Normal;
        }
        if (!target) {
            fail("assignment target is not a local in const fn evaluation", st.m_Place->m_Span);
            return Flow::Normal;
        }
        // `x op= v` checked into `x = PlaceValue op v` (the empty PlaceValue = x's value).
        const Value* saved = std::exchange(place_value, target);
        Value v = eval(*st.m_Expr);
        place_value = saved;
        if (failed()) {
            return Flow::Normal;
        }
        *target = std::move(v);
        return Flow::Normal;
    }
    case Stmt::Kind::If: {
        const Wide cond = value(*st.m_Condition);
        if (failed()) {
            return Flow::Normal;
        }
        if (cond != 0) {
            return st.m_Body ? statement(*st.m_Body) : Flow::Normal;
        }
        return st.m_Otherwise ? statement(*st.m_Otherwise) : Flow::Normal;
    }
    case Stmt::Kind::IfLet: {
        Value opt = eval(*st.m_Condition);
        if (failed()) {
            return Flow::Normal;
        }
        if (opt.bits != 0 && !opt.parts.empty()) {
            Value inner = copied(opt.parts[0], st.m_Span);
            if (failed()) {
                return Flow::Normal;
            }
            (*locals)[st.m_Symbol] = std::move(inner);
            return st.m_Body ? statement(*st.m_Body) : Flow::Normal;
        }
        return st.m_Otherwise ? statement(*st.m_Otherwise) : Flow::Normal;
    }
    case Stmt::Kind::ConstFor:
        return const_for_statement(st);
    case Stmt::Kind::While:
        while (true) {
            const Wide cond = value(*st.m_Condition);
            if (failed() || cond == 0) {
                break;
            }
            const Flow flow = st.m_Body ? statement(*st.m_Body) : Flow::Normal;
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
    case Stmt::Kind::Break:
        return Flow::Break;
    case Stmt::Kind::Continue:
        return Flow::Continue;
    case Stmt::Kind::Return: {
        Value val = st.m_Expr ? eval(*st.m_Expr) : Value{};
        if (failed()) {
            return Flow::Normal;
        }
        returned = std::move(val);
        return Flow::Return;
    }
    case Stmt::Kind::Match:
        if (st.m_Expr && st.m_Expr->m_Kind == Expr::Kind::Match) {
            const MatchArm* arm = select(*st.m_Expr);
            if (failed() || !arm) {
                return Flow::Normal;
            }
            if (arm->m_Body) {
                return statement(*arm->m_Body);
            }
            if (arm->m_Expr) {
                eval(*arm->m_Expr);
            }
            return Flow::Normal;
        }
        break;
    default:
        break;
    }
    fail("this statement cannot run in const fn evaluation", st.m_Span);
    return Flow::Normal;
}

} // namespace Agni::const_eval::internal
