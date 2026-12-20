#include "sema/const_eval/Internal.hpp"

#include <algorithm>
#include <optional>
#include <string>
#include <unordered_set>
#include <utility>

namespace crux::const_eval {
namespace {

using internal::is_std_meta_builtin;
using internal::runnable;
using internal::scalar;

// The v1 subset check over a checked body: same constructs the Machine runs.
struct Subset {
    const Resolve& resolve;
    const Program* program = nullptr;
    bool allow_type_param = false;
    std::optional<std::pair<Span, std::string>> found = std::nullopt;
    // Parameter and `let` / `var` symbols seen so far (bindings precede their uses).
    std::unordered_set<int> locals = {};
    void refuse(Span at, std::string what) {
        if (!found) {
            found.emplace(at, std::move(what));
        }
    }
    void expression(const Expr& e) {
        // Folded scalar constants (integer / bool `constant`, float `floating_constant`) run as
        // values, whatever their spelling (a const item read in the body).
        if (found || e.constant || e.floating_constant) {
            return;
        }
        switch (e.kind) {
        case Expr::Integer:
        case Expr::Boolean:
        case Expr::Null:
        case Expr::OptionalTest:
        case Expr::Name:
            break;
        case Expr::Present:
            if (e.args.size() != 1 || !e.args[0] || !runnable(e.type, allow_type_param)) {
                refuse(e.span, "this optional value");
                return;
            }
            break;
        case Expr::PlaceValue:
            if (e.args.size() > 1) {
                refuse(e.span, "this expression");
                return;
            }
            break;
        case Expr::Float:
            break;
        case Expr::Unary:
        case Expr::Binary:
        case Expr::Cast:
            if (!scalar(e.type) || (!e.args.empty() && e.args[0] && !scalar(e.args[0]->type))) {
                refuse(e.span, "a non-scalar operand (const fn v1 operators take integers, "
                               "floats and bools)");
                return;
            }
            break;
        case Expr::Move:
        case Expr::Temporary:
            break;
        case Expr::Member:
            if (e.field_indices.empty() || e.args.empty() || !e.args[0] ||
                !runnable(e.args[0]->type, allow_type_param)) {
                refuse(e.span, "this field access");
                return;
            }
            break;
        case Expr::Index:
            if (e.args.size() != 2 || !e.args[0] || e.args[0]->type.form != Type::Array) {
                refuse(e.span, "an index of a non-array value");
                return;
            }
            break;
        case Expr::Call:
            if (is_std_meta_builtin(e, program)) {
                const std::string& method = e.instance_call->generic->name;
                if (method == "Field.name" || method == "Field.index" || method == "Field.offset" ||
                    method == "Field.annotation" || method == "Field.has" || method == "Field.is" ||
                    method == "Field.has_default" || method == "Field.default" ||
                    method == "Variant.name" || method == "Variant.tag" ||
                    method == "Variant.annotation" || method == "Variant.has" ||
                    method == "Method.name" || method == "Method.index" ||
                    method == "Method.arity" || method == "Method.has_receiver" ||
                    method == "Method.annotation" || method == "Method.has" ||
                    method == "Type.name" || method == "Type.annotation" || method == "Type.has") {
                    break;
                }
                refuse(e.span, "`meta::" + method + "` (borrows cannot run inside a `const fn`)");
                return;
            }
            if (!resolve(e)) {
                refuse(e.span, "a call to a function that is not a `const fn`");
                return;
            }
            break;
        case Expr::Initializer:
        case Expr::ArrayLiteral:
        case Expr::ArrayRepeat:
            if (!runnable(e.type, allow_type_param)) {
                refuse(e.span, "a literal of a type const fn v1 cannot hold");
                return;
            }
            break;
        case Expr::PointerMethod:
            // L-7 slice 6: `memory::size_of<T>()` / `align_of<T>()` over a type parameter
            // (a concrete one folded above).
            if (e.text == "type_id" || e.text == "meta_has_hidden" ||
                e.text == "meta_fn_annotation" || e.text == "meta_fn_has_annotation" ||
                e.text == "distinct_repr" || e.text == "enum_from_raw" ||
                (e.text == "uninit_value" && runnable(e.cast_type.get(), allow_type_param))) {
                return;
            }
            if (e.layout_query && (e.text == "size_of" || e.text == "align_of")) {
                return;
            }
            refuse(e.span, e.layout_query ? "a layout query over a type parameter (const fn v1 "
                                            "answers size_of / align_of per instance)"
                                          : "a pointer operation");
            return;
        case Expr::RawAddress:
        case Expr::Dereference:
            refuse(e.span, "a pointer operation");
            return;
        case Expr::New:
            refuse(e.span, "a heap allocation");
            return;
        case Expr::Variant: // RF2.d.6 (D1098): payload fields walk below
            if (!runnable(e.type, allow_type_param)) {
                refuse(e.span, "this enum value");
                return;
            }
            break;
        case Expr::Match:
            if (e.args.empty() || !e.args[0] || !runnable(e.args[0]->type, allow_type_param)) {
                refuse(e.span, "a match over a value const fn v1 cannot hold (it matches enums "
                               "and integers)");
                return;
            }
            for (const auto& arm : e.arms) {
                if (arm->wildcard && std::any_of(arm->symbols.begin(), arm->symbols.end(),
                                                 [](int symbol) { return symbol >= 0; })) {
                    refuse(arm->span, "a binding of the whole match value");
                    return;
                }
                locals.insert(arm->symbols.begin(), arm->symbols.end());
                if (arm->guard) {
                    expression(*arm->guard);
                }
                if (arm->body) { // D1107: an `if` arm's statements come before its value
                    statement(*arm->body);
                }
                if (arm->expr) {
                    expression(*arm->expr);
                }
            }
            break;
        default:
            refuse(e.span, "this expression");
            return;
        }
        if (e.kind == Expr::Name && !runnable(e.type, allow_type_param)) {
            refuse(e.span, "a value of a type const fn v1 cannot hold (it runs integers, floats, "
                           "bools and structs / arrays of them)");
            return;
        }
        // Folded constants returned above; any other name must be a parameter or local
        // (the Machine reads only those), not a `static` / global.
        if (e.kind == Expr::Name && !locals.contains(e.symbol)) {
            refuse(e.span, "a read of non-constant '" + e.text + "'");
            return;
        }
        for (const auto& arg : e.args) {
            if (arg) {
                expression(*arg);
            }
        }
    }
    void statement(const Stmt& st) {
        if (found) {
            return;
        }
        switch (st.kind) {
        case Stmt::Block:
            if (st.unsafe_block) {
                refuse(st.span, "an `unsafe` block");
                return;
            }
            break;
        case Stmt::Binding:
            locals.insert(st.symbol);
            break;
        case Stmt::IfLet:
            if (!runnable(st.type, allow_type_param) || !st.condition ||
                st.condition->type.reference()) {
                refuse(st.span, "a borrowed or non-constant `if let`");
                return;
            }
            locals.insert(st.symbol);
            break;
        case Stmt::ConstFor:
            locals.insert(st.symbol);
            if (st.body) {
                statement(*st.body);
            }
            return;
        case Stmt::Expression:
        case Stmt::If:
        case Stmt::While:
        case Stmt::Return:
        case Stmt::Match: // RF2.d.6: its Expr::Match walks the arms
            break;
        case Stmt::Assign: {
            // A local or a field / element chain rooted at one (slice 4b).
            const Expr* root = st.place.get();
            while (root && (root->kind == Expr::Member || root->kind == Expr::Index) &&
                   !root->args.empty()) {
                root = root->args[0].get();
            }
            if (!root || root->kind != Expr::Name) {
                refuse(st.span, "an assignment through a non-local place (const fn v1 writes "
                                "locals and their fields / elements)");
                return;
            }
            break;
        }
        case Stmt::Break:
        case Stmt::Continue:
            if (!st.label.empty()) {
                refuse(st.span, "a labeled `break` / `continue`");
                return;
            }
            break;
        case Stmt::Defer:
            refuse(st.span, "a `defer`");
            return;
        default:
            refuse(st.span, "this statement");
            return;
        }
        for (const E* e : {&st.expr, &st.condition, &st.place}) {
            if (*e) {
                expression(**e);
            }
        }
        for (const auto& child : st.statements) {
            statement(*child);
        }
        for (const S* child : {&st.body, &st.otherwise, &st.init, &st.increment}) {
            if (*child) {
                statement(**child);
            }
        }
    }
};

} // namespace

std::optional<std::pair<Span, std::string>>
refused_construct(const Function& f, const Resolve& resolve, const Program* program) {
    const bool allow_owner_param = f.owner_generics > 0;
    Subset subset{resolve, program, allow_owner_param};
    if (!runnable(f.result, allow_owner_param)) {
        subset.refuse(f.span, "a result type const fn v1 cannot hold (it returns integers, "
                              "floats, bools and structs / arrays of them)");
    }
    for (const auto& p : f.parameters) {
        if (!runnable(p.type, allow_owner_param)) {
            subset.refuse(f.span, "a parameter type const fn v1 cannot hold (it takes integers, "
                                  "floats, bools and structs / arrays of them)");
        }
        subset.locals.insert(p.symbol);
    }
    if (f.body) {
        subset.statement(*f.body);
    }
    return subset.found;
}

} // namespace crux::const_eval
