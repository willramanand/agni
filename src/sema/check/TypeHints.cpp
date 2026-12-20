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
    auto call = MakeExpr();
    call->m_Kind = Expr::Kind::PointerMethod;
    call->m_Text = "caller_location";
    call->m_Type = caller_type;
    call->m_Span = span;
    call->m_LinkName = current_function ? current_function->m_Name : "<top>";
    call->m_IsPlace = false;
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
    for (const auto& arg : e.m_Args) {
        if (arg) {
            invalidate_hint_tree(*arg);
        }
    }
}
E Checker::make_expr() const {
    auto out = Agni::MakeExpr();
    // Evict any stale cache entry from a previously freed Expr at this same address.
    invalidate_hint(out.Get());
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
    if (!f->m_Generics.empty() && NeedsSubstitution(f->m_Result)) {
        if (!receiver || f->m_Parameters.empty()) {
            return {};
        }
        size_t method_params = 0;
        for (size_t gi = f->m_OwnerGenerics; gi < f->m_Generics.size(); ++gi) {
            if (!f->m_Generics[gi].m_Name.starts_with("$Fn")) {
                ++method_params;
            }
        }
        const bool explicit_method_args =
            type_args && !type_args->empty() &&
            (type_args->size() == method_params ||
             type_args->size() == f->m_Generics.size() - f->m_OwnerGenerics);
        if (f->m_Generics.size() != f->m_OwnerGenerics && !explicit_method_args) {
            return {};
        }
        Type pattern = f->m_Parameters[0].m_Type, told = *receiver;
        while (pattern.Reference() || pattern.m_Form == Type::Form::Owner) {
            pattern = *pattern.m_Element;
        }
        while (told.Reference() || told.m_Form == Type::Form::Owner) {
            told = *told.m_Element;
        }
        Bindings bound(f->m_Generics.size());
        if (!unify(*f, pattern, told, bound)) {
            return {};
        }
        if (explicit_method_args) {
            for (size_t i = 0; i < method_params; ++i) {
                const auto& w = (*type_args)[i];
                if (w.m_Value) {
                    return {};
                }
                bound[f->m_OwnerGenerics + i] = ResolveLocalType(program, unit, scopes, w.m_Type, w.m_Span);
                if (aborted()) {
                    return {};
                }
            }
        }
        if (mentions_unbound(*f, f->m_Result, bound)) {
            return {};
        }
        auto out = substitute(*f, f->m_Result, bound);
        if (aborted()) {
            return {};
        }
        return out;
    }
    return f->m_Result;
}
std::optional<Type> Checker::deref_step_hint(Type cur, Span span) {
    while (cur.Reference() || cur.m_Form == Type::Form::Owner) {
        if (!cur.m_Element) {
            return {};
        }
        cur = *cur.m_Element;
    }
    Function* read = lookup_deref_fn(cur, LangItem::Deref, "deref", span, false);
    if (aborted() || !read) {
        return {};
    }
    auto res = method_hint(read, cur);
    if (aborted() || !res || !res->Reference() || !res->m_Element) {
        return {};
    }
    return *res->m_Element;
}
std::optional<Type> Checker::method_call_hint(Type cur, const std::string& method,
                                     const TypeArguments* type_args, Span span) {
    for (size_t step = 0;; ++step) {
        if (cur.Pointer() && pointer_method_info(method)) {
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
            while (base.Reference() && base.m_Element) {
                base = *base.m_Element;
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
            return *callee->m_Type.m_Element; // D-CI3-2: a call through a fn-pointer field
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
        while (cur.Reference() || cur.m_Form == Type::Form::Owner) {
            cur = *cur.m_Element;
        }
        // A generic call's hint keeps its unsubstituted result (`&T`): the field is
        // known only once the call is checked, so no hint here.
        if (cur.m_Form == Type::Form::Parameter) {
            return {};
        }
        if (const auto [member, _] = field(cur, name, span, false); member) {
            return aborted() ? std::nullopt : std::optional<Type>{member->m_Type};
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
    if (const auto hit = hint_cache[idx].find(e.Get()); hit != hint_cache[idx].end()) {
        return hit->second;
    }
    auto out = hint_uncached(e);
    if (aborted()) {
        return {};
    }
    hint_cache[idx].insert_or_assign(e.Get(), out);
    return out;
}
std::optional<Type> Checker::hint_uncached(const E& e) {
    const DeprecatedSuppressGuard dep_guard(true);
    validate_qualification(e);
    if (aborted()) {
        return {};
    }
    if (e->m_Kind == Expr::Kind::Try) {
        if (e->m_Args[0]->m_Kind == Expr::Kind::New) {
            return hint(e->m_Args[0]); // `try new T {..}`: the owner (RF1.l)
        }
        auto inner = hint(e->m_Args[0]);
        if (aborted()) {
            return {};
        }
        return inner && inner->m_Form == Type::Form::Result ? std::optional<Type>{*inner->m_Element}
                                                    : std::optional<Type>{};
    }
    if (e->m_Kind == Expr::Kind::Initializer && e->m_Text == "$tuple") {
        return {};
    }
    if ((e->m_Kind == Expr::Kind::Name || e->m_Kind == Expr::Kind::Initializer || e->m_Kind == Expr::Kind::Variant) &&
        !e->m_Text.starts_with('.')) {
        const auto dot = e->m_Text.find_last_of('.');
        Module* owner = nullptr;
        const bool bare_generic =
            dot != std::string::npos && dot != 0 && !(e->m_TypeArgs && e->m_TypeArgsOnType) &&
            FindTemplate(program, unit, e->m_Text.substr(0, dot), &owner).second;
        if (bare_generic) {
            return {}; // the instance comes from the expected type
        }
        if (e->m_Kind == Expr::Kind::Name && dot != std::string::npos &&
            c_enum_member(e->m_Text, {}).first) {
            auto out = ResolveType(program, unit, Type{e->m_Text.substr(0, dot)}, e->m_Span);
            return aborted() ? std::nullopt : std::optional<Type>{std::move(out)};
        }
        if (auto variant = variant_named(e->m_Text, e->m_Span, {}, e.Get())) {
            return aborted() ? std::nullopt : std::optional<Type>{variant->first->m_Type};
        }
        if (aborted()) {
            return {};
        }
    }
    if (e->m_Kind == Expr::Kind::New) {
        // HX1.4: `new fn [..]` has no written type to read; its owner forms when checked.
        if (e->m_Args[0]->m_Kind == Expr::Kind::Name && e->m_Args[0]->m_Text.starts_with("$closure")) {
            return std::nullopt;
        }
        auto value = literal_type(*e->m_Args[0], {});
        if (aborted()) {
            return {};
        }
        return Type::Compose(Type::Form::Owner, std::move(value));
    }
    if (e->m_Kind == Expr::Kind::PlaceValue || e->m_Kind == Expr::Kind::Temporary) {
        return e->m_Type;
    }
    if (e->m_Kind == Expr::Kind::Move) {
        return hint(e->m_Args[0]);
    }
    if (e->m_Kind == Expr::Kind::Borrow || e->m_Kind == Expr::Kind::Dereference) {
        auto inner = hint(e->m_Args[0]);
        if (aborted() || !inner) {
            return {};
        }
        if (e->m_Kind == Expr::Kind::Borrow) {
            return Type::Compose(
                e->m_Text == "&mut" ? Type::Form::MutableReference : Type::Form::SharedReference, *inner);
        }
        return inner->Reference() || inner->Pointer() || inner->m_Form == Type::Form::Owner
                   ? std::optional<Type>{*inner->m_Element}
                   : std::optional<Type>{};
    }
    if (e->m_Kind == Expr::Kind::Boolean) {
        return Type{"bool"};
    }
    if (const auto selected = vendor_row(*e)) {
        auto out = vendor_type(selected->owner, selected->row.result, e->m_Span);
        return aborted() ? std::nullopt : std::optional<Type>{std::move(out)};
    }
    if (const auto* row = fast_math_role(*e)) {
        Type t = fast_math_type(e); // H7.8 `fast::sin(v).reduce_add()`
        if (aborted()) {
            return {};
        }
        if (row->m_Name == "sin_cos") {
            auto out = program.m_Navigating ? Type::Tuple({t, t})
                                          : MakeTuple(program, &unit, {t, t}, e->m_Span);
            return aborted() ? std::nullopt : std::optional<Type>{std::move(out)};
        }
        return t;
    }
    if (char_from_u32(*e)) {
        return Type::Compose(Type::Form::Optional, Type{"char"});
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
    if (e->m_Kind == Expr::Kind::Call) {
        // H2.3a: layout queries are usize, so `size_of<S>() == 24` types the literal.
        if (const auto query = memory_intrinsic_name(e->m_Text);
            query && (*query == "size_of" || *query == "align_of" || *query == "offset_of")) {
            return Type{"usize"};
        } else if (query && *query == "type_name") {
            auto out = StringViewType(program, s, e->m_Span);
            return aborted() ? std::nullopt : std::optional<Type>{std::move(out)};
        } else if (query && *query == "type_id") {
            auto out = LangItemType(program, LangItem::TypeId, s, e->m_Span);
            return aborted() ? std::nullopt : std::optional<Type>{std::move(out)};
        } else if (query && *query == "black_box") {
            if (e->m_TypeArgs && e->m_TypeArgs->size() == 1 && !(*e->m_TypeArgs)[0].m_Value) {
                auto out = ResolveLocalType(program, unit, scopes, (*e->m_TypeArgs)[0].m_Type, (*e->m_TypeArgs)[0].m_Span);
                return aborted() ? std::nullopt : std::optional<Type>{std::move(out)};
            }
            if (!e->m_Args.empty()) {
                return hint(e->m_Args[0]);
            }
        }
    }
    if (retype_primitive(*e)) {
        auto out = StringViewType(program, s, e->m_Span);
        return aborted() ? std::nullopt : std::optional<Type>{std::move(out)};
    }
    if (e->m_Kind == Expr::Kind::Integer && e->m_Literal == Expr::Literal::Text) {
        auto out = StringViewType(program, s, e->m_Span);
        return aborted() ? std::nullopt : std::optional<Type>{std::move(out)};
    }
    if (e->m_Kind == Expr::Kind::Integer && e->m_Literal == Expr::Literal::Bytes) {
        return embed_bytes_type();
    }
    if (e->m_Kind == Expr::Kind::Integer && e->m_Literal == Expr::Literal::DirEntries) {
        auto out = embed_dir_type(program, unit, e->m_Span);
        return aborted() ? std::nullopt : std::optional<Type>{std::move(out)};
    }
    if (e->m_Kind == Expr::Kind::Integer && e->m_Literal == Expr::Literal::CText) {
        auto out = LangItemType(program, LangItem::CStr, s, e->m_Span);
        return aborted() ? std::nullopt : std::optional<Type>{std::move(out)};
    }
    if (e->m_Kind == Expr::Kind::Integer && e->m_Literal == Expr::Literal::WText) {
        auto out = LangItemType(program, LangItem::WStr, s, e->m_Span);
        return aborted() ? std::nullopt : std::optional<Type>{std::move(out)};
    }
    if (e->m_Kind == Expr::Kind::Integer && e->m_Literal != Expr::Literal::Number) {
        return Type{e->m_Literal == Expr::Literal::Char ? "char" : "u8"};
    }
    if (e->m_Kind == Expr::Kind::Name) {
        if (e->m_DynSlot == Expr::k_FnPointerSlot) {
            return e->m_Type;
        }
        // D747: a capturing literal's type is its env ref struct, made when it is checked.
        if (capturing_closure(e->m_Text, e->m_Span)) {
            return std::nullopt;
        }
        if (aborted()) {
            return {};
        }
        if (associated_constant(*e, false)) {
            return aborted() ? std::nullopt : std::optional<Type>{e->m_Type};
        }
        if (aborted()) {
            return {};
        }
        if (auto* named = named_function_value(e->m_Text, e->m_Span)) {
            if (aborted()) {
                return {};
            }
            refuse_builtin_reference(*named, e->m_Span);
            if (aborted()) {
                return {};
            }
            if (ClosureNeedsInference(*named) || !named->m_Generics.empty()) {
                return std::nullopt; // D-C369: typed where it is checked
            }
            auto out = function_pointer_of(*named, e->m_Span);
            return aborted() ? std::nullopt : std::optional<Type>{std::move(out)};
        }
        if (aborted()) {
            return {};
        }
        if (qualified_value_end(e->m_Text) != std::string::npos) {
            return std::nullopt; // `m::C.x`: typed where it is checked (Name case)
        }
        if (!scopes.HasLocalRoot(e->m_Text) && !e->m_TypeArgs) {
            if (const GenericParam* p = ConstParameter(program, e->m_Text)) {
                return *p->m_ConstType;
            }
        }
        if (e->m_Text.find('.') != std::string::npos && scopes.HasLocalRoot(e->m_Text)) {
            auto dot = e->m_Text.find('.');
            auto root_expr = make_expr();
            root_expr->m_Kind = Expr::Kind::Name;
            root_expr->m_Text = e->m_Text.substr(0, dot);
            root_expr->m_Span = e->m_Span;
            auto base = hint_uncached(root_expr);
            auto begin = dot + 1;
            while (!aborted() && base) {
                dot = e->m_Text.find('.', begin);
                const auto member_name = e->m_Text.substr(begin, dot - begin);
                base = member_field_hint(*base, member_name, e->m_Span);
                if (aborted() || !base || dot == std::string::npos) {
                    return aborted() ? std::nullopt : base;
                }
                begin = dot + 1;
            }
            return {};
        }
        auto bound = lookup(e->m_Text, e->m_Span);
        return aborted() ? std::nullopt : std::optional<Type>{std::move(bound.type)};
    }
    if (e->m_Kind == Expr::Kind::Call &&
        (e->m_Text.empty() || (e->m_Text.find('.') == std::string::npos && scopes.HasLocalRoot(e->m_Text)))) {
        // R4d d2: a call through a fn pointer has the pointer's result type.
        std::optional<Type> callee;
        if (e->m_Text.empty()) {
            callee = hint(e->m_Args[0]);
        } else {
            auto bound = lookup(e->m_Text, e->m_Span);
            if (!aborted()) {
                callee = std::move(bound.type);
            }
        }
        if (aborted()) {
            return {};
        }
        return callee && callee->FnPointer() ? std::optional<Type>{*callee->m_Element}
                                              : std::optional<Type>{};
    }
    if (e->m_Kind == Expr::Kind::Call) {
        auto dot = e->m_Text.find_last_of('.');
        if (dot != std::string::npos && scopes.HasLocalRoot(e->m_Text)) {
            auto object = make_expr();
            object->m_Kind = Expr::Kind::Name;
            object->m_Text = e->m_Text.substr(0, dot);
            object->m_Span = e->m_Span;
            auto type = hint_uncached(object);
            const auto method = e->m_Text.substr(dot + 1);
            if (!aborted() && type) {
                return method_call_hint(*type, method, e->m_TypeArgs.get(), e->m_Span);
            }
            return {};
        }
        if (static_eq_candidate(e)) {
            const Type d = ResolveType(program, unit,
                                        Type{e->m_Text.substr(0, e->m_Text.size() - 3)}, e->m_Span);
            if (aborted()) {
                return {};
            }
            if (BackedEnumeration(program, d) && !enum_method(d, "eq", e->m_Span) &&
                !aborted() && !impl_method(d, "eq", e->m_Span, true) && !aborted()) {
                return Type{"bool"};
            }
            if (aborted()) {
                return {};
            }
        }
        auto f = find_function(e->m_Text, e->m_Span);
        if (aborted()) {
            return {};
        }
        if (f && f->m_AsyncFunction && !f->m_Generics.empty()) {
            // R9 s5: a generic async fn's call is its operation's instance, known only once
            // the checked call binds the parameters.
            return std::nullopt;
        }
        // A generic result binds only at the checked call. Shape hints (`T?` vs a payload)
        // keep the unsubstituted result, but while inferring an outer generic call or when the
        // callee takes explicit `f<..>` arguments we substitute them here.
        if (f && !f->m_Generics.empty() && NeedsSubstitution(f->m_Result)) {
            size_t explicit_generics = 0;
            for (const auto& gp : f->m_Generics) {
                if (!gp.m_Name.starts_with("$Fn")) {
                    ++explicit_generics;
                }
            }
            if (e->m_TypeArgs &&
                (e->m_TypeArgs->size() == explicit_generics ||
                 e->m_TypeArgs->size() == f->m_Generics.size()) &&
                !e->m_TypeArgsOnType && f->m_OwnerGenerics == 0) {
                const bool bind_all = e->m_TypeArgs->size() == f->m_Generics.size();
                Bindings explicit_bound(f->m_Generics.size());
                bool all = true;
                size_t arg_i = 0;
                for (size_t i = 0; i < explicit_bound.size() && arg_i < e->m_TypeArgs->size();
                     ++i) {
                    if (!bind_all && f->m_Generics[i].m_Name.starts_with("$Fn")) {
                        continue;
                    }
                    const auto& w = (*e->m_TypeArgs)[arg_i++];
                    if (w.m_Value) {
                        all = false;
                        break;
                    }
                    explicit_bound[i] = ResolveLocalType(program, unit, scopes, w.m_Type, w.m_Span);
                    if (aborted()) {
                        return {};
                    }
                }
                if (all) {
                    auto out = substitute(*f, f->m_Result, explicit_bound);
                    return aborted() ? std::nullopt : std::optional<Type>{std::move(out)};
                }
            }
            if (!infer_hint) {
                if (f->m_Result.m_Form != Type::Form::Parameter) {
                    return f->m_Result;
                }
                // R8 carry: a bare-parameter result named by an explicit argument
                // (`transmute<const u16*>(x)`) is that type, so a pointer / builtin method
                // on the call result dispatches like one on a local.
                const auto index = parameter_index(*f, f->m_Result);
                if (index && e->m_TypeArgs && !e->m_TypeArgsOnType && f->m_OwnerGenerics == 0 &&
                    *index < e->m_TypeArgs->size() && !projection_parts(f->m_Result)) {
                    const auto& w = (*e->m_TypeArgs)[*index];
                    if (!w.m_Value) {
                        auto out = ResolveLocalType(program, unit, scopes, w.m_Type, w.m_Span);
                        return aborted() ? std::nullopt : std::optional<Type>{std::move(out)};
                    }
                }
            }
        } else if (f) {
            // R9 step 4: an async fn call is its operation (`block_on(run())`).
            auto out = f->m_AsyncFunction ? EnsureAsyncOperation(program, unit, s, *f) : f->m_Result;
            return aborted() ? std::nullopt : std::optional<Type>{std::move(out)};
        }
    }
    if (e->m_Kind == Expr::Kind::MethodCall) {
        auto type = hint(e->m_Args[0]);
        if (!aborted() && type) {
            return method_call_hint(*type, e->m_Text, e->m_TypeArgs.get(), e->m_Span);
        }
        return {};
    }
    if (e->m_Kind == Expr::Kind::Cast) {
        auto out = ResolveLocalType(program, unit, scopes, e->m_CastType, e->m_Span);
        return aborted() ? std::nullopt : std::optional<Type>{std::move(out)};
    }
    if (e->m_Kind == Expr::Kind::Initializer && !e->m_Text.empty()) {
        // A generic literal's hint carries its args (`Holder<u8> { .. }` as a generic
        // call's argument); a bare template literal has no hint of its own.
        Module* owner = nullptr;
        if (!e->m_TypeArgs && (FindTemplate(program, unit, e->m_Text, &owner).first ||
                              FindGenericAlias(program, unit, e->m_Text, &owner))) {
            return {};
        }
        auto out = literal_type(*e, std::nullopt);
        return aborted() ? std::nullopt : std::optional<Type>{std::move(out)};
    }
    if (e->m_Kind == Expr::Kind::Member) {
        if (auto base = hint(e->m_Args[0]); !aborted() && base) {
            return member_field_hint(*base, e->m_Text, e->m_Span);
        }
        if (aborted()) {
            return {};
        }
    }
    if (e->m_Kind == Expr::Kind::Length) {
        return Type{"usize"};
    }
    if (e->m_Kind == Expr::Kind::RawAddress) {
        auto place = hint(e->m_Args[0]);
        if (aborted()) {
            return {};
        }
        return place ? std::optional<Type>{Type::Compose(
                           e->m_Text == "&raw mut" ? Type::Form::Pointer : Type::Form::ConstPointer, *place)}
                     : std::nullopt;
    }
    if (e->m_Kind == Expr::Kind::Subslice || e->m_Kind == Expr::Kind::PointerMethod) {
        return e->m_Type;
    }
    if (e->m_Kind == Expr::Kind::Index) {
        const auto written = hint(e->m_Args[0]);
        if (aborted()) {
            return {};
        }
        auto base = written;
        while (base && (base->Reference() || base->m_Form == Type::Form::Owner)) {
            base = *base->m_Element;
        }
        if (e->m_RangeIndex) { // L1: `xs[a..b]` is a view (`&mut` only from a `&mut` base)
            if (base && base->StringView()) {
                return *base; // slice 4: text slices are text
            }
            return base && base->m_Form == Type::Form::Array
                       ? std::optional<Type>{Type::Compose(
                             written->m_Form == Type::Form::MutableReference ? Type::Form::MutableReference
                                                                     : Type::Form::SharedReference,
                             Type::Array(*base->m_Element, Type::k_Unsized))}
                       : std::nullopt;
        }
        if (base && base->m_Form == Type::Form::Named && user_operand(*base) &&
            !DistinctStructure(program, *base)) {
            // c7 slice 4: `a[i]` on a user type is its ops::Index Output.
            // A generic owner's index (`ArrayList<T>.index`) binds T from the receiver.
            if (Function* read = index_method(*base, LangItem::Index, "index", e->m_Args[1])) {
                if (aborted()) {
                    return {};
                }
                if (auto output = method_hint(read, *base); !aborted() && output && output->m_Element) {
                    return *output->m_Element;
                }
            }
            return {};
        }
        return base && (base->m_Form == Type::Form::Array || base->Simd())
                   ? std::optional<Type>{*base->m_Element}
                   : std::optional<Type>{};
    }
    if (e->m_Kind == Expr::Kind::Unary) {
        if (e->m_Text == "!") {
            return Type{"bool"};
        }
        auto operand = hint(e->m_Args[0]);
        if (aborted()) {
            return {};
        }
        if (auto output = operator_hint(e->m_Text, operand, std::nullopt, nullptr)) {
            return aborted() ? std::nullopt : output;
        }
        return aborted() ? std::nullopt : operand;
    }
    if (e->m_Kind == Expr::Kind::Binary) {
        auto op = e->m_Text;
        if (op == "??") {
            auto left = hint(e->m_Args[0]);
            if (aborted()) {
                return {};
            }
            return left && left->m_Form == Type::Form::Optional ? std::optional<Type>{*left->m_Element}
                                                        : hint(e->m_Args[1]);
        }
        if (op == "==" || op == "!=" || op == "<" || op == "<=" || op == ">" || op == ">=" ||
            op == "&&" || op == "||") {
            return Type{"bool"};
        }
        auto a = hint(e->m_Args[0]);
        if (aborted()) {
            return {};
        }
        auto b = hint(e->m_Args[1]);
        if (aborted()) {
            return {};
        }
        if (auto output = operator_hint(op, a, b, &e->m_Args[1])) {
            return aborted() ? std::nullopt : output;
        }
        if (aborted()) {
            return {};
        }
        if (a && b && (widens(*a, *b) || widens(*b, *a))) {
            return widens(*a, *b) ? b : a; // D935: the operand the other widens into
        }
        if (b && b->Simd() && !(a && a->Simd())) {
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
        while (t && t->Reference()) {
            t = *t->m_Element;
        }
    };
    strip(left);
    strip(right);
    const auto entry = operator_interface_method(op, rhs == nullptr, false);
    if (!entry || !left || DistinctStructure(program, *left)) {
        return {};
    }
    const auto [role, method] = *entry;
    const Interface* interface = program.LangInterface(role);
    if (rhs && right && user_operand(*right) && !DistinctStructure(program, *right) &&
        left->m_Form == Type::Form::Named && (left->Numeric() || left->m_Name == "bool")) {
        auto found = statement_operator_methods(*left, interface, method, *rhs, (*rhs)->m_Span);
        if (aborted()) {
            return {};
        }
        return found.size() == 1 ? std::optional<Type>{found[0]->m_Result} : std::nullopt;
    }
    if (!interface || !user_operand(*left)) {
        return {};
    }
    const auto key = ConformanceKey(program, *left);
    std::vector<Function*> candidates;
    for (auto it = program.m_ConformanceMethods.lower_bound({interface, key, "", ""});
         it != program.m_ConformanceMethods.end() && std::get<0>(it->first) == interface &&
         std::get<1>(it->first) == key;
         ++it) {
        if (std::get<3>(it->first) == method) {
            candidates.push_back(it->second.first);
        }
    }
    if (candidates.size() > 1 && rhs) {
        const bool floating = IsFloatingLiteral(*rhs);
        const bool integral = !floating && (*rhs)->m_Kind == Expr::Kind::Integer &&
                              (*rhs)->m_Literal == Expr::Literal::Number;
        std::erase_if(candidates, [&](Function* f) {
            const Type& param = f->m_Parameters[1].m_Type;
            const Type& want = param.Reference() ? *param.m_Element : param;
            return !(right      ? *right == want
                     : floating ? want.Floating()
                     : integral ? want.Integer()
                                : false);
        });
    }
    return candidates.size() == 1 ? std::optional<Type>{candidates[0]->m_Result} : std::nullopt;
}
Wide Checker::fold(const std::string& op, Wide a, Wide b, Type t, Span span) {
    Wide v = 0, low = Minimum(t), high = Maximum(t);
    auto invalid = [&]() -> Wide {
        fail_nonthrowing(s, "E0501", "invalid constant arithmetic: '" + op + "' for " + t.m_Name,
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
                       ((Bits{1} << t.Bits()) - 1);
        return t.SignedInt() && r > static_cast<Bits>(high)
                   ? static_cast<Wide>(r) - (Wide{1} << t.Bits())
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
        if (b == 0 || (a == low && b == -1 && t.SignedInt())) {
            return invalid();
        }
        v = op == "/" ? a / b : a % b;
    } else if (op == "<<" || op == ">>") {
        if (b < 0 || b >= t.Bits()) {
            return invalid();
        }
        Wide mask = (Wide{1} << t.Bits()) - 1;
        if (op == "<<") {
            v = ((a & mask) << static_cast<int>(b)) & mask;
            if (t.SignedInt() && v > high) {
                v -= Wide{1} << t.Bits();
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
