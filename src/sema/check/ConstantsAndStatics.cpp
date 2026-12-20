#include "sema/CheckerInternal.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <optional>
#include <ranges>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace Agni {

namespace {
uint64_t require_field_offset(lowering::IrTypes& types, lowering::IrType shape,
                              const std::vector<size_t>& indices) {
    const auto offset = lowering::FieldOffset(types, shape, indices);
    if (!offset) {
        std::fprintf(stderr, "internal error: %.*s\n",
                     static_cast<int>(types.error().size()), types.error().data());
        std::fflush(stderr);
        std::abort();
    }
    return *offset;
}
// `T.from_le_bytes([..])` / `from_be_bytes` / `from_ne_bytes` on an integer T: an array literal
// argument that folds to a scalar (H7.1), so it is no composite constant.
static bool int_bytes_call(const Expr& e) {
    if (e.kind != Expr::Call || e.args.size() != 1 || !e.args[0] ||
        e.args[0]->kind != Expr::ArrayLiteral) {
        return false;
    }
    const auto dot = e.text.find('.');
    if (dot == std::string::npos) {
        return false;
    }
    const std::string_view member = std::string_view(e.text).substr(dot + 1);
    return Type{e.text.substr(0, dot)}.integer() &&
           (member == "from_le_bytes" || member == "from_be_bytes" || member == "from_ne_bytes");
}
// Struct, variant, `new` or array value anywhere in an initializer (iterative: parser-bounded
// but untrusted depth). The byte array of `T.from_le_bytes([..])` folds to a scalar: not one.
bool composite_value(const Expr& root) {
    std::vector<const Expr*> pending{&root};
    while (!pending.empty()) {
        const Expr& e = *pending.back();
        pending.pop_back();
        if (int_bytes_call(e)) {
            for (const auto& byte : e.args[0]->args) {
                if (byte) {
                    pending.push_back(byte.get());
                }
            }
            continue;
        }
        switch (e.kind) {
        case Expr::Initializer:
        case Expr::Variant:
        case Expr::New:
        case Expr::ArrayLiteral:
        case Expr::ArrayRepeat:
            return true;
        default:
            break;
        }
        for (const auto& arg : e.args) {
            if (arg) {
                pending.push_back(arg.get());
            }
        }
    }
    return false;
}
}  // namespace

void Checker::constants() {
    // L-7 slice 6: which constants call a const fn or read one that does (`[K.f]`, K a
    // call constant), in any declaration order; they all wait for the body pass.
    for (bool grew = true; grew;) {
        grew = false;
        for (auto& c : module.constants) {
            if (!c.placeholder && !c.poisoned && !call_names.contains(c.name) &&
                holds_const_call(*c.expr)) {
                call_names.insert(c.name);
                grew = true;
            }
        }
    }
    for (auto& c : module.constants) {
        // L-7 slice 3: a call to a `const fn` runs once that fn's body is checked: the
        // constant waits for the body pass (run(), const fns first).
        if (call_names.contains(c.name)) {
            call_constants.push_back(&c);
            continue;
        }
        // D671: a layout query needs struct fields resolved: checked after signatures.
        // PF1.c: a composite literal needs struct fields resolved too, and so does a
        // struct / array constant naming one (`up: Vec3 = UP`, in any order).
        if (!c.placeholder && !c.poisoned &&
            (holds_layout_query(*c.expr) || composite_constant(c) ||
             (c.expr->kind == Expr::Name &&
              (c.type.form == Type::Array ||
               (c.type.form == Type::Named && c.type.bits() == 0))))) {
            late_constants.push_back(&c);
            late_names.insert(c.name);
            c.late = true;
            continue;
        }
        check_constant(c);
        if (aborted()) {
            return;
        }
    }
}
void Checker::check_constant(Constant& c) {
    clear_hint_cache();
    if (!c.placeholder &&
        (c.poisoned || recover_nonthrowing(s, [&] { constant(c); }))) {
        clear_hint_cache();
        return;
    }
    clear_hint_cache();
    // Still bound, so uses abort silently instead of reporting an unknown name.
    c.poisoned = true;
    constant_initializer = false;
    if (!scopes.Current().contains(c.name)) {
        scopes.Current()[c.name] = {c.type, -1, false, {}, {}, c.link_name, true};
    }
}
bool Checker::holds_const_call(const Expr& e) {
    if (e.kind == Expr::MethodCall && e.text == "raw") {
        return true;
    }
    if (e.kind == Expr::Call && !scopes.HasLocalRoot(e.text)) {
        if (e.text.ends_with(".raw") || e.text.ends_with(".from_raw")) {
            return true;
        }
        if (const auto m = memory_intrinsic_name(e.text); m && *m == "type_id") {
            return true;
        }
        if (const auto mb = meta_builtin_name(e.text);
            mb && (*mb == "of" || *mb == "annotation" || *mb == "has_annotation")) {
            return true;
        }
        if (const auto found = functions.find(e.text);
            found != functions.end() && found->second->const_fn) {
            return true;
        }
        if (const auto selected = FindModuleMember(program, unit, e.text);
            selected && selected->first != &module) {
            for (const auto& f : selected->first->functions) {
                if (f.name == selected->second && f.const_fn) {
                    return true;
                }
            }
        }
    }
    // A dotted name reads a member of its first segment (`K.attrs[0]`).
    if (e.kind == Expr::Name && call_names.contains(e.text.substr(0, e.text.find('.')))) {
        return true;
    }
    return std::any_of(e.args.begin(), e.args.end(),
                       [&](const E& arg) { return arg && holds_const_call(*arg); });
}
const Function* Checker::const_callee(const Expr& call, bool any) const {
    return const_callee_of(program, call, any);
}
// Runs a checked constant expression that did not fold through `const fn` calls; an
// evaluation failure is E0835 naming `what` (the constant context).
// `always`: a call constant reading another one's parts (`K.f + 1`) runs with no call.
void Checker::run_const_calls(E& e, const std::string& what, bool always) {
    if (e->constant || e->floating_constant || (!always && !calls_const_fn(*e))) {
        return;
    }
    const auto hooks = const_generics();
    const auto outcome = const_eval::expression(
        *e, [&](const Expr& call) { return const_callee(call, false); }, &hooks);
    if (!outcome.error.empty()) {
        fail_nonthrowing(s, "E0835", what + ": " + outcome.error,
                         outcome.at.m_End > outcome.at.m_Start ? outcome.at : e->span);
        return;
    }
    if (outcome.value && e->type.form == Type::Named &&
        (e->type.integer() || e->type.name == "bool")) {
        e->constant = *outcome.value;
    } else if (outcome.value && e->type.form == Type::Named && e->type.floating()) {
        e->floating_constant = const_eval::float_value(*outcome.value); // L-7 slice 4
    }
}
const_eval::Generics Checker::const_generics() {
    return ConstGenericsOf(program, layout_types, module.name);
}
bool Checker::calls_const_fn(const Expr& e) const {
    return const_callee(e, true) ||
           std::any_of(e.args.begin(), e.args.end(),
                       [&](const E& arg) { return arg && calls_const_fn(*arg); });
}
// L-7 slice 3: a const fn's checked body within the v1 subset may run at compile time
// (const_ready); anything else is E0901 naming the construct.
void Checker::const_fn_subset(Function& f) {
    // L-7 slice 6: a generic const fn runs per call with its type arguments; values of a
    // type parameter are not runnable (the Subset refuses them), layout queries are.
    if (const auto refused = const_eval::refused_construct(
            f, [&](const Expr& call) { return const_callee(call, true); }, &program)) {
        fail_nonthrowing(s, "E0901",
                         "const fn '" + f.name + "' uses " + refused->second +
                             ", which cannot run at compile time",
                         refused->first);
        return;
    }
    f.const_ready = true;
}
// Source names a tree calls / reads (unchecked: by spelling, shadowing over-approximates).
void Checker::spelled(const Expr& e, std::vector<std::string>& calls,
                    std::vector<std::string>& names) {
    // A dotted name (`K.f`) depends on its first segment.
    (e.kind == Expr::Call ? calls : names)
        .push_back(e.kind == Expr::Call ? e.text : e.text.substr(0, e.text.find('.')));
    for (const auto& arg : e.args) {
        if (arg) {
            spelled(*arg, calls, names);
        }
    }
}
void Checker::spelled(const Stmt& st, std::vector<std::string>& calls,
                    std::vector<std::string>& names) {
    for (const E* e : {&st.expr, &st.condition, &st.place}) {
        if (*e) {
            spelled(**e, calls, names);
        }
    }
    for (const auto& child : st.statements) {
        spelled(*child, calls, names);
    }
    for (const S* child : {&st.body, &st.otherwise, &st.init, &st.increment}) {
        if (*child) {
            spelled(**child, calls, names);
        }
    }
}
// L-7 slice 3 review: a const fn body may read a const item that itself calls a const fn
// (`const S = sq(3); const fn g(x) { return x + S; }`), so bodies and call constants go in
// dependency order: a body after the call constants it names, a constant after every
// const fn its calls reach. What a cycle leaves keeps the old order (fns, then items).
std::vector<std::pair<Function*, Constant*>> Checker::const_order(const std::vector<Function*>& fns) {
    struct Uses {
        std::vector<std::string> calls, names;
    };
    std::unordered_map<std::string, Function*> by_name;
    std::unordered_map<const Function*, Uses> fn_uses;
    for (Function* f : fns) {
        by_name[f->name] = f;
        if (f->body) {
            spelled(*f->body, fn_uses[f].calls, fn_uses[f].names);
        }
    }
    std::vector<Constant*> constants = std::exchange(call_constants, {});
    std::unordered_map<const Constant*, Uses> constant_uses;
    for (Constant* c : constants) {
        spelled(*c->expr, constant_uses[c].calls, constant_uses[c].names);
    }
    std::unordered_set<std::string> waiting(call_names.begin(), call_names.end());
    std::unordered_set<const Function*> placed_fns;
    std::unordered_set<const Constant*> placed_constants;
    const auto names_ready = [&](const Uses& uses) {
        return std::none_of(uses.names.begin(), uses.names.end(),
                            [&](const std::string& n) { return waiting.contains(n); });
    };
    const auto calls_ready = [&](const Uses& uses) {
        std::vector<std::string> stack = uses.calls;
        std::unordered_set<const Function*> seen;
        while (!stack.empty()) {
            const auto found = by_name.find(stack.back());
            stack.pop_back();
            if (found == by_name.end() || !seen.insert(found->second).second) {
                continue;
            }
            if (!placed_fns.contains(found->second)) {
                return false;
            }
            const Uses& inner = fn_uses[found->second];
            stack.insert(stack.end(), inner.calls.begin(), inner.calls.end());
        }
        return true;
    };
    std::vector<std::pair<Function*, Constant*>> out;
    for (bool progress = true; progress;) {
        progress = false;
        for (Function* f : fns) {
            if (!placed_fns.contains(f) && names_ready(fn_uses[f])) {
                out.emplace_back(f, nullptr);
                placed_fns.insert(f);
                progress = true;
            }
        }
        for (Constant* c : constants) {
            const Uses& uses = constant_uses[c];
            if (!placed_constants.contains(c) && names_ready(uses) && calls_ready(uses)) {
                out.emplace_back(nullptr, c);
                placed_constants.insert(c);
                waiting.erase(c->name);
                progress = true;
            }
        }
    }
    for (Function* f : fns) {
        if (!placed_fns.contains(f)) {
            out.emplace_back(f, nullptr);
        }
    }
    for (Constant* c : constants) {
        if (!placed_constants.contains(c)) {
            out.emplace_back(nullptr, c);
        }
    }
    return out;
}
// D690: a late const of an imported module (`d::SZ`, an item import) makes this one late
// too; imports check first (constants() and layout_constants() run deps first).
bool Checker::names_imported_late_constant(const Expr& e) {
    const auto selected = FindModuleMember(program, unit, e.text);
    if (!selected || selected->first == &module || !selected->first->constant_index) {
        return false;
    }
    const Constant* found =
        LookupConstantOrAbort(*selected->first, selected->second);
    return found && found->late;
}
bool Checker::holds_layout_query(const Expr& e) {
    if (LayoutQueryName(program, unit, e) || meta_builtin_name(e.text) == "has_hidden" ||
        (e.kind == Expr::Name &&
         (late_names.contains(e.text) || names_imported_late_constant(e)))) {
        return true;
    }
    return std::any_of(e.args.begin(), e.args.end(),
                       [&](const E& arg) { return arg && holds_layout_query(*arg); });
}
// HX1.5 (L621): every constant fits the representation at the declaration (E0501), used
// or not (an unused `big = 300` on u8 passed before; uses check the same literal).
void Checker::c_enum_ranges(const Structure& d) {
    for (const auto& member : d.c_enum_members) {
        auto literal = c_enum_literal(member, member.span);
        expression(literal, d.fields[0].type);
        if (aborted()) {
            return;
        }
    }
}
E Checker::clone_parsed_expr(const Expr& src) {
    auto copy = Agni::make_expr();
    copy->kind = src.kind;
    copy->span = src.span;
    copy->text = src.text;
    copy->literal = src.literal;
    copy->cast_type = src.cast_type;
    copy->type_args = src.type_args;
    copy->type_args_on_type = src.type_args_on_type;
    copy->module_segments = src.module_segments;
    copy->args.reserve(src.args.size());
    for (const auto& arg : src.args) {
        copy->args.push_back(arg ? clone_parsed_expr(*arg) : nullptr);
    }
    return copy;
}
void Checker::backed_enum_ranges(Enumeration& en) {
    const Type& repr = *en.repr_type;
    const Wide lo = minimum(repr), hi = maximum(repr);
    Wide next = 0;
    bool overflowed = false;
    std::map<Wide, size_t> seen;
    for (size_t i = 0; i < en.variants.size(); ++i) {
        Variant& variant = en.variants[i];
        Wide val = 0;
        if (variant.discriminant) {
            E disc = clone_parsed_expr(*variant.discriminant);
            {
                const Unwind restore(*this);
                constant_initializer = true;
                expression(disc, repr);
            }
            if (aborted()) {
                return;
            }
            if (!disc->constant) {
                fail_nonthrowing(s, "E0501",
                                 "enum discriminant for '" + en.name + "." + variant.name +
                                     "' must be a constant integer expression",
                                 disc->span);
                return;
            }
            val = *disc->constant;
            if (val < lo || val > hi) {
                fail_nonthrowing(s, "E0501",
                                 "enum discriminant " + WideDecimal(val) + " for '" + en.name +
                                     "." + variant.name + "' is outside range of '" +
                                     display_type(repr) + "'",
                                 disc->span);
                return;
            }
        } else {
            if (overflowed) {
                fail_nonthrowing(s, "E0501",
                                 "enum discriminant for '" + en.name + "." + variant.name +
                                     "' overflows backing type '" + display_type(repr) + "'",
                                 variant.span);
                return;
            }
            val = next;
        }
        const auto [it, inserted] = seen.emplace(val, i);
        if (!inserted) {
            Diagnostic diag{
                "E0101",
                "duplicate discriminant value " + WideDecimal(val) + " for variant '" +
                    variant.name + "' in enum '" + en.name + "'",
                variant.span,
                s.Locate(variant.span),
            };
            diag.m_Related.push_back({s.Locate(en.variants[it->second].span),
                                    "variant '" + en.variants[it->second].name +
                                        "' already uses " + WideDecimal(val)});
            record_stop(s, std::move(diag));
            return;
        }
        variant.discriminant_value = val;
        variant.has_discriminant = true;
        if (val == hi) {
            overflowed = true;
        } else {
            next = val + 1;
            overflowed = false;
        }
    }
}
void Checker::layout_constants() {
    // PF1.c: dependency order, so a late const may name one declared below it (a field
    // default naming a module const); a cycle or an unknown name falls back to module
    // order, which reports it.
    std::unordered_set<std::string> pending_names;
    for (const Constant* c : late_constants) {
        pending_names.insert(c->name);
    }
    std::vector<Constant*> pending = late_constants;
    while (!pending.empty()) {
        std::vector<Constant*> blocked;
        for (Constant* c : pending) {
            if (names_pending(*c->expr, pending_names, c->name)) {
                blocked.push_back(c);
                continue;
            }
            check_constant(*c);
            if (aborted()) {
                return;
            }
            pending_names.erase(c->name);
        }
        if (blocked.size() == pending.size()) {
            for (Constant* c : blocked) {
                check_constant(*c);
                if (aborted()) {
                    return;
                }
            }
            break;
        }
        pending = std::move(blocked);
    }
    late_constants.clear();
}
bool Checker::names_pending(const Expr& e, const std::unordered_set<std::string>& pending,
                          const std::string& self) {
    if (e.kind == Expr::Name && e.text != self && pending.contains(e.text)) {
        return true;
    }
    return std::any_of(e.args.begin(), e.args.end(),
                       [&](const E& arg) { return arg && names_pending(*arg, pending, self); });
}
// H4.3 (spec 12 rule 8, history.md#memory-model F): T must be Share and the initializer
// constant (E0862). Fills what lowering emits: the byte image (empty = all zero: .bss), size,
// alignment (`@layout::align` raises it) and placement (an InteriorMut inside = writable).
void Checker::static_value(GlobalDeclaration& g) {
    const DeprecatedSuppressGuard dep_guard(FindDeprecation(g.annotations).has_value());
    // R8.5: a `thread_local static` is never shared (each thread has its own copy), but no
    // thread-exit destructor runs, so its type has no cleanup.
    if (g.per_thread && g.type.needs_cleanup()) {
        fail_nonthrowing(s, "E0862",
                         "thread_local static type '" + display_type(g.type) +
                             "' needs cleanup; no destructor runs at thread exit",
                         g.span);
        return;
    }
    if (!g.per_thread && !MarkerType(program, g.type, true)) {
        fail_nonthrowing(s, "E0862",
                         "static type '" + display_type(g.type) + "' is not Share" +
                             MarkerFailureTail(program, g.type, true) +
                             "; wrap the state in a synchronized type (`Atomic`, `Mutex`)",
                         g.span);
        return;
    }
    lowering::IrTypes types;
    std::set<std::string> open;
    const auto laid = CheckedIrShape(types, program, g.type, open);
    if (!laid) {
        fail_nonthrowing(s, "E0862",
                         "static type '" + display_type(g.type) + "' has no fixed layout", g.span);
        return;
    }
    g.size = types.alloc_size(*laid);
    g.align = std::max<uint64_t>(types.alignment(*laid), 1);
    for (const auto& a : g.annotations) {
        if (a.space == "layout" && a.name == "align" && a.number) {
            g.align = std::max<uint64_t>(g.align, *a.number);
        }
    }
    g.writable = g.type.traits && g.type.traits->interior;
    g.image.assign(g.size, '\0');
    static_image(g.initializer, g.type, 0, g);
    if (aborted()) {
        return;
    }
    if (std::ranges::all_of(g.image, [](char byte) { return byte == 0; })) {
        g.image.clear();
    }
}
// Returns the static aggregate form if `init` is an array / literal / optional / enum
// constructor (every sub-value folded into `g.image` at `offset`), else false.
bool Checker::static_aggregate(E& init, const Type& type, uint64_t offset, GlobalDeclaration& g,
                      bool check_privacy) {
    lowering::IrTypes types;
    std::set<std::string> open;
    if ((init->kind == Expr::ArrayLiteral || init->kind == Expr::ArrayRepeat) &&
        type.form == Type::Array && type.element && type.length != Type::unsized) {
        const auto element = CheckedIrShape(types, program, *type.element, open);
        const uint64_t width = element ? types.alloc_size(*element) : 0;
        if (init->kind == Expr::ArrayLiteral) {
            if (init->args.size() != type.length) {
                fail_nonthrowing(s, "E0102",
                                 "array literal has " + std::to_string(init->args.size()) +
                                     " elements; expected " + std::to_string(type.length),
                                 init->span);
                return false;
            }
            for (size_t i = 0; i < init->args.size(); ++i) {
                static_image(init->args[i], *type.element, offset + i * width, g);
                if (aborted()) {
                    return false;
                }
            }
        } else {
            const LocalNames locals = LocalBindingNames(scopes);
            const auto count = FoldLength(program, unit, *init->count, &locals);
            if (aborted()) {
                return false;
            }
            if (count != type.length) {
                fail_nonthrowing(s, "E0102",
                                 "repeat literal count must equal the array length " +
                                     std::to_string(type.length),
                                 init->count->span);
                return false;
            }
            static_image(init->args[0], *type.element, offset, g);
            if (aborted()) {
                return false;
            }
            for (uint64_t i = 1; i < type.length && width > 0; ++i) {
                std::memcpy(g.image.data() + offset + i * width, g.image.data() + offset,
                            width);
            }
        }
        return true;
    }
    if (init->kind == Expr::Null && type.form == Type::Optional) {
        return true;
    }
    if (init->kind == Expr::Present && type.form == Type::Optional && type.element &&
        !init->args.empty()) {
        if (type.null_niche()) {
            static_image(init->args[0], *type.element, offset, g);
            return !aborted();
        }
        const auto laid = CheckedIrShape(types, program, type, open);
        if (!laid) {
            return false;
        }
        g.image[offset] = 1;
        static_image(init->args[0], *type.element,
                     offset + require_field_offset(types, *laid, {1}), g);
        return !aborted();
    }
    if (init->kind == Expr::Variant && type.form == Type::Named && program.enumerations) {
        const auto found = program.enumerations->find(type.name);
        if (found != program.enumerations->end() && init->symbol >= 0 &&
            static_cast<size_t>(init->symbol) < found->second->variants.size()) {
            const auto& en = *found->second;
            const size_t vi = static_cast<size_t>(init->symbol);
            const auto laid = CheckedIrShape(types, program, type, open);
            if (!laid) {
                return false;
            }
            if (en.repr_type) {
                const uint64_t width = types.alloc_size(*laid);
                const Wide val = en.variants[vi].has_discriminant
                                     ? en.variants[vi].discriminant_value
                                     : static_cast<Wide>(vi);
                for (uint64_t b = 0; b < width && b < 32; ++b) {
                    g.image[offset + b] =
                        static_cast<char>(static_cast<unsigned>(val >> (8 * b)) & 0xFFU);
                }
                return true;
            }
            for (uint64_t b = 0; b < 4; ++b) {
                g.image[offset + b] =
                    static_cast<char>((static_cast<uint32_t>(vi) >> (8 * b)) & 0xFFU);
            }
            const auto& fields = en.variants[vi].fields;
            for (size_t i = 0; i < init->args.size() && i < fields.size(); ++i) {
                static_image(init->args[i], fields[i].type,
                             offset + require_field_offset(types, *laid, {1 + vi, i}), g);
                if (aborted()) {
                    return false;
                }
            }
            return true;
        }
    }
    if (type.form != Type::Named || init->kind != Expr::Initializer) {
        return false;
    }
    const auto found = program.structures->find(type.name);
    if (found == program.structures->end() || found->second->c_union) {
        return false;
    }
    const Structure& record = *found->second;
    const Structure& own = record.instance_of ? *record.instance_of : record;
    const auto cut = init->text.find_last_of(".:");
    const std::string spelled =
        (cut == std::string::npos ? init->text : init->text.substr(cut + 1));
    if (spelled.substr(0, spelled.find('<')) != own.name) {
        return false;
    }
    const auto laid = CheckedIrShape(types, program, type, open);
    const auto field_at = [&](std::string_view name) {
        for (size_t i = 0; i < record.fields.size(); ++i) {
            if (record.fields[i].name == name) {
                return i;
            }
        }
        return record.fields.size();
    };
    std::vector<bool> given(record.fields.size(), false);
    for (size_t i = 0; i < init->field_names.size(); ++i) {
        const auto& name = init->field_names[i];
        const size_t at = field_at(name);
        if (at == record.fields.size()) {
            fail_nonthrowing(s, "E0102",
                             "struct '" + own.name + "' has no field '" + name +
                                 "' to initialize here",
                             init->args[i]->span);
            return false;
        }
        if (given[at]) {
            fail_nonthrowing(s, "E0101",
                             "duplicate field '" + name + "' in '" + own.name + "' initializer",
                             init->args[i]->span);
            return false;
        }
        if (check_privacy &&
            (!record.fields[at].public_symbol ||
             PackageHidden(program, unit, record.fields[at], own.module_name)) &&
            own.module_name != unit.module.name) {
            fail_nonthrowing(s, "E0111", "field '" + name + "' of '" + own.name + "' is private",
                             init->args[i]->span);
            return false;
        }
        given[at] = true;
        static_image(init->args[i], record.fields[at].type,
                     offset + require_field_offset(types, *laid, {at}), g);
        if (aborted()) {
            return false;
        }
    }
    for (size_t i = 0; i < given.size(); ++i) {
        if (given[i]) {
            continue;
        }
        auto value = field_default(own, i, init->span);
        if (aborted()) {
            return false;
        }
        if (value) { // RF1.a
            static_image(value, record.fields[i].type,
                         offset + require_field_offset(types, *laid, {i}), g);
            if (aborted()) {
                return false;
            }
            continue;
        }
        fail_nonthrowing(s, "E0102",
                         "missing field '" + record.fields[i].name + "' in initializer",
                         init->span);
        return false;
    }
    return true;
}
// RF1.a (spec section 9): field `index` of `structure` has a default -> a Name expression
// reading its hidden constant (checked in the struct's own module), else nullptr.
E Checker::field_default(const Structure& structure, size_t index, Span span) {
    const Structure& own = structure.instance_of ? *structure.instance_of : structure;
    if (index >= own.fields.size() || !own.fields[index].has_default) {
        return nullptr;
    }
    const auto name = default_constant_name(own.name, own.fields[index].name);
    for (auto& candidate : program.units) {
        if (candidate->module.name != own.module_name) {
            continue;
        }
        const Constant* found = LookupConstantOrAbort(candidate->module, name);
        if (!found) {
            return nullptr;
        }
        if (found->poisoned) {
            record_poisoned();
            return nullptr;
        }
        auto e = make_expr();
        e->kind = Expr::Name;
        e->text = name;
        e->span = span;
        if (static_view_literal(*found)) {
            view_constant_use(*e, *found); // `name: StringView = "x"` in a ref struct
            return e;
        }
        if (composite_constant(*found)) {
            return composite_use(*found->expr, span); // PF1.c: `m: f32[4] = [0.0; 4]`
        }
        e->type = found->type;
        e->symbol = found->symbol;
        e->constant = found->expr->constant;
        e->floating_constant = found->expr->floating_constant;
        e->link_name = found->link_name;
        e->is_place = true;
        return e;
    }
    return nullptr;
}
// RF1.c (D1029): a use of a static view constant becomes its literal (a static-text loan in
// the borrow checker, the shared text global in lowering).
void Checker::view_constant_use(Expr& e, const Constant& c) {
    const Expr& literal = *c.expr;
    e.kind = Expr::Integer;
    e.literal = literal.literal;
    e.text = literal.text;
    e.args.clear();
    if (literal.literal == Expr::Literal::DirEntries) {
        e.args.reserve(literal.args.size());
        for (const auto& arg : literal.args) {
            e.args.push_back(clone_constant_expr(*arg, e.span));
        }
    }
    e.embed_pending = literal.embed_pending;
    e.type = c.type;
    e.module_segments = 0;
    e.symbol = -1;
    e.link_name.Clear();
    e.constant.reset();
    e.floating_constant.reset();
    e.is_place = false;
    e.mutable_place = false;
}
// PF1.c (P-007): the first element of a checked composite constant that is not a folded
// scalar, `none` or a nested array / struct / enum literal of them; nullptr = all constant.
const Expr* Checker::non_constant_element(const Expr& e) {
    if (e.constant || e.floating_constant || e.kind == Expr::Null ||
        (e.kind == Expr::Integer && e.literal == Expr::Literal::Text && e.type.string_view())) {
        return nullptr;
    }
    switch (e.kind) {
    case Expr::ArrayLiteral:
    case Expr::ArrayRepeat:
    case Expr::Initializer:
    case Expr::Variant:
    case Expr::Present:
        for (const auto& arg : e.args) {
            if (!arg) {
                return &e;
            }
            if (const Expr* bad = non_constant_element(*arg)) {
                return bad;
            }
        }
        return nullptr;
    default:
        return &e;
    }
}
// PF1.c: a use of a composite constant = a fresh copy of its checked tree at `span`. Scalar
// leaves become bare folded literals (no symbol, no link name), so the copy refers to
// nothing of the defining module and reads the same in any function or module.
E Checker::composite_use(const Expr& e, Span span) const {
    return clone_constant(e, span);
}
// L-7 slice 4b: a const fn's result value of `type` as a checked composite constant tree
// (ArrayLiteral / Initializer over folded leaves, the PF1.c form). A part the Machine
// cannot express (an enum, a missing field) becomes a bare Name non_constant_element names.
E Checker::constant_tree(const const_eval::Value& v, const Type& type, Span span) {
    auto e = make_expr();
    e->span = span;
    e->type = type;
    const auto leaf_bad = [&] {
        e->kind = Expr::Name;
        return std::move(e);
    };
    if (type.form == Type::Named && type.character()) {
        e->kind = Expr::Integer;
        e->literal = Expr::Literal::Char;
        e->constant = v.bits;
        e->text = WideDecimal(v.bits);
        return e;
    }
    if (type.form == Type::Named && type.string_view() && v.text) {
        e->kind = Expr::Integer;
        e->literal = Expr::Literal::Text;
        e->text = *v.text;
        return e;
    }
    if (type.form == Type::Named && (type.integer() || type.name == "bool")) {
        e->kind = type.name == "bool" ? Expr::Boolean : Expr::Integer;
        e->literal = Expr::Literal::Number;
        e->constant = v.bits;
        e->text = type.name == "bool" ? (v.bits != 0 ? "true" : "false")
                                      : WideDecimal(v.bits); // u64 / i128 / u128 too
        return e;
    }
    if (type.form == Type::Named && type.floating()) {
        e->kind = Expr::Float;
        e->literal = Expr::Literal::Number;
        e->floating_constant = const_eval::float_value(v.bits);
        e->text = std::to_string(*e->floating_constant);
        return e;
    }
    if (type.form == Type::Optional && type.element) {
        if (v.bits == 0) {
            e->kind = Expr::Null;
            return e;
        }
        if (v.parts.size() != 1) {
            return leaf_bad();
        }
        e->kind = Expr::Present;
        e->args.push_back(constant_tree(v.parts[0], *type.element, span));
        return e;
    }
    if (type.form == Type::Array && type.element) {
        if (v.parts.size() != type.length) {
            return leaf_bad();
        }
        e->kind = Expr::ArrayLiteral;
        for (const auto& part : v.parts) {
            e->args.push_back(constant_tree(part, *type.element, span));
        }
        return e;
    }
    // RF2.d.6 (D1098): an enum value (tag in bits, payload fields in parts) is a Variant.
    if (type.form == Type::Named) {
        if (const auto enumeration = program.enumerations->find(type.name);
            enumeration != program.enumerations->end()) {
            const auto& variants = enumeration->second->variants;
            if (v.bits < 0 || v.bits >= static_cast<Wide>(variants.size())) {
                return leaf_bad();
            }
            const Variant& variant = variants[static_cast<size_t>(v.bits)];
            if (v.parts.size() != variant.fields.size()) {
                return leaf_bad();
            }
            e->kind = Expr::Variant;
            e->symbol = static_cast<int>(v.bits);
            e->text = type.name.str() + "." + variant.name;
            for (size_t i = 0; i < v.parts.size(); ++i) {
                e->field_names.push_back(variant.fields[i].name);
                e->field_indices.push_back(i);
                e->args.push_back(constant_tree(v.parts[i], variant.fields[i].type, span));
            }
            return e;
        }
    }
    const auto found = type.form == Type::Named ? program.structures->find(type.name)
                                                : program.structures->end();
    if (found == program.structures->end() || found->second->c_union ||
        v.parts.size() != found->second->fields.size()) {
        return leaf_bad();
    }
    e->kind = Expr::Initializer;
    e->text = type.name.str();
    for (size_t i = 0; i < v.parts.size(); ++i) {
        const Field& f = found->second->fields[i];
        e->field_names.push_back(f.name);
        e->field_indices.push_back(i);
        e->args.push_back(constant_tree(v.parts[i], f.type, span));
    }
    return e;
}
void Checker::static_const_value(const const_eval::Value& v, const Type& type, uint64_t offset,
                        GlobalDeclaration& g, Span span) {
    lowering::IrTypes types;
    std::set<std::string> open;
    const auto laid = CheckedIrShape(types, program, type, open);
    if (!laid) {
        fail_nonthrowing(s, "E0862", "static type '" + display_type(type) + "' has no fixed layout",
                         span);
        return;
    }
    const uint64_t width = types.alloc_size(*laid);
    if (offset + width > g.image.size()) {
        fail_nonthrowing(s, "E0862", "static initializer does not fit its type", span);
        return;
    }
    if (type.form == Type::Named &&
        (type.integer() || type.character() || type.name == "bool")) {
        for (uint64_t b = 0; b < width && b < 32; ++b) {
            g.image[offset + b] =
                static_cast<char>(static_cast<unsigned>(v.bits >> (8 * b)) & 0xFFU);
        }
        return;
    }
    if (type.form == Type::Named && type.floating()) {
        if (width == 4) {
            const auto narrow = static_cast<float>(const_eval::float_value(v.bits));
            std::memcpy(g.image.data() + offset, &narrow, sizeof narrow);
        } else if (width == 8) {
            const double wide = const_eval::float_value(v.bits);
            std::memcpy(g.image.data() + offset, &wide, sizeof wide);
        }
        return;
    }
    if ((type.pointer() || type.fn_pointer()) && v.bits == 0) {
        return;
    }
    if (type.form == Type::Optional && type.element) {
        if (v.bits == 0) {
            return;
        }
        if (v.parts.size() == 1) {
            if (!type.null_niche()) {
                g.image[offset] = 1;
            }
            const uint64_t payload_off =
                type.null_niche() ? 0 : require_field_offset(types, *laid, {1});
            static_const_value(v.parts[0], *type.element, offset + payload_off, g, span);
            return;
        }
    }
    if (type.form == Type::Array && type.element && type.length != Type::unsized) {
        const auto elem = CheckedIrShape(types, program, *type.element, open);
        const uint64_t elem_width = elem ? types.alloc_size(*elem) : 0;
        for (size_t i = 0; i < v.parts.size() && i < type.length; ++i) {
            static_const_value(v.parts[i], *type.element, offset + i * elem_width, g, span);
            if (aborted()) {
                return;
            }
        }
        return;
    }
    if (type.form == Type::Named && program.enumerations) {
        if (const auto found = program.enumerations->find(type.name);
            found != program.enumerations->end() && v.bits >= 0 &&
            static_cast<size_t>(v.bits) < found->second->variants.size()) {
            const auto& en = *found->second;
            const size_t vi = static_cast<size_t>(v.bits);
            if (en.repr_type) {
                const Wide val = en.variants[vi].has_discriminant
                                     ? en.variants[vi].discriminant_value
                                     : static_cast<Wide>(vi);
                for (uint64_t b = 0; b < width && b < 32; ++b) {
                    g.image[offset + b] =
                        static_cast<char>(static_cast<unsigned>(val >> (8 * b)) & 0xFFU);
                }
                return;
            }
            for (uint64_t b = 0; b < 4; ++b) {
                g.image[offset + b] =
                    static_cast<char>((static_cast<uint32_t>(vi) >> (8 * b)) & 0xFFU);
            }
            const auto& fields = en.variants[vi].fields;
            for (size_t i = 0; i < v.parts.size() && i < fields.size(); ++i) {
                static_const_value(v.parts[i], fields[i].type,
                                   offset + require_field_offset(types, *laid, {1 + vi, i}),
                                   g, span);
                if (aborted()) {
                    return;
                }
            }
            return;
        }
    }
    if (type.form == Type::Named && program.structures) {
        if (const auto found = program.structures->find(type.name);
            found != program.structures->end() && !found->second->c_union &&
            v.parts.size() == found->second->fields.size()) {
            const auto& fields = found->second->fields;
            for (size_t i = 0; i < fields.size(); ++i) {
                static_const_value(v.parts[i], fields[i].type,
                                   offset + require_field_offset(types, *laid, {i}), g, span);
                if (aborted()) {
                    return;
                }
            }
            return;
        }
    }
    fail_nonthrowing(s, "E0862",
                     "static initializer: a `const fn` result holds a value no constant can",
                     span);
}
// Writes the constant `init` of `type` into `g.image` at `offset`, evaluating literals,
// composite constants, and checked `const fn` initializers uniformly via `const_eval`.
void Checker::static_image(E& init, const Type& type, uint64_t offset, GlobalDeclaration& g) {
    if (static_aggregate(init, type, offset, g) || aborted()) {
        return;
    }
    if (init->kind == Expr::Call) {
        struct RepeatGuard {
            bool& flag;
            bool saved;
            ~RepeatGuard() { flag = saved; }
        } repeat_guard{repeat_in_static_or_const, repeat_in_static_or_const};
        repeat_in_static_or_const = true;
        expression(init, type);
        repeat_in_static_or_const = repeat_guard.saved;
        if (aborted()) {
            return;
        }
        if (calls_const_fn(*init)) {
            auto hooks = const_generics();
            hooks.allow_uninit_raw = true;
            const auto outcome = const_eval::expression(
                *init, [&](const Expr& call) { return const_callee(call, false); }, &hooks);
            if (!outcome.error.empty()) {
                fail_nonthrowing(s, "E0835", "static initializer: " + outcome.error,
                                 outcome.at.m_End > outcome.at.m_Start ? outcome.at : init->span);
                return;
            }
            if (outcome.full) {
                static_const_value(*outcome.full, type, offset, g, init->span);
                return;
            }
            if (outcome.value) {
                static_const_value(const_eval::Value{*outcome.value}, type, offset, g,
                                   init->span);
                return;
            }
        }
        fail_nonthrowing(s, "E0862",
                         "static initializer is not constant; use literals, const items, or `const fn` "
                         "calls",
                         init->span);
        return;
    }
    if (composite_value(*init)) {
        fail_nonthrowing(s, "E0901",
                         "this static initializer is not implemented yet; use scalars, const items, "
                         "struct / array literals of them, or a `const fn` constructor",
                         init->span);
        return;
    }
    constant_initializer = true;
    expression(init, type);
    constant_initializer = false;
    if (aborted()) {
        return;
    }
    if (static_aggregate(init, type, offset, g, false) || aborted()) {
        return;
    }
    if (init->kind == Expr::Null && type.null_niche()) {
        return; // H4.2c: a niche None is one null (all-zero) word
    }
    lowering::IrTypes types;
    std::set<std::string> open;
    const auto laid = CheckedIrShape(types, program, type, open);
    const uint64_t width = laid ? types.alloc_size(*laid) : 0;
    if (offset + width > g.image.size()) {
        fail_nonthrowing(s, "E0862", "static initializer does not fit its type", init->span);
        return;
    }
    if (init->constant) {
        const Wide value = *init->constant;
        for (uint64_t i = 0; i < width && i < 32; ++i) {
            g.image[offset + i] =
                static_cast<char>(static_cast<unsigned>(value >> (8 * i)) & 0xFFU);
        }
    } else if (init->floating_constant) {
        const double value = *init->floating_constant;
        if (width == 4) {
            const auto narrow = static_cast<float>(value);
            std::memcpy(g.image.data() + offset, &narrow, sizeof narrow);
        } else if (width == 8) {
            std::memcpy(g.image.data() + offset, &value, sizeof value);
        }
    } else {
        fail_nonthrowing(s, "E0862",
                         "static initializer is not constant; use literals, const items, or `const fn` "
                         "calls",
                         init->span);
        return;
    }
}
void Checker::constant(Constant& c) {
    annotations::DeprecationInfo dep_info;
    const bool self_dep =
        unit.source && annotations::ParseLeadingDeprecation(unit.source->m_Text, c.span.m_Start,
                                                              c.span.m_End, dep_info);
    const DeprecatedSuppressGuard dep_guard(self_dep);
    if (functions.contains(c.name)) {
        fail_nonthrowing(s, "E0101", "constant conflicts with function '" + c.name + "'", c.span);
        return;
    }
    c.type = ResolveType(program, unit, c.type, c.span);
    if (aborted()) {
        return;
    }
    if (static_view_literal(c)) {
        // RF1.c (D1029): static read-only data; each use is the literal itself.
        constant_initializer = true;
        expression(c.expr, c.type);
        constant_initializer = false;
        if (aborted()) {
            return;
        }
        if (c.expr->type != c.type) {
            fail_nonthrowing(s, "E0102",
                             "constant '" + c.name + "' has type `" + display_type(c.type) +
                                 "` but its literal is `" + display_type(c.expr->type) + "`",
                             c.expr->span);
            return;
        }
        c.symbol = symbols_.Bind(c.name, c.type, false, c.span);
        symbols_.RecordConstant(c);
        scopes.Current()[c.name].link_name = c.link_name;
        scopes.Current()[c.name].view = &c;
        return;
    }
    if (c.type.contains_ref_struct()) {
        auto diagnostic = diagnostic_rules::error(
            s, diagnostic_rules::storage_global_ref_struct, c.span,
            "a ref struct cannot be stored in a global" + BorrowedInstanceNote(program, c.type),
            "declare-global", "Store an owned value and borrow it locally when needed.");
        diagnostic.m_Facts->m_Place = c.name;
        record_stop(s, std::move(diagnostic));
        return;
    } else if (c.type.contains_borrow()) {
        auto diagnostic = diagnostic_rules::error(
            s, diagnostic_rules::storage_global_borrow, c.span,
            "borrowed references cannot be stored in globals", "declare-global",
            "Store an owned value and borrow it locally when needed.");
        diagnostic.m_Facts->m_Place = c.name;
        record_stop(s, std::move(diagnostic));
        return;
    }
    // PF1.c (P-007): an array / struct literal of constants, checked late (struct fields
    // resolved); each use is a copy of the checked tree (composite_use).
    if (c.late && (composite_constant(c) || c.expr->kind == Expr::Name) &&
        (c.type.form == Type::Array || c.type.form == Type::Optional ||
         (c.type.form == Type::Named && c.type.bits() == 0))) {
        constant_initializer = true;
        expression(c.expr, c.type);
        constant_initializer = false;
        if (aborted()) {
            return;
        }
        if (!composite_constant(c)) { // `const B: S = A` with A no composite constant
            fail_nonthrowing(s, "E0901",
                             "constant requires a scalar constant expression; a composite constant "
                             "needs an array / struct literal",
                             c.span);
            return;
        }
        if (const Expr* bad = non_constant_element(*c.expr)) {
            fail_nonthrowing(s, "E0901",
                             "composite constant element is not a constant; use literals, const "
                             "items and array / struct literals of them",
                             bad->span);
            return;
        }
        c.symbol = symbols_.Bind(c.name, c.type, false, c.span);
        symbols_.RecordConstant(c);
        scopes.Current()[c.name].link_name = c.link_name;
        scopes.Current()[c.name].composite = &c;
        return;
    }
    // L-7 slice 4b: a struct / array constant a const fn computes becomes the same checked
    // literal tree a PF1.c composite constant holds (each use copies it, importers too).
    if (call_names.contains(c.name) &&
        (c.type.form == Type::Array || c.type.form == Type::Optional ||
         (c.type.form == Type::Named && c.type.bits() == 0))) {
        expression(c.expr, c.type);
        if (aborted()) {
            return;
        }
        const auto hooks = const_generics();
        const auto outcome = const_eval::expression(
            *c.expr, [&](const Expr& call) { return const_callee(call, false); }, &hooks);
        if (!outcome.error.empty()) {
            fail_nonthrowing(s, "E0835", "constant '" + c.name + "': " + outcome.error,
                             outcome.at.m_End > outcome.at.m_Start ? outcome.at : c.expr->span);
            return;
        }
        if (!outcome.full) {
            fail_nonthrowing(s, "E0901",
                             "constant '" + c.name +
                                 "': a const fn result holds a value no constant "
                                 "can (scalars, structs and arrays of them)",
                             c.expr->span);
            return;
        }
        c.expr = constant_tree(*outcome.full, c.type, c.expr->span);
        if (const Expr* bad = non_constant_element(*c.expr)) {
            fail_nonthrowing(s, "E0901",
                             "constant '" + c.name +
                                 "': a const fn result holds a value no constant "
                                 "can (scalars, structs and arrays of them)",
                             bad->span);
            return;
        }
        c.symbol = symbols_.Bind(c.name, c.type, false, c.span);
        symbols_.RecordConstant(c);
        scopes.Current()[c.name].link_name = c.link_name;
        scopes.Current()[c.name].composite = &c;
        return;
    }
    // Other composite values (a heap `new`, a literal inside a scalar expression) stay
    // unsupported in constants.
    if (c.type.form != Type::Named || c.type.bits() == 0 ||
        (composite_value(*c.expr) && !holds_layout_query(*c.expr) &&
         !call_names.contains(c.name))) { // L-7 s4b: `sum([1, 2])` runs in the Machine
        fail_nonthrowing(s, "E0901",
                         "constant requires a scalar constant expression; composite constants are "
                         "not implemented",
                         c.span);
        return;
    }
    // L-7 slice 3: an initializer calling a const fn checks as ordinary code (its calls
    // resolve), then the interpreter runs it.
    const bool calls = call_names.contains(c.name);
    constant_initializer = !calls;
    expression(c.expr, c.type);
    constant_initializer = false;
    if (aborted()) {
        return;
    }
    if (calls) {
        run_const_calls(c.expr, "constant '" + c.name + "'", true);
        if (aborted()) {
            return;
        }
    }
    if (!c.expr->constant && !c.expr->floating_constant) {
        fail_nonthrowing(s, "E0901",
                         "constant requires a scalar constant expression; function evaluation is not "
                         "implemented",
                         c.span);
        return;
    }
    c.symbol = symbols_.Bind(c.name, c.type, false, c.span, c.expr->constant, c.expr->floating_constant);
    symbols_.RecordConstant(c);
    scopes.Current()[c.name].link_name = c.link_name;
}

}  // namespace Agni
