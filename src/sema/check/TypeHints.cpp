#include "sema/CheckerInternal.hpp"

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

namespace Agni {

namespace {
static E synthesize_caller(Span span, const Type& caller_type, const Function* current_function) {
    auto call = make_expr();
    call->kind = Expr::PointerMethod;
    call->text = "caller_location";
    call->type = caller_type;
    call->span = span;
    call->link_name = current_function ? current_function->name : "<top>";
    call->is_place = false;
    return call;
}
}  // namespace

void Checker::invalidate_hint(const Expr* e) const {
    if (!hint_cache[0].empty()) {
        hint_cache[0].erase(e);
    }
    if (!hint_cache[1].empty()) {
        hint_cache[1].erase(e);
    }
}
void Checker::invalidate_hint_tree(const Expr& e) const {
    invalidate_hint(&e);
    for (const auto& arg : e.args) {
        if (arg) {
            invalidate_hint_tree(*arg);
        }
    }
}
E Checker::make_expr() const {
    auto out = Agni::make_expr();
    // Evict any stale cache entry from a previously freed Expr at this same address.
    invalidate_hint(out.get());
    return out;
}
E Checker::make_caller(Span span, const Type& caller_type) const {
    auto out = synthesize_caller(span, caller_type, current_function);
    invalidate_hint_tree(*out);
    return out;
}
E Checker::clone_constant(const Expr& e, Span span) const {
    auto out = clone_constant_expr(e, span);
    invalidate_hint_tree(*out);
    return out;
}
void Checker::clear_hint_cache() {
    hint_cache[0].clear();
    hint_cache[1].clear();
}
// A generic method's result binds only at the checked call (D468): no hint when it
// mentions the method's parameters.
// A method of a generic struct (D476) whose only generics are the owner's: the receiver's
// instance binds them, so `u.as_mut_ptr().cast<U>()` chains (h2-4a-checks).
std::optional<Type> Checker::method_hint(const Function* f, const std::optional<Type>& receiver,
                                const TypeArguments* type_args) {
    if (!f) {
        return {};
    }
    if (!f->generics.empty() && NeedsSubstitution(f->result)) {
        if (!receiver || f->parameters.empty()) {
            return {};
        }
        size_t method_params = 0;
        for (size_t gi = f->owner_generics; gi < f->generics.size(); ++gi) {
            if (!f->generics[gi].name.starts_with("$Fn")) {
                ++method_params;
            }
        }
        const bool explicit_method_args =
            type_args && !type_args->empty() &&
            (type_args->size() == method_params ||
             type_args->size() == f->generics.size() - f->owner_generics);
        if (f->generics.size() != f->owner_generics && !explicit_method_args) {
            return {};
        }
        Type pattern = f->parameters[0].type, told = *receiver;
        while (pattern.reference() || pattern.form == Type::Owner) {
            pattern = *pattern.element;
        }
        while (told.reference() || told.form == Type::Owner) {
            told = *told.element;
        }
        Bindings bound(f->generics.size());
        if (!unify(*f, pattern, told, bound)) {
            return {};
        }
        if (explicit_method_args) {
            for (size_t i = 0; i < method_params; ++i) {
                const auto& w = (*type_args)[i];
                if (w.value) {
                    return {};
                }
                bound[f->owner_generics + i] = ResolveLocalType(program, unit, scopes, w.type, w.span);
                if (aborted()) {
                    return {};
                }
            }
        }
        if (mentions_unbound(*f, f->result, bound)) {
            return {};
        }
        auto out = substitute(*f, f->result, bound);
        if (aborted()) {
            return {};
        }
        return out;
    }
    return f->result;
}
std::optional<Type> Checker::deref_step_hint(Type cur, Span span) {
    while (cur.reference() || cur.form == Type::Owner) {
        if (!cur.element) {
            return {};
        }
        cur = *cur.element;
    }
    Function* read = lookup_deref_fn(cur, LangItem::Deref, "deref", span, false);
    if (aborted() || !read) {
        return {};
    }
    auto res = method_hint(read, cur);
    if (aborted() || !res || !res->reference() || !res->element) {
        return {};
    }
    return *res->element;
}
std::optional<Type> Checker::method_call_hint(Type cur, const std::string& method,
                                     const TypeArguments* type_args, Span span) {
    for (size_t step = 0;; ++step) {
        if (cur.pointer() && pointer_method_info(method)) {
            auto out = pointer_method_type(cur, method, type_args);
            return aborted() ? std::nullopt : out;
        }
        if (auto builtin = array_method(cur, method)) {
            return builtin;
        }
        if (auto atomic = atomic_method_type(cur, method, span)) {
            return aborted() ? std::nullopt : atomic;
        }
        if (aborted()) {
            return {};
        }
        if (IsIntegerReceiver(cur)) {
            if (const auto* bits = FindIntegerMethod(method)) {
                return bits->ResultType(cur);
            }
        }
        if (const auto* math = FindFloatMethod(cur, method)) {
            return float_method_type(cur, *math);
        }
        if (const auto* lanes = FindSimdMethod(cur, method)) {
            return lanes->ResultType(cur);
        }
        if (method == "eq") {
            Type base = cur;
            while (base.reference() && base.element) {
                base = *base.element;
            }
            if (BackedEnumeration(program, base) && !enum_method(base, "eq", span) &&
                !aborted() && !impl_method(base, "eq", span, true) && !aborted()) {
                return Type{"bool"};
            }
            if (aborted()) {
                return {};
            }
        }
        const Field* callee = nullptr;
        if (auto f = method_or_field(cur, method, span, &callee, false)) {
            if (aborted()) {
                return {};
            }
            return method_hint(f, cur, type_args);
        }
        if (aborted()) {
            return {};
        }
        if (callee) {
            return *callee->type.element; // D-CI3-2: a call through a fn-pointer field
        }
        if (step >= max_deref_steps) {
            break;
        }
        auto next = deref_step_hint(cur, span);
        if (aborted() || !next) {
            break;
        }
        cur = *next;
    }
    return {};
}
std::optional<Type> Checker::member_field_hint(Type cur, const std::string& name, Span span) {
    for (size_t step = 0;; ++step) {
        while (cur.reference() || cur.form == Type::Owner) {
            cur = *cur.element;
        }
        // A generic call's hint keeps its unsubstituted result (`&T`): the field is
        // known only once the call is checked, so no hint here.
        if (cur.form == Type::Parameter) {
            return {};
        }
        if (const auto [member, _] = field(cur, name, span, false); member) {
            return aborted() ? std::nullopt : std::optional<Type>{member->type};
        }
        if (aborted()) {
            return {};
        }
        if (step >= max_deref_steps) {
            break;
        }
        auto next = deref_step_hint(cur, span);
        if (aborted() || !next) {
            break;
        }
        cur = *next;
    }
    return {};
}
std::optional<Type> Checker::hint(const E& e) {
    const size_t idx = infer_hint ? 1 : 0;
    if (const auto hit = hint_cache[idx].find(e.get()); hit != hint_cache[idx].end()) {
        return hit->second;
    }
    auto out = hint_uncached(e);
    if (aborted()) {
        return {};
    }
    hint_cache[idx].insert_or_assign(e.get(), out);
    return out;
}
std::optional<Type> Checker::hint_uncached(const E& e) {
    const DeprecatedSuppressGuard dep_guard(true);
    validate_qualification(e);
    if (aborted()) {
        return {};
    }
    if (e->kind == Expr::Try) {
        if (e->args[0]->kind == Expr::New) {
            return hint(e->args[0]); // `try new T {..}`: the owner (RF1.l)
        }
        auto inner = hint(e->args[0]);
        if (aborted()) {
            return {};
        }
        return inner && inner->form == Type::Result ? std::optional<Type>{*inner->element}
                                                    : std::optional<Type>{};
    }
    if (e->kind == Expr::Initializer && e->text == "$tuple") {
        return {};
    }
    if ((e->kind == Expr::Name || e->kind == Expr::Initializer || e->kind == Expr::Variant) &&
        !e->text.starts_with('.')) {
        const auto dot = e->text.find_last_of('.');
        Module* owner = nullptr;
        const bool bare_generic =
            dot != std::string::npos && dot != 0 && !(e->type_args && e->type_args_on_type) &&
            FindTemplate(program, unit, e->text.substr(0, dot), &owner).second;
        if (bare_generic) {
            return {}; // the instance comes from the expected type
        }
        if (e->kind == Expr::Name && dot != std::string::npos &&
            c_enum_member(e->text, {}).first) {
            auto out = ResolveType(program, unit, Type{e->text.substr(0, dot)}, e->span);
            return aborted() ? std::nullopt : std::optional<Type>{std::move(out)};
        }
        if (auto variant = variant_named(e->text, e->span, {}, e.get())) {
            return aborted() ? std::nullopt : std::optional<Type>{variant->first->type};
        }
        if (aborted()) {
            return {};
        }
    }
    if (e->kind == Expr::New) {
        // HX1.4: `new fn [..]` has no written type to read; its owner forms when checked.
        if (e->args[0]->kind == Expr::Name && e->args[0]->text.starts_with("$closure")) {
            return std::nullopt;
        }
        auto value = literal_type(*e->args[0], {});
        if (aborted()) {
            return {};
        }
        return Type::compose(Type::Owner, std::move(value));
    }
    if (e->kind == Expr::PlaceValue || e->kind == Expr::Temporary) {
        return e->type;
    }
    if (e->kind == Expr::Move) {
        return hint(e->args[0]);
    }
    if (e->kind == Expr::Borrow || e->kind == Expr::Dereference) {
        auto inner = hint(e->args[0]);
        if (aborted() || !inner) {
            return {};
        }
        if (e->kind == Expr::Borrow) {
            return Type::compose(
                e->text == "&mut" ? Type::MutableReference : Type::SharedReference, *inner);
        }
        return inner->reference() || inner->pointer() || inner->form == Type::Owner
                   ? std::optional<Type>{*inner->element}
                   : std::optional<Type>{};
    }
    if (e->kind == Expr::Boolean) {
        return Type{"bool"};
    }
    if (const auto selected = vendor_row(*e)) {
        auto out = vendor_type(selected->owner, selected->row.result, e->span);
        return aborted() ? std::nullopt : std::optional<Type>{std::move(out)};
    }
    if (const auto* row = fast_math_role(*e)) {
        Type t = fast_math_type(e); // H7.8 `fast::sin(v).reduce_add()`
        if (aborted()) {
            return {};
        }
        if (row->m_Name == "sin_cos") {
            auto out = program.navigating ? Type::tuple({t, t})
                                          : MakeTuple(program, &unit, {t, t}, e->span);
            return aborted() ? std::nullopt : std::optional<Type>{std::move(out)};
        }
        return t;
    }
    if (char_from_u32(*e)) {
        return Type::compose(Type::Optional, Type{"char"});
    }
    if (auto found = int_static(*e)) {
        return aborted() ? std::nullopt : std::optional<Type>{found->first};
    }
    if (aborted()) {
        return {};
    }
    if (auto found = simd_static(*e)) {
        return aborted() ? std::nullopt : std::optional<Type>{found->first};
    }
    if (aborted()) {
        return {};
    }
    if (auto converted = distinct_conversion_type(*e)) {
        return aborted() ? std::nullopt : converted;
    }
    if (aborted()) {
        return {};
    }
    if (e->kind == Expr::Call) {
        // H2.3a: layout queries are usize, so `size_of<S>() == 24` types the literal.
        if (const auto query = memory_intrinsic_name(e->text);
            query && (*query == "size_of" || *query == "align_of" || *query == "offset_of")) {
            return Type{"usize"};
        } else if (query && *query == "type_name") {
            auto out = StringViewType(program, s, e->span);
            return aborted() ? std::nullopt : std::optional<Type>{std::move(out)};
        } else if (query && *query == "type_id") {
            auto out = LangItemType(program, LangItem::TypeId, s, e->span);
            return aborted() ? std::nullopt : std::optional<Type>{std::move(out)};
        } else if (query && *query == "black_box") {
            if (e->type_args && e->type_args->size() == 1 && !(*e->type_args)[0].value) {
                auto out = ResolveLocalType(program, unit, scopes, (*e->type_args)[0].type, (*e->type_args)[0].span);
                return aborted() ? std::nullopt : std::optional<Type>{std::move(out)};
            }
            if (!e->args.empty()) {
                return hint(e->args[0]);
            }
        }
    }
    if (retype_primitive(*e)) {
        auto out = StringViewType(program, s, e->span);
        return aborted() ? std::nullopt : std::optional<Type>{std::move(out)};
    }
    if (e->kind == Expr::Integer && e->literal == Expr::Literal::Text) {
        auto out = StringViewType(program, s, e->span);
        return aborted() ? std::nullopt : std::optional<Type>{std::move(out)};
    }
    if (e->kind == Expr::Integer && e->literal == Expr::Literal::Bytes) {
        return embed_bytes_type();
    }
    if (e->kind == Expr::Integer && e->literal == Expr::Literal::DirEntries) {
        auto out = embed_dir_type(program, unit, e->span);
        return aborted() ? std::nullopt : std::optional<Type>{std::move(out)};
    }
    if (e->kind == Expr::Integer && e->literal == Expr::Literal::CText) {
        auto out = LangItemType(program, LangItem::CStr, s, e->span);
        return aborted() ? std::nullopt : std::optional<Type>{std::move(out)};
    }
    if (e->kind == Expr::Integer && e->literal == Expr::Literal::WText) {
        auto out = LangItemType(program, LangItem::WStr, s, e->span);
        return aborted() ? std::nullopt : std::optional<Type>{std::move(out)};
    }
    if (e->kind == Expr::Integer && e->literal != Expr::Literal::Number) {
        return Type{e->literal == Expr::Literal::Char ? "char" : "u8"};
    }
    if (e->kind == Expr::Name) {
        if (e->dyn_slot == Expr::fn_pointer_slot) {
            return e->type;
        }
        // D747: a capturing literal's type is its env ref struct, made when it is checked.
        if (capturing_closure(e->text, e->span)) {
            return std::nullopt;
        }
        if (aborted()) {
            return {};
        }
        if (associated_constant(*e, false)) {
            return aborted() ? std::nullopt : std::optional<Type>{e->type};
        }
        if (aborted()) {
            return {};
        }
        if (auto* named = named_function_value(e->text, e->span)) {
            if (aborted()) {
                return {};
            }
            refuse_builtin_reference(*named, e->span);
            if (aborted()) {
                return {};
            }
            if (ClosureNeedsInference(*named) || !named->generics.empty()) {
                return std::nullopt; // D-C369: typed where it is checked
            }
            auto out = function_pointer_of(*named, e->span);
            return aborted() ? std::nullopt : std::optional<Type>{std::move(out)};
        }
        if (aborted()) {
            return {};
        }
        if (qualified_value_end(e->text) != std::string::npos) {
            return std::nullopt; // `m::C.x`: typed where it is checked (Name case)
        }
        if (!scopes.HasLocalRoot(e->text) && !e->type_args) {
            if (const GenericParam* p = ConstParameter(program, e->text)) {
                return *p->const_type;
            }
        }
        if (e->text.find('.') != std::string::npos && scopes.HasLocalRoot(e->text)) {
            auto dot = e->text.find('.');
            auto root_expr = make_expr();
            root_expr->kind = Expr::Name;
            root_expr->text = e->text.substr(0, dot);
            root_expr->span = e->span;
            auto base = hint_uncached(root_expr);
            auto begin = dot + 1;
            while (!aborted() && base) {
                dot = e->text.find('.', begin);
                const auto member_name = e->text.substr(begin, dot - begin);
                base = member_field_hint(*base, member_name, e->span);
                if (aborted() || !base || dot == std::string::npos) {
                    return aborted() ? std::nullopt : base;
                }
                begin = dot + 1;
            }
            return {};
        }
        auto bound = lookup(e->text, e->span);
        return aborted() ? std::nullopt : std::optional<Type>{std::move(bound.type)};
    }
    if (e->kind == Expr::Call &&
        (e->text.empty() || (e->text.find('.') == std::string::npos && scopes.HasLocalRoot(e->text)))) {
        // R4d d2: a call through a fn pointer has the pointer's result type.
        std::optional<Type> callee;
        if (e->text.empty()) {
            callee = hint(e->args[0]);
        } else {
            auto bound = lookup(e->text, e->span);
            if (!aborted()) {
                callee = std::move(bound.type);
            }
        }
        if (aborted()) {
            return {};
        }
        return callee && callee->fn_pointer() ? std::optional<Type>{*callee->element}
                                              : std::optional<Type>{};
    }
    if (e->kind == Expr::Call) {
        auto dot = e->text.find_last_of('.');
        if (dot != std::string::npos && scopes.HasLocalRoot(e->text)) {
            auto object = make_expr();
            object->kind = Expr::Name;
            object->text = e->text.substr(0, dot);
            object->span = e->span;
            auto type = hint_uncached(object);
            const auto method = e->text.substr(dot + 1);
            if (!aborted() && type) {
                return method_call_hint(*type, method, e->type_args.get(), e->span);
            }
            return {};
        }
        if (static_eq_candidate(e)) {
            const Type d = ResolveType(program, unit,
                                        Type{e->text.substr(0, e->text.size() - 3)}, e->span);
            if (aborted()) {
                return {};
            }
            if (BackedEnumeration(program, d) && !enum_method(d, "eq", e->span) &&
                !aborted() && !impl_method(d, "eq", e->span, true) && !aborted()) {
                return Type{"bool"};
            }
            if (aborted()) {
                return {};
            }
        }
        auto f = find_function(e->text, e->span);
        if (aborted()) {
            return {};
        }
        if (f && f->async_function && !f->generics.empty()) {
            // R9 s5: a generic async fn's call is its operation's instance, known only once
            // the checked call binds the parameters.
            return std::nullopt;
        }
        // A generic result binds only at the checked call. Shape hints (`T?` vs a payload)
        // keep the unsubstituted result, but while inferring an outer generic call or when the
        // callee takes explicit `f<..>` arguments we substitute them here.
        if (f && !f->generics.empty() && NeedsSubstitution(f->result)) {
            size_t explicit_generics = 0;
            for (const auto& gp : f->generics) {
                if (!gp.name.starts_with("$Fn")) {
                    ++explicit_generics;
                }
            }
            if (e->type_args &&
                (e->type_args->size() == explicit_generics ||
                 e->type_args->size() == f->generics.size()) &&
                !e->type_args_on_type && f->owner_generics == 0) {
                const bool bind_all = e->type_args->size() == f->generics.size();
                Bindings explicit_bound(f->generics.size());
                bool all = true;
                size_t arg_i = 0;
                for (size_t i = 0; i < explicit_bound.size() && arg_i < e->type_args->size();
                     ++i) {
                    if (!bind_all && f->generics[i].name.starts_with("$Fn")) {
                        continue;
                    }
                    const auto& w = (*e->type_args)[arg_i++];
                    if (w.value) {
                        all = false;
                        break;
                    }
                    explicit_bound[i] = ResolveLocalType(program, unit, scopes, w.type, w.span);
                    if (aborted()) {
                        return {};
                    }
                }
                if (all) {
                    auto out = substitute(*f, f->result, explicit_bound);
                    return aborted() ? std::nullopt : std::optional<Type>{std::move(out)};
                }
            }
            if (!infer_hint) {
                if (f->result.form != Type::Parameter) {
                    return f->result;
                }
                // R8 carry: a bare-parameter result named by an explicit argument
                // (`transmute<const u16*>(x)`) is that type, so a pointer / builtin method
                // on the call result dispatches like one on a local.
                const auto index = parameter_index(*f, f->result);
                if (index && e->type_args && !e->type_args_on_type && f->owner_generics == 0 &&
                    *index < e->type_args->size() && !projection_parts(f->result)) {
                    const auto& w = (*e->type_args)[*index];
                    if (!w.value) {
                        auto out = ResolveLocalType(program, unit, scopes, w.type, w.span);
                        return aborted() ? std::nullopt : std::optional<Type>{std::move(out)};
                    }
                }
            }
        } else if (f) {
            // R9 step 4: an async fn call is its operation (`block_on(run())`).
            auto out = f->async_function ? EnsureAsyncOperation(program, unit, s, *f) : f->result;
            return aborted() ? std::nullopt : std::optional<Type>{std::move(out)};
        }
    }
    if (e->kind == Expr::MethodCall) {
        auto type = hint(e->args[0]);
        if (!aborted() && type) {
            return method_call_hint(*type, e->text, e->type_args.get(), e->span);
        }
        return {};
    }
    if (e->kind == Expr::Cast) {
        auto out = ResolveLocalType(program, unit, scopes, e->cast_type, e->span);
        return aborted() ? std::nullopt : std::optional<Type>{std::move(out)};
    }
    if (e->kind == Expr::Initializer && !e->text.empty()) {
        // A generic literal's hint carries its args (`Holder<u8> { .. }` as a generic
        // call's argument); a bare template literal has no hint of its own.
        Module* owner = nullptr;
        if (!e->type_args && (FindTemplate(program, unit, e->text, &owner).first ||
                              FindGenericAlias(program, unit, e->text, &owner))) {
            return {};
        }
        auto out = literal_type(*e, std::nullopt);
        return aborted() ? std::nullopt : std::optional<Type>{std::move(out)};
    }
    if (e->kind == Expr::Member) {
        if (auto base = hint(e->args[0]); !aborted() && base) {
            return member_field_hint(*base, e->text, e->span);
        }
        if (aborted()) {
            return {};
        }
    }
    if (e->kind == Expr::Length) {
        return Type{"usize"};
    }
    if (e->kind == Expr::RawAddress) {
        auto place = hint(e->args[0]);
        if (aborted()) {
            return {};
        }
        return place ? std::optional<Type>{Type::compose(
                           e->text == "&raw mut" ? Type::Pointer : Type::ConstPointer, *place)}
                     : std::nullopt;
    }
    if (e->kind == Expr::Subslice || e->kind == Expr::PointerMethod) {
        return e->type;
    }
    if (e->kind == Expr::Index) {
        const auto written = hint(e->args[0]);
        if (aborted()) {
            return {};
        }
        auto base = written;
        while (base && (base->reference() || base->form == Type::Owner)) {
            base = *base->element;
        }
        if (e->range_index) { // L1: `xs[a..b]` is a view (`&mut` only from a `&mut` base)
            if (base && base->string_view()) {
                return *base; // slice 4: text slices are text
            }
            return base && base->form == Type::Array
                       ? std::optional<Type>{Type::compose(
                             written->form == Type::MutableReference ? Type::MutableReference
                                                                     : Type::SharedReference,
                             Type::array(*base->element, Type::unsized))}
                       : std::nullopt;
        }
        if (base && base->form == Type::Named && user_operand(*base) &&
            !DistinctStructure(program, *base)) {
            // c7 slice 4: `a[i]` on a user type is its ops::Index Output.
            // A generic owner's index (`ArrayList<T>.index`) binds T from the receiver.
            if (Function* read = index_method(*base, LangItem::Index, "index", e->args[1])) {
                if (aborted()) {
                    return {};
                }
                if (auto output = method_hint(read, *base); !aborted() && output && output->element) {
                    return *output->element;
                }
            }
            return {};
        }
        return base && (base->form == Type::Array || base->simd())
                   ? std::optional<Type>{*base->element}
                   : std::optional<Type>{};
    }
    if (e->kind == Expr::Unary) {
        if (e->text == "!") {
            return Type{"bool"};
        }
        auto operand = hint(e->args[0]);
        if (aborted()) {
            return {};
        }
        if (auto output = operator_hint(e->text, operand, std::nullopt, nullptr)) {
            return aborted() ? std::nullopt : output;
        }
        return aborted() ? std::nullopt : operand;
    }
    if (e->kind == Expr::Binary) {
        auto op = e->text;
        if (op == "??") {
            auto left = hint(e->args[0]);
            if (aborted()) {
                return {};
            }
            return left && left->form == Type::Optional ? std::optional<Type>{*left->element}
                                                        : hint(e->args[1]);
        }
        if (op == "==" || op == "!=" || op == "<" || op == "<=" || op == ">" || op == ">=" ||
            op == "&&" || op == "||") {
            return Type{"bool"};
        }
        auto a = hint(e->args[0]);
        if (aborted()) {
            return {};
        }
        auto b = hint(e->args[1]);
        if (aborted()) {
            return {};
        }
        if (auto output = operator_hint(op, a, b, &e->args[1])) {
            return aborted() ? std::nullopt : output;
        }
        if (aborted()) {
            return {};
        }
        if (a && b && (widens(*a, *b) || widens(*b, *a))) {
            return widens(*a, *b) ? b : a; // D935: the operand the other widens into
        }
        if (b && b->simd() && !(a && a->simd())) {
            return b; // H7.7f: `s * v` is a Simd
        }
        return a ? a : b;
    }
    return {};
}
// c7 slice 5 (D738): the hint of an operator on a user type is its std::ops method's result
// (the conformance's Output, `v * 2.0` with `Mul<f32>.Output = W` -> W), not the left type.
// The same choice as operator_call (left type's conformances, right operand picks among
// several), without its diagnostics: no / several fits -> no hint. A scalar left with a
// user right (`k * v`) takes the statement method's result.
std::optional<Type> Checker::operator_hint(std::string_view op, std::optional<Type> left,
                                  std::optional<Type> right, const E* rhs) {
    const auto strip = [](std::optional<Type>& t) {
        while (t && t->reference()) {
            t = *t->element;
        }
    };
    strip(left);
    strip(right);
    const auto entry = operator_interface_method(op, rhs == nullptr, false);
    if (!entry || !left || DistinctStructure(program, *left)) {
        return {};
    }
    const auto [role, method] = *entry;
    const Interface* interface = program.lang_interface(role);
    if (rhs && right && user_operand(*right) && !DistinctStructure(program, *right) &&
        left->form == Type::Named && (left->numeric() || left->name == "bool")) {
        auto found = statement_operator_methods(*left, interface, method, *rhs, (*rhs)->span);
        if (aborted()) {
            return {};
        }
        return found.size() == 1 ? std::optional<Type>{found[0]->result} : std::nullopt;
    }
    if (!interface || !user_operand(*left)) {
        return {};
    }
    const auto key = ConformanceKey(program, *left);
    std::vector<Function*> candidates;
    for (auto it = program.conformance_methods.lower_bound({interface, key, "", ""});
         it != program.conformance_methods.end() && std::get<0>(it->first) == interface &&
         std::get<1>(it->first) == key;
         ++it) {
        if (std::get<3>(it->first) == method) {
            candidates.push_back(it->second.first);
        }
    }
    if (candidates.size() > 1 && rhs) {
        const bool floating = IsFloatingLiteral(*rhs);
        const bool integral = !floating && (*rhs)->kind == Expr::Integer &&
                              (*rhs)->literal == Expr::Literal::Number;
        std::erase_if(candidates, [&](Function* f) {
            const Type& param = f->parameters[1].type;
            const Type& want = param.reference() ? *param.element : param;
            return !(right      ? *right == want
                     : floating ? want.floating()
                     : integral ? want.integer()
                                : false);
        });
    }
    return candidates.size() == 1 ? std::optional<Type>{candidates[0]->result} : std::nullopt;
}
Wide Checker::fold(const std::string& op, Wide a, Wide b, Type t, Span span) {
    Wide v = 0, low = minimum(t), high = maximum(t);
    auto invalid = [&]() -> Wide {
        fail_nonthrowing(s, "E0501", "invalid constant arithmetic: '" + op + "' for " + t.name,
                         span);
        return Wide{0};
    };
    if (op == "+%" || op == "-%" || op == "*%") {
        // D49: modulo 2^bits, then reinterpreted as signed; never E0501. Unsigned 256-bit
        // host arithmetic wraps mod 2^256, which 2^bits divides, so the low bits are exact.
        using Bits = unsigned _BitInt(256);
        const Bits x = static_cast<Bits>(a), y = static_cast<Bits>(b);
        const Bits r = (op == "+%"   ? x + y
                        : op == "-%" ? x - y
                                     : x * y) &
                       ((Bits{1} << t.bits()) - 1);
        return t.signed_int() && r > static_cast<Bits>(high)
                   ? static_cast<Wide>(r) - (Wide{1} << t.bits())
                   : static_cast<Wide>(r);
    }
    if (op == "+") {
        v = a + b;
    } else if (op == "-") {
        v = a - b;
    } else if (op == "*") {
        // Bound magnitudes before multiplication (invalid() does not return): a product that
        // passes is within the type's range, so the 256-bit host Wide never overflows (D44).
        Wide aa = a < 0 ? -a : a, bb = b < 0 ? -b : b, limit = (a < 0) != (b < 0) ? -low : high;
        if (bb && aa > limit / bb) {
            return invalid();
        }
        v = a * b;
    } else if (op == "/" || op == "%") {
        if (b == 0 || (a == low && b == -1 && t.signed_int())) {
            return invalid();
        }
        v = op == "/" ? a / b : a % b;
    } else if (op == "<<" || op == ">>") {
        if (b < 0 || b >= t.bits()) {
            return invalid();
        }
        Wide mask = (Wide{1} << t.bits()) - 1;
        if (op == "<<") {
            v = ((a & mask) << static_cast<int>(b)) & mask;
            if (t.signed_int() && v > high) {
                v -= Wide{1} << t.bits();
            }
        } else {
            v = a >> static_cast<int>(b);
        }
    } else if (op == "&") {
        v = a & b;
    } else if (op == "|") {
        v = a | b;
    } else if (op == "^") {
        v = a ^ b;
    } else if (op == "==") {
        return a == b;
    } else if (op == "!=") {
        return a != b;
    } else if (op == "<") {
        return a < b;
    } else if (op == "<=") {
        return a <= b;
    } else if (op == ">") {
        return a > b;
    } else if (op == ">=") {
        return a >= b;
    } else if (op == "&&") {
        return a && b;
    } else if (op == "||") {
        return a || b;
    }
    if (v < low || v > high) {
        return invalid();
    }
    return v;
}

}  // namespace Agni
