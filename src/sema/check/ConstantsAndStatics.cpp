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
    if (e.m_Kind != Expr::Kind::Call || e.m_Args.size() != 1 || !e.m_Args[0] ||
        e.m_Args[0]->m_Kind != Expr::Kind::ArrayLiteral) {
        return false;
    }
    const auto dot = e.m_Text.find('.');
    if (dot == std::string::npos) {
        return false;
    }
    const std::string_view member = std::string_view(e.m_Text).substr(dot + 1);
    return Type{e.m_Text.substr(0, dot)}.Integer() &&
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
            for (const auto& byte : e.m_Args[0]->m_Args) {
                if (byte) {
                    pending.push_back(byte.Get());
                }
            }
            continue;
        }
        switch (e.m_Kind) {
        case Expr::Kind::Initializer:
        case Expr::Kind::Variant:
        case Expr::Kind::New:
        case Expr::Kind::ArrayLiteral:
        case Expr::Kind::ArrayRepeat:
            return true;
        default:
            break;
        }
        for (const auto& arg : e.m_Args) {
            if (arg) {
                pending.push_back(arg.Get());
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
        for (auto& c : module.m_Constants) {
            if (!c.m_Placeholder && !c.m_Poisoned && !call_names.contains(c.m_Name) &&
                holds_const_call(*c.m_Expr)) {
                call_names.insert(c.m_Name);
                grew = true;
            }
        }
    }
    for (auto& c : module.m_Constants) {
        // L-7 slice 3: a call to a `const fn` runs once that fn's body is checked: the
        // constant waits for the body pass (run(), const fns first).
        if (call_names.contains(c.m_Name)) {
            call_constants.push_back(&c);
            continue;
        }
        // D671: a layout query needs struct fields resolved: checked after signatures.
        // PF1.c: a composite literal needs struct fields resolved too, and so does a
        // struct / array constant naming one (`up: Vec3 = UP`, in any order).
        if (!c.m_Placeholder && !c.m_Poisoned &&
            (holds_layout_query(*c.m_Expr) || CompositeConstant(c) ||
             (c.m_Expr->m_Kind == Expr::Kind::Name &&
              (c.m_Type.m_Form == Type::Form::Array ||
               (c.m_Type.m_Form == Type::Form::Named && c.m_Type.Bits() == 0))))) {
            late_constants.push_back(&c);
            late_names.insert(c.m_Name);
            c.m_Late = true;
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
    if (!c.m_Placeholder &&
        (c.m_Poisoned || recover_nonthrowing(s, [&] { constant(c); }))) {
        clear_hint_cache();
        return;
    }
    clear_hint_cache();
    // Still bound, so uses abort silently instead of reporting an unknown name.
    c.m_Poisoned = true;
    constant_initializer = false;
    if (!scopes.Current().contains(c.m_Name)) {
        scopes.Current()[c.m_Name] = {c.m_Type, -1, false, {}, {}, c.m_LinkName, true};
    }
}
bool Checker::holds_const_call(const Expr& e) {
    if (e.m_Kind == Expr::Kind::MethodCall && e.m_Text == "raw") {
        return true;
    }
    if (e.m_Kind == Expr::Kind::Call && !scopes.HasLocalRoot(e.m_Text)) {
        if (e.m_Text.ends_with(".raw") || e.m_Text.ends_with(".from_raw")) {
            return true;
        }
        if (const auto m = memory_intrinsic_name(e.m_Text); m && *m == "type_id") {
            return true;
        }
        if (const auto mb = meta_builtin_name(e.m_Text);
            mb && (*mb == "of" || *mb == "annotation" || *mb == "has_annotation")) {
            return true;
        }
        if (const auto found = functions.find(e.m_Text);
            found != functions.end() && found->second->m_ConstFn) {
            return true;
        }
        if (const auto selected = FindModuleMember(program, unit, e.m_Text);
            selected && selected->first != &module) {
            for (const auto& f : selected->first->m_Functions) {
                if (f.m_Name == selected->second && f.m_ConstFn) {
                    return true;
                }
            }
        }
    }
    // A dotted name reads a member of its first segment (`K.attrs[0]`).
    if (e.m_Kind == Expr::Kind::Name && call_names.contains(e.m_Text.substr(0, e.m_Text.find('.')))) {
        return true;
    }
    return std::any_of(e.m_Args.begin(), e.m_Args.end(),
                       [&](const E& arg) { return arg && holds_const_call(*arg); });
}
const Function* Checker::const_callee(const Expr& call, bool any) const {
    return const_callee_of(program, call, any);
}
// Runs a checked constant expression that did not fold through `const fn` calls; an
// evaluation failure is E0835 naming `what` (the constant context).
// `always`: a call constant reading another one's parts (`K.f + 1`) runs with no call.
void Checker::run_const_calls(E& e, const std::string& what, bool always) {
    if (e->m_Constant || e->m_FloatingConstant || (!always && !calls_const_fn(*e))) {
        return;
    }
    const auto hooks = const_generics();
    const auto outcome = const_eval::expression(
        *e, [&](const Expr& call) { return const_callee(call, false); }, &hooks);
    if (!outcome.error.empty()) {
        fail_nonthrowing(s, "E0835", what + ": " + outcome.error,
                         outcome.at.m_End > outcome.at.m_Start ? outcome.at : e->m_Span);
        return;
    }
    if (outcome.value && e->m_Type.m_Form == Type::Form::Named &&
        (e->m_Type.Integer() || e->m_Type.m_Name == "bool")) {
        e->m_Constant = *outcome.value;
    } else if (outcome.value && e->m_Type.m_Form == Type::Form::Named && e->m_Type.Floating()) {
        e->m_FloatingConstant = const_eval::float_value(*outcome.value); // L-7 slice 4
    }
}
const_eval::Generics Checker::const_generics() {
    return ConstGenericsOf(program, layout_types, module.m_Name);
}
bool Checker::calls_const_fn(const Expr& e) const {
    return const_callee(e, true) ||
           std::any_of(e.m_Args.begin(), e.m_Args.end(),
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
                         "const fn '" + f.m_Name + "' uses " + refused->second +
                             ", which cannot run at compile time",
                         refused->first);
        return;
    }
    f.m_ConstReady = true;
}
// Source names a tree calls / reads (unchecked: by spelling, shadowing over-approximates).
void Checker::spelled(const Expr& e, std::vector<std::string>& calls,
                    std::vector<std::string>& names) {
    // A dotted name (`K.f`) depends on its first segment.
    (e.m_Kind == Expr::Kind::Call ? calls : names)
        .push_back(e.m_Kind == Expr::Kind::Call ? e.m_Text : e.m_Text.substr(0, e.m_Text.find('.')));
    for (const auto& arg : e.m_Args) {
        if (arg) {
            spelled(*arg, calls, names);
        }
    }
}
void Checker::spelled(const Stmt& st, std::vector<std::string>& calls,
                    std::vector<std::string>& names) {
    for (const E* e : {&st.m_Expr, &st.m_Condition, &st.m_Place}) {
        if (*e) {
            spelled(**e, calls, names);
        }
    }
    for (const auto& child : st.m_Statements) {
        spelled(*child, calls, names);
    }
    for (const S* child : {&st.m_Body, &st.m_Otherwise, &st.m_Init, &st.m_Increment}) {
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
        by_name[f->m_Name] = f;
        if (f->m_Body) {
            spelled(*f->m_Body, fn_uses[f].calls, fn_uses[f].names);
        }
    }
    std::vector<Constant*> constants = std::exchange(call_constants, {});
    std::unordered_map<const Constant*, Uses> constant_uses;
    for (Constant* c : constants) {
        spelled(*c->m_Expr, constant_uses[c].calls, constant_uses[c].names);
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
                waiting.erase(c->m_Name);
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
    const auto selected = FindModuleMember(program, unit, e.m_Text);
    if (!selected || selected->first == &module || !selected->first->m_ConstantIndex) {
        return false;
    }
    const Constant* found =
        LookupConstantOrAbort(*selected->first, selected->second);
    return found && found->m_Late;
}
bool Checker::holds_layout_query(const Expr& e) {
    if (LayoutQueryName(program, unit, e) || meta_builtin_name(e.m_Text) == "has_hidden" ||
        (e.m_Kind == Expr::Kind::Name &&
         (late_names.contains(e.m_Text) || names_imported_late_constant(e)))) {
        return true;
    }
    return std::any_of(e.m_Args.begin(), e.m_Args.end(),
                       [&](const E& arg) { return arg && holds_layout_query(*arg); });
}
// HX1.5 (L621): every constant fits the representation at the declaration (E0501), used
// or not (an unused `big = 300` on u8 passed before; uses check the same literal).
void Checker::c_enum_ranges(const Structure& d) {
    for (const auto& member : d.m_CEnumMembers) {
        auto literal = c_enum_literal(member, member.m_Span);
        expression(literal, d.m_Fields[0].m_Type);
        if (aborted()) {
            return;
        }
    }
}
E Checker::clone_parsed_expr(const Expr& src) {
    auto copy = Agni::MakeExpr();
    copy->m_Kind = src.m_Kind;
    copy->m_Span = src.m_Span;
    copy->m_Text = src.m_Text;
    copy->m_Literal = src.m_Literal;
    copy->m_CastType = src.m_CastType;
    copy->m_TypeArgs = src.m_TypeArgs;
    copy->m_TypeArgsOnType = src.m_TypeArgsOnType;
    copy->m_ModuleSegments = src.m_ModuleSegments;
    copy->m_Args.reserve(src.m_Args.size());
    for (const auto& arg : src.m_Args) {
        copy->m_Args.push_back(arg ? clone_parsed_expr(*arg) : nullptr);
    }
    return copy;
}
void Checker::backed_enum_ranges(Enumeration& en) {
    const Type& repr = *en.m_ReprType;
    const Wide lo = Minimum(repr), hi = Maximum(repr);
    Wide next = 0;
    bool overflowed = false;
    std::map<Wide, size_t> seen;
    for (size_t i = 0; i < en.m_Variants.size(); ++i) {
        Variant& variant = en.m_Variants[i];
        Wide val = 0;
        if (variant.m_Discriminant) {
            E disc = clone_parsed_expr(*variant.m_Discriminant);
            {
                const Unwind restore(*this);
                constant_initializer = true;
                expression(disc, repr);
            }
            if (aborted()) {
                return;
            }
            if (!disc->m_Constant) {
                fail_nonthrowing(s, "E0501",
                                 "enum discriminant for '" + en.m_Name + "." + variant.m_Name +
                                     "' must be a constant integer expression",
                                 disc->m_Span);
                return;
            }
            val = *disc->m_Constant;
            if (val < lo || val > hi) {
                fail_nonthrowing(s, "E0501",
                                 "enum discriminant " + WideDecimal(val) + " for '" + en.m_Name +
                                     "." + variant.m_Name + "' is outside range of '" +
                                     display_type(repr) + "'",
                                 disc->m_Span);
                return;
            }
        } else {
            if (overflowed) {
                fail_nonthrowing(s, "E0501",
                                 "enum discriminant for '" + en.m_Name + "." + variant.m_Name +
                                     "' overflows backing type '" + display_type(repr) + "'",
                                 variant.m_Span);
                return;
            }
            val = next;
        }
        const auto [it, inserted] = seen.emplace(val, i);
        if (!inserted) {
            Diagnostic diag{
                "E0101",
                "duplicate discriminant value " + WideDecimal(val) + " for variant '" +
                    variant.m_Name + "' in enum '" + en.m_Name + "'",
                variant.m_Span,
                s.Locate(variant.m_Span),
            };
            diag.m_Related.push_back({s.Locate(en.m_Variants[it->second].m_Span),
                                    "variant '" + en.m_Variants[it->second].m_Name +
                                        "' already uses " + WideDecimal(val)});
            record_stop(s, std::move(diag));
            return;
        }
        variant.m_DiscriminantValue = val;
        variant.m_HasDiscriminant = true;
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
        pending_names.insert(c->m_Name);
    }
    std::vector<Constant*> pending = late_constants;
    while (!pending.empty()) {
        std::vector<Constant*> blocked;
        for (Constant* c : pending) {
            if (names_pending(*c->m_Expr, pending_names, c->m_Name)) {
                blocked.push_back(c);
                continue;
            }
            check_constant(*c);
            if (aborted()) {
                return;
            }
            pending_names.erase(c->m_Name);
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
    if (e.m_Kind == Expr::Kind::Name && e.m_Text != self && pending.contains(e.m_Text)) {
        return true;
    }
    return std::any_of(e.m_Args.begin(), e.m_Args.end(),
                       [&](const E& arg) { return arg && names_pending(*arg, pending, self); });
}
// H4.3 (spec 12 rule 8, history.md#memory-model F): T must be Share and the initializer
// constant (E0862). Fills what lowering emits: the byte image (empty = all zero: .bss), size,
// alignment (`@layout::align` raises it) and placement (an InteriorMut inside = writable).
void Checker::static_value(GlobalDeclaration& g) {
    const DeprecatedSuppressGuard dep_guard(FindDeprecation(g.m_Annotations).has_value());
    // R8.5: a `thread_local static` is never shared (each thread has its own copy), but no
    // thread-exit destructor runs, so its type has no cleanup.
    if (g.m_PerThread && g.m_Type.NeedsCleanup()) {
        fail_nonthrowing(s, "E0862",
                         "thread_local static type '" + display_type(g.m_Type) +
                             "' needs cleanup; no destructor runs at thread exit",
                         g.m_Span);
        return;
    }
    if (!g.m_PerThread && !MarkerType(program, g.m_Type, true)) {
        fail_nonthrowing(s, "E0862",
                         "static type '" + display_type(g.m_Type) + "' is not Share" +
                             MarkerFailureTail(program, g.m_Type, true) +
                             "; wrap the state in a synchronized type (`Atomic`, `Mutex`)",
                         g.m_Span);
        return;
    }
    lowering::IrTypes types;
    std::set<std::string> open;
    const auto laid = CheckedIrShape(types, program, g.m_Type, open);
    if (!laid) {
        fail_nonthrowing(s, "E0862",
                         "static type '" + display_type(g.m_Type) + "' has no fixed layout", g.m_Span);
        return;
    }
    g.m_Size = types.alloc_size(*laid);
    g.m_Align = std::max<uint64_t>(types.alignment(*laid), 1);
    for (const auto& a : g.m_Annotations) {
        if (a.m_Space == "layout" && a.m_Name == "align" && a.m_Number) {
            g.m_Align = std::max<uint64_t>(g.m_Align, *a.m_Number);
        }
    }
    g.m_Writable = g.m_Type.m_Traits && g.m_Type.m_Traits->m_Interior;
    g.m_Image.assign(g.m_Size, '\0');
    static_image(g.m_Initializer, g.m_Type, 0, g);
    if (aborted()) {
        return;
    }
    if (std::ranges::all_of(g.m_Image, [](char byte) { return byte == 0; })) {
        g.m_Image.clear();
    }
}
// Returns the static aggregate form if `init` is an array / literal / optional / enum
// constructor (every sub-value folded into `g.image` at `offset`), else false.
bool Checker::static_aggregate(E& init, const Type& type, uint64_t offset, GlobalDeclaration& g,
                      bool check_privacy) {
    lowering::IrTypes types;
    std::set<std::string> open;
    if ((init->m_Kind == Expr::Kind::ArrayLiteral || init->m_Kind == Expr::Kind::ArrayRepeat) &&
        type.m_Form == Type::Form::Array && type.m_Element && type.m_Length != Type::k_Unsized) {
        const auto element = CheckedIrShape(types, program, *type.m_Element, open);
        const uint64_t width = element ? types.alloc_size(*element) : 0;
        if (init->m_Kind == Expr::Kind::ArrayLiteral) {
            if (init->m_Args.size() != type.m_Length) {
                fail_nonthrowing(s, "E0102",
                                 "array literal has " + std::to_string(init->m_Args.size()) +
                                     " elements; expected " + std::to_string(type.m_Length),
                                 init->m_Span);
                return false;
            }
            for (size_t i = 0; i < init->m_Args.size(); ++i) {
                static_image(init->m_Args[i], *type.m_Element, offset + i * width, g);
                if (aborted()) {
                    return false;
                }
            }
        } else {
            const LocalNames locals = LocalBindingNames(scopes);
            const auto count = FoldLength(program, unit, *init->m_Count, &locals);
            if (aborted()) {
                return false;
            }
            if (count != type.m_Length) {
                fail_nonthrowing(s, "E0102",
                                 "repeat literal count must equal the array length " +
                                     std::to_string(type.m_Length),
                                 init->m_Count->m_Span);
                return false;
            }
            static_image(init->m_Args[0], *type.m_Element, offset, g);
            if (aborted()) {
                return false;
            }
            for (uint64_t i = 1; i < type.m_Length && width > 0; ++i) {
                std::memcpy(g.m_Image.data() + offset + i * width, g.m_Image.data() + offset,
                            width);
            }
        }
        return true;
    }
    if (init->m_Kind == Expr::Kind::Null && type.m_Form == Type::Form::Optional) {
        return true;
    }
    if (init->m_Kind == Expr::Kind::Present && type.m_Form == Type::Form::Optional && type.m_Element &&
        !init->m_Args.empty()) {
        if (type.NullNiche()) {
            static_image(init->m_Args[0], *type.m_Element, offset, g);
            return !aborted();
        }
        const auto laid = CheckedIrShape(types, program, type, open);
        if (!laid) {
            return false;
        }
        g.m_Image[offset] = 1;
        static_image(init->m_Args[0], *type.m_Element,
                     offset + require_field_offset(types, *laid, {1}), g);
        return !aborted();
    }
    if (init->m_Kind == Expr::Kind::Variant && type.m_Form == Type::Form::Named && program.m_Enumerations) {
        const auto found = program.m_Enumerations->find(type.m_Name);
        if (found != program.m_Enumerations->end() && init->m_Symbol >= 0 &&
            static_cast<size_t>(init->m_Symbol) < found->second->m_Variants.size()) {
            const auto& en = *found->second;
            const size_t vi = static_cast<size_t>(init->m_Symbol);
            const auto laid = CheckedIrShape(types, program, type, open);
            if (!laid) {
                return false;
            }
            if (en.m_ReprType) {
                const uint64_t width = types.alloc_size(*laid);
                const Wide val = en.m_Variants[vi].m_HasDiscriminant
                                     ? en.m_Variants[vi].m_DiscriminantValue
                                     : static_cast<Wide>(vi);
                for (uint64_t b = 0; b < width && b < 32; ++b) {
                    g.m_Image[offset + b] =
                        static_cast<char>(static_cast<unsigned>(val >> (8 * b)) & 0xFFU);
                }
                return true;
            }
            for (uint64_t b = 0; b < 4; ++b) {
                g.m_Image[offset + b] =
                    static_cast<char>((static_cast<uint32_t>(vi) >> (8 * b)) & 0xFFU);
            }
            const auto& fields = en.m_Variants[vi].m_Fields;
            for (size_t i = 0; i < init->m_Args.size() && i < fields.size(); ++i) {
                static_image(init->m_Args[i], fields[i].m_Type,
                             offset + require_field_offset(types, *laid, {1 + vi, i}), g);
                if (aborted()) {
                    return false;
                }
            }
            return true;
        }
    }
    if (type.m_Form != Type::Form::Named || init->m_Kind != Expr::Kind::Initializer) {
        return false;
    }
    const auto found = program.m_Structures->find(type.m_Name);
    if (found == program.m_Structures->end() || found->second->m_CUnion) {
        return false;
    }
    const Structure& record = *found->second;
    const Structure& own = record.m_InstanceOf ? *record.m_InstanceOf : record;
    const auto cut = init->m_Text.find_last_of(".:");
    const std::string spelled =
        (cut == std::string::npos ? init->m_Text : init->m_Text.substr(cut + 1));
    if (spelled.substr(0, spelled.find('<')) != own.m_Name) {
        return false;
    }
    const auto laid = CheckedIrShape(types, program, type, open);
    const auto field_at = [&](std::string_view name) {
        for (size_t i = 0; i < record.m_Fields.size(); ++i) {
            if (record.m_Fields[i].m_Name == name) {
                return i;
            }
        }
        return record.m_Fields.size();
    };
    std::vector<bool> given(record.m_Fields.size(), false);
    for (size_t i = 0; i < init->m_FieldNames.size(); ++i) {
        const auto& name = init->m_FieldNames[i];
        const size_t at = field_at(name);
        if (at == record.m_Fields.size()) {
            fail_nonthrowing(s, "E0102",
                             "struct '" + own.m_Name + "' has no field '" + name +
                                 "' to initialize here",
                             init->m_Args[i]->m_Span);
            return false;
        }
        if (given[at]) {
            fail_nonthrowing(s, "E0101",
                             "duplicate field '" + name + "' in '" + own.m_Name + "' initializer",
                             init->m_Args[i]->m_Span);
            return false;
        }
        if (check_privacy &&
            (!record.m_Fields[at].m_PublicSymbol ||
             PackageHidden(program, unit, record.m_Fields[at], own.m_ModuleName)) &&
            own.m_ModuleName != unit.m_Module.m_Name) {
            fail_nonthrowing(s, "E0111", "field '" + name + "' of '" + own.m_Name + "' is private",
                             init->m_Args[i]->m_Span);
            return false;
        }
        given[at] = true;
        static_image(init->m_Args[i], record.m_Fields[at].m_Type,
                     offset + require_field_offset(types, *laid, {at}), g);
        if (aborted()) {
            return false;
        }
    }
    for (size_t i = 0; i < given.size(); ++i) {
        if (given[i]) {
            continue;
        }
        auto value = field_default(own, i, init->m_Span);
        if (aborted()) {
            return false;
        }
        if (value) { // RF1.a
            static_image(value, record.m_Fields[i].m_Type,
                         offset + require_field_offset(types, *laid, {i}), g);
            if (aborted()) {
                return false;
            }
            continue;
        }
        fail_nonthrowing(s, "E0102",
                         "missing field '" + record.m_Fields[i].m_Name + "' in initializer",
                         init->m_Span);
        return false;
    }
    return true;
}
// RF1.a (spec section 9): field `index` of `structure` has a default -> a Name expression
// reading its hidden constant (checked in the struct's own module), else nullptr.
E Checker::field_default(const Structure& structure, size_t index, Span span) {
    const Structure& own = structure.m_InstanceOf ? *structure.m_InstanceOf : structure;
    if (index >= own.m_Fields.size() || !own.m_Fields[index].m_HasDefault) {
        return nullptr;
    }
    const auto name = DefaultConstantName(own.m_Name, own.m_Fields[index].m_Name);
    for (auto& candidate : program.m_Units) {
        if (candidate->m_Module.m_Name != own.m_ModuleName) {
            continue;
        }
        const Constant* found = LookupConstantOrAbort(candidate->m_Module, name);
        if (!found) {
            return nullptr;
        }
        if (found->m_Poisoned) {
            record_poisoned();
            return nullptr;
        }
        auto e = make_expr();
        e->m_Kind = Expr::Kind::Name;
        e->m_Text = name;
        e->m_Span = span;
        if (StaticViewLiteral(*found)) {
            view_constant_use(*e, *found); // `name: StringView = "x"` in a ref struct
            return e;
        }
        if (CompositeConstant(*found)) {
            return composite_use(*found->m_Expr, span); // PF1.c: `m: f32[4] = [0.0; 4]`
        }
        e->m_Type = found->m_Type;
        e->m_Symbol = found->m_Symbol;
        e->m_Constant = found->m_Expr->m_Constant;
        e->m_FloatingConstant = found->m_Expr->m_FloatingConstant;
        e->m_LinkName = found->m_LinkName;
        e->m_IsPlace = true;
        return e;
    }
    return nullptr;
}
// RF1.c (D1029): a use of a static view constant becomes its literal (a static-text loan in
// the borrow checker, the shared text global in lowering).
void Checker::view_constant_use(Expr& e, const Constant& c) {
    const Expr& literal = *c.m_Expr;
    e.m_Kind = Expr::Kind::Integer;
    e.m_Literal = literal.m_Literal;
    e.m_Text = literal.m_Text;
    e.m_Args.clear();
    if (literal.m_Literal == Expr::Literal::DirEntries) {
        e.m_Args.reserve(literal.m_Args.size());
        for (const auto& arg : literal.m_Args) {
            e.m_Args.push_back(clone_constant_expr(*arg, e.m_Span));
        }
    }
    e.m_EmbedPending = literal.m_EmbedPending;
    e.m_Type = c.m_Type;
    e.m_ModuleSegments = 0;
    e.m_Symbol = -1;
    e.m_LinkName.Clear();
    e.m_Constant.Reset();
    e.m_FloatingConstant.reset();
    e.m_IsPlace = false;
    e.m_MutablePlace = false;
}
// PF1.c (P-007): the first element of a checked composite constant that is not a folded
// scalar, `none` or a nested array / struct / enum literal of them; nullptr = all constant.
const Expr* Checker::non_constant_element(const Expr& e) {
    if (e.m_Constant || e.m_FloatingConstant || e.m_Kind == Expr::Kind::Null ||
        (e.m_Kind == Expr::Kind::Integer && e.m_Literal == Expr::Literal::Text && e.m_Type.StringView())) {
        return nullptr;
    }
    switch (e.m_Kind) {
    case Expr::Kind::ArrayLiteral:
    case Expr::Kind::ArrayRepeat:
    case Expr::Kind::Initializer:
    case Expr::Kind::Variant:
    case Expr::Kind::Present:
        for (const auto& arg : e.m_Args) {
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
    e->m_Span = span;
    e->m_Type = type;
    const auto leaf_bad = [&] {
        e->m_Kind = Expr::Kind::Name;
        return std::move(e);
    };
    if (type.m_Form == Type::Form::Named && type.Character()) {
        e->m_Kind = Expr::Kind::Integer;
        e->m_Literal = Expr::Literal::Char;
        e->m_Constant = v.bits;
        e->m_Text = WideDecimal(v.bits);
        return e;
    }
    if (type.m_Form == Type::Form::Named && type.StringView() && v.text) {
        e->m_Kind = Expr::Kind::Integer;
        e->m_Literal = Expr::Literal::Text;
        e->m_Text = *v.text;
        return e;
    }
    if (type.m_Form == Type::Form::Named && (type.Integer() || type.m_Name == "bool")) {
        e->m_Kind = type.m_Name == "bool" ? Expr::Kind::Boolean : Expr::Kind::Integer;
        e->m_Literal = Expr::Literal::Number;
        e->m_Constant = v.bits;
        e->m_Text = type.m_Name == "bool" ? (v.bits != 0 ? "true" : "false")
                                      : WideDecimal(v.bits); // u64 / i128 / u128 too
        return e;
    }
    if (type.m_Form == Type::Form::Named && type.Floating()) {
        e->m_Kind = Expr::Kind::Float;
        e->m_Literal = Expr::Literal::Number;
        e->m_FloatingConstant = const_eval::float_value(v.bits);
        e->m_Text = std::to_string(*e->m_FloatingConstant);
        return e;
    }
    if (type.m_Form == Type::Form::Optional && type.m_Element) {
        if (v.bits == 0) {
            e->m_Kind = Expr::Kind::Null;
            return e;
        }
        if (v.parts.size() != 1) {
            return leaf_bad();
        }
        e->m_Kind = Expr::Kind::Present;
        e->m_Args.push_back(constant_tree(v.parts[0], *type.m_Element, span));
        return e;
    }
    if (type.m_Form == Type::Form::Array && type.m_Element) {
        if (v.parts.size() != type.m_Length) {
            return leaf_bad();
        }
        e->m_Kind = Expr::Kind::ArrayLiteral;
        for (const auto& part : v.parts) {
            e->m_Args.push_back(constant_tree(part, *type.m_Element, span));
        }
        return e;
    }
    // RF2.d.6 (D1098): an enum value (tag in bits, payload fields in parts) is a Variant.
    if (type.m_Form == Type::Form::Named) {
        if (const auto enumeration = program.m_Enumerations->find(type.m_Name);
            enumeration != program.m_Enumerations->end()) {
            const auto& variants = enumeration->second->m_Variants;
            if (v.bits < 0 || v.bits >= static_cast<Wide>(variants.size())) {
                return leaf_bad();
            }
            const Variant& variant = variants[static_cast<size_t>(v.bits)];
            if (v.parts.size() != variant.m_Fields.size()) {
                return leaf_bad();
            }
            e->m_Kind = Expr::Kind::Variant;
            e->m_Symbol = static_cast<int>(v.bits);
            e->m_Text = type.m_Name.Str() + "." + variant.m_Name;
            for (size_t i = 0; i < v.parts.size(); ++i) {
                e->m_FieldNames.push_back(variant.m_Fields[i].m_Name);
                e->m_FieldIndices.push_back(i);
                e->m_Args.push_back(constant_tree(v.parts[i], variant.m_Fields[i].m_Type, span));
            }
            return e;
        }
    }
    const auto found = type.m_Form == Type::Form::Named ? program.m_Structures->find(type.m_Name)
                                                : program.m_Structures->end();
    if (found == program.m_Structures->end() || found->second->m_CUnion ||
        v.parts.size() != found->second->m_Fields.size()) {
        return leaf_bad();
    }
    e->m_Kind = Expr::Kind::Initializer;
    e->m_Text = type.m_Name.Str();
    for (size_t i = 0; i < v.parts.size(); ++i) {
        const Field& f = found->second->m_Fields[i];
        e->m_FieldNames.push_back(f.m_Name);
        e->m_FieldIndices.push_back(i);
        e->m_Args.push_back(constant_tree(v.parts[i], f.m_Type, span));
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
    if (offset + width > g.m_Image.size()) {
        fail_nonthrowing(s, "E0862", "static initializer does not fit its type", span);
        return;
    }
    if (type.m_Form == Type::Form::Named &&
        (type.Integer() || type.Character() || type.m_Name == "bool")) {
        for (uint64_t b = 0; b < width && b < 32; ++b) {
            g.m_Image[offset + b] =
                static_cast<char>(static_cast<unsigned>(v.bits >> (8 * b)) & 0xFFU);
        }
        return;
    }
    if (type.m_Form == Type::Form::Named && type.Floating()) {
        if (width == 4) {
            const auto narrow = static_cast<float>(const_eval::float_value(v.bits));
            std::memcpy(g.m_Image.data() + offset, &narrow, sizeof narrow);
        } else if (width == 8) {
            const double wide = const_eval::float_value(v.bits);
            std::memcpy(g.m_Image.data() + offset, &wide, sizeof wide);
        }
        return;
    }
    if ((type.Pointer() || type.FnPointer()) && v.bits == 0) {
        return;
    }
    if (type.m_Form == Type::Form::Optional && type.m_Element) {
        if (v.bits == 0) {
            return;
        }
        if (v.parts.size() == 1) {
            if (!type.NullNiche()) {
                g.m_Image[offset] = 1;
            }
            const uint64_t payload_off =
                type.NullNiche() ? 0 : require_field_offset(types, *laid, {1});
            static_const_value(v.parts[0], *type.m_Element, offset + payload_off, g, span);
            return;
        }
    }
    if (type.m_Form == Type::Form::Array && type.m_Element && type.m_Length != Type::k_Unsized) {
        const auto elem = CheckedIrShape(types, program, *type.m_Element, open);
        const uint64_t elem_width = elem ? types.alloc_size(*elem) : 0;
        for (size_t i = 0; i < v.parts.size() && i < type.m_Length; ++i) {
            static_const_value(v.parts[i], *type.m_Element, offset + i * elem_width, g, span);
            if (aborted()) {
                return;
            }
        }
        return;
    }
    if (type.m_Form == Type::Form::Named && program.m_Enumerations) {
        if (const auto found = program.m_Enumerations->find(type.m_Name);
            found != program.m_Enumerations->end() && v.bits >= 0 &&
            static_cast<size_t>(v.bits) < found->second->m_Variants.size()) {
            const auto& en = *found->second;
            const size_t vi = static_cast<size_t>(v.bits);
            if (en.m_ReprType) {
                const Wide val = en.m_Variants[vi].m_HasDiscriminant
                                     ? en.m_Variants[vi].m_DiscriminantValue
                                     : static_cast<Wide>(vi);
                for (uint64_t b = 0; b < width && b < 32; ++b) {
                    g.m_Image[offset + b] =
                        static_cast<char>(static_cast<unsigned>(val >> (8 * b)) & 0xFFU);
                }
                return;
            }
            for (uint64_t b = 0; b < 4; ++b) {
                g.m_Image[offset + b] =
                    static_cast<char>((static_cast<uint32_t>(vi) >> (8 * b)) & 0xFFU);
            }
            const auto& fields = en.m_Variants[vi].m_Fields;
            for (size_t i = 0; i < v.parts.size() && i < fields.size(); ++i) {
                static_const_value(v.parts[i], fields[i].m_Type,
                                   offset + require_field_offset(types, *laid, {1 + vi, i}),
                                   g, span);
                if (aborted()) {
                    return;
                }
            }
            return;
        }
    }
    if (type.m_Form == Type::Form::Named && program.m_Structures) {
        if (const auto found = program.m_Structures->find(type.m_Name);
            found != program.m_Structures->end() && !found->second->m_CUnion &&
            v.parts.size() == found->second->m_Fields.size()) {
            const auto& fields = found->second->m_Fields;
            for (size_t i = 0; i < fields.size(); ++i) {
                static_const_value(v.parts[i], fields[i].m_Type,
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
    if (init->m_Kind == Expr::Kind::Call) {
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
                                 outcome.at.m_End > outcome.at.m_Start ? outcome.at : init->m_Span);
                return;
            }
            if (outcome.full) {
                static_const_value(*outcome.full, type, offset, g, init->m_Span);
                return;
            }
            if (outcome.value) {
                static_const_value(const_eval::Value{*outcome.value}, type, offset, g,
                                   init->m_Span);
                return;
            }
        }
        fail_nonthrowing(s, "E0862",
                         "static initializer is not constant; use literals, const items, or `const fn` "
                         "calls",
                         init->m_Span);
        return;
    }
    if (composite_value(*init)) {
        fail_nonthrowing(s, "E0901",
                         "this static initializer is not implemented yet; use scalars, const items, "
                         "struct / array literals of them, or a `const fn` constructor",
                         init->m_Span);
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
    if (init->m_Kind == Expr::Kind::Null && type.NullNiche()) {
        return; // H4.2c: a niche None is one null (all-zero) word
    }
    lowering::IrTypes types;
    std::set<std::string> open;
    const auto laid = CheckedIrShape(types, program, type, open);
    const uint64_t width = laid ? types.alloc_size(*laid) : 0;
    if (offset + width > g.m_Image.size()) {
        fail_nonthrowing(s, "E0862", "static initializer does not fit its type", init->m_Span);
        return;
    }
    if (init->m_Constant) {
        const Wide value = *init->m_Constant;
        for (uint64_t i = 0; i < width && i < 32; ++i) {
            g.m_Image[offset + i] =
                static_cast<char>(static_cast<unsigned>(value >> (8 * i)) & 0xFFU);
        }
    } else if (init->m_FloatingConstant) {
        const double value = *init->m_FloatingConstant;
        if (width == 4) {
            const auto narrow = static_cast<float>(value);
            std::memcpy(g.m_Image.data() + offset, &narrow, sizeof narrow);
        } else if (width == 8) {
            std::memcpy(g.m_Image.data() + offset, &value, sizeof value);
        }
    } else {
        fail_nonthrowing(s, "E0862",
                         "static initializer is not constant; use literals, const items, or `const fn` "
                         "calls",
                         init->m_Span);
        return;
    }
}
void Checker::constant(Constant& c) {
    Annotations::DeprecationInfo dep_info;
    const bool self_dep =
        unit.m_Source && Annotations::ParseLeadingDeprecation(unit.m_Source->m_Text, c.m_Span.m_Start,
                                                              c.m_Span.m_End, dep_info);
    const DeprecatedSuppressGuard dep_guard(self_dep);
    if (functions.contains(c.m_Name)) {
        fail_nonthrowing(s, "E0101", "constant conflicts with function '" + c.m_Name + "'", c.m_Span);
        return;
    }
    c.m_Type = ResolveType(program, unit, c.m_Type, c.m_Span);
    if (aborted()) {
        return;
    }
    if (StaticViewLiteral(c)) {
        // RF1.c (D1029): static read-only data; each use is the literal itself.
        constant_initializer = true;
        expression(c.m_Expr, c.m_Type);
        constant_initializer = false;
        if (aborted()) {
            return;
        }
        if (c.m_Expr->m_Type != c.m_Type) {
            fail_nonthrowing(s, "E0102",
                             "constant '" + c.m_Name + "' has type `" + display_type(c.m_Type) +
                                 "` but its literal is `" + display_type(c.m_Expr->m_Type) + "`",
                             c.m_Expr->m_Span);
            return;
        }
        c.m_Symbol = symbols_.Bind(c.m_Name, c.m_Type, false, c.m_Span);
        symbols_.RecordConstant(c);
        scopes.Current()[c.m_Name].link_name = c.m_LinkName;
        scopes.Current()[c.m_Name].view = &c;
        return;
    }
    if (c.m_Type.ContainsRefStruct()) {
        auto diagnostic = diagnostic_rules::error(
            s, diagnostic_rules::storage_global_ref_struct, c.m_Span,
            "a ref struct cannot be stored in a global" + BorrowedInstanceNote(program, c.m_Type),
            "declare-global", "Store an owned value and borrow it locally when needed.");
        diagnostic.m_Facts->m_Place = c.m_Name;
        record_stop(s, std::move(diagnostic));
        return;
    } else if (c.m_Type.ContainsBorrow()) {
        auto diagnostic = diagnostic_rules::error(
            s, diagnostic_rules::storage_global_borrow, c.m_Span,
            "borrowed references cannot be stored in globals", "declare-global",
            "Store an owned value and borrow it locally when needed.");
        diagnostic.m_Facts->m_Place = c.m_Name;
        record_stop(s, std::move(diagnostic));
        return;
    }
    // PF1.c (P-007): an array / struct literal of constants, checked late (struct fields
    // resolved); each use is a copy of the checked tree (composite_use).
    if (c.m_Late && (CompositeConstant(c) || c.m_Expr->m_Kind == Expr::Kind::Name) &&
        (c.m_Type.m_Form == Type::Form::Array || c.m_Type.m_Form == Type::Form::Optional ||
         (c.m_Type.m_Form == Type::Form::Named && c.m_Type.Bits() == 0))) {
        constant_initializer = true;
        expression(c.m_Expr, c.m_Type);
        constant_initializer = false;
        if (aborted()) {
            return;
        }
        if (!CompositeConstant(c)) { // `const B: S = A` with A no composite constant
            fail_nonthrowing(s, "E0901",
                             "constant requires a scalar constant expression; a composite constant "
                             "needs an array / struct literal",
                             c.m_Span);
            return;
        }
        if (const Expr* bad = non_constant_element(*c.m_Expr)) {
            fail_nonthrowing(s, "E0901",
                             "composite constant element is not a constant; use literals, const "
                             "items and array / struct literals of them",
                             bad->m_Span);
            return;
        }
        c.m_Symbol = symbols_.Bind(c.m_Name, c.m_Type, false, c.m_Span);
        symbols_.RecordConstant(c);
        scopes.Current()[c.m_Name].link_name = c.m_LinkName;
        scopes.Current()[c.m_Name].composite = &c;
        return;
    }
    // L-7 slice 4b: a struct / array constant a const fn computes becomes the same checked
    // literal tree a PF1.c composite constant holds (each use copies it, importers too).
    if (call_names.contains(c.m_Name) &&
        (c.m_Type.m_Form == Type::Form::Array || c.m_Type.m_Form == Type::Form::Optional ||
         (c.m_Type.m_Form == Type::Form::Named && c.m_Type.Bits() == 0))) {
        expression(c.m_Expr, c.m_Type);
        if (aborted()) {
            return;
        }
        const auto hooks = const_generics();
        const auto outcome = const_eval::expression(
            *c.m_Expr, [&](const Expr& call) { return const_callee(call, false); }, &hooks);
        if (!outcome.error.empty()) {
            fail_nonthrowing(s, "E0835", "constant '" + c.m_Name + "': " + outcome.error,
                             outcome.at.m_End > outcome.at.m_Start ? outcome.at : c.m_Expr->m_Span);
            return;
        }
        if (!outcome.full) {
            fail_nonthrowing(s, "E0901",
                             "constant '" + c.m_Name +
                                 "': a const fn result holds a value no constant "
                                 "can (scalars, structs and arrays of them)",
                             c.m_Expr->m_Span);
            return;
        }
        c.m_Expr = constant_tree(*outcome.full, c.m_Type, c.m_Expr->m_Span);
        if (const Expr* bad = non_constant_element(*c.m_Expr)) {
            fail_nonthrowing(s, "E0901",
                             "constant '" + c.m_Name +
                                 "': a const fn result holds a value no constant "
                                 "can (scalars, structs and arrays of them)",
                             bad->m_Span);
            return;
        }
        c.m_Symbol = symbols_.Bind(c.m_Name, c.m_Type, false, c.m_Span);
        symbols_.RecordConstant(c);
        scopes.Current()[c.m_Name].link_name = c.m_LinkName;
        scopes.Current()[c.m_Name].composite = &c;
        return;
    }
    // Other composite values (a heap `new`, a literal inside a scalar expression) stay
    // unsupported in constants.
    if (c.m_Type.m_Form != Type::Form::Named || c.m_Type.Bits() == 0 ||
        (composite_value(*c.m_Expr) && !holds_layout_query(*c.m_Expr) &&
         !call_names.contains(c.m_Name))) { // L-7 s4b: `sum([1, 2])` runs in the Machine
        fail_nonthrowing(s, "E0901",
                         "constant requires a scalar constant expression; composite constants are "
                         "not implemented",
                         c.m_Span);
        return;
    }
    // L-7 slice 3: an initializer calling a const fn checks as ordinary code (its calls
    // resolve), then the interpreter runs it.
    const bool calls = call_names.contains(c.m_Name);
    constant_initializer = !calls;
    expression(c.m_Expr, c.m_Type);
    constant_initializer = false;
    if (aborted()) {
        return;
    }
    if (calls) {
        run_const_calls(c.m_Expr, "constant '" + c.m_Name + "'", true);
        if (aborted()) {
            return;
        }
    }
    if (!c.m_Expr->m_Constant && !c.m_Expr->m_FloatingConstant) {
        fail_nonthrowing(s, "E0901",
                         "constant requires a scalar constant expression; function evaluation is not "
                         "implemented",
                         c.m_Span);
        return;
    }
    c.m_Symbol = symbols_.Bind(c.m_Name, c.m_Type, false, c.m_Span, c.m_Expr->m_Constant, c.m_Expr->m_FloatingConstant);
    symbols_.RecordConstant(c);
    scopes.Current()[c.m_Name].link_name = c.m_LinkName;
}

}  // namespace Agni
