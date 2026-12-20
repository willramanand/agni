#include "sema/const_eval/Internal.hpp"

#include <algorithm>
#include <optional>
#include <string>
#include <unordered_set>
#include <utility>

namespace Agni::const_eval {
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
        if (found || e.m_Constant || e.m_FloatingConstant) {
            return;
        }
        switch (e.m_Kind) {
        case Expr::Kind::Integer:
        case Expr::Kind::Boolean:
        case Expr::Kind::Null:
        case Expr::Kind::OptionalTest:
        case Expr::Kind::Name:
            break;
        case Expr::Kind::Present:
            if (e.m_Args.size() != 1 || !e.m_Args[0] || !runnable(e.m_Type, allow_type_param)) {
                refuse(e.m_Span, "this optional value");
                return;
            }
            break;
        case Expr::Kind::PlaceValue:
            if (e.m_Args.size() > 1) {
                refuse(e.m_Span, "this expression");
                return;
            }
            break;
        case Expr::Kind::Float:
            break;
        case Expr::Kind::Unary:
        case Expr::Kind::Binary:
        case Expr::Kind::Cast:
            if (!scalar(e.m_Type) || (!e.m_Args.empty() && e.m_Args[0] && !scalar(e.m_Args[0]->m_Type))) {
                refuse(e.m_Span, "a non-scalar operand (const fn v1 operators take integers, "
                               "floats and bools)");
                return;
            }
            break;
        case Expr::Kind::Move:
        case Expr::Kind::Temporary:
            break;
        case Expr::Kind::Member:
            if (e.m_FieldIndices.empty() || e.m_Args.empty() || !e.m_Args[0] ||
                !runnable(e.m_Args[0]->m_Type, allow_type_param)) {
                refuse(e.m_Span, "this field access");
                return;
            }
            break;
        case Expr::Kind::Index:
            if (e.m_Args.size() != 2 || !e.m_Args[0] || e.m_Args[0]->m_Type.m_Form != Type::Form::Array) {
                refuse(e.m_Span, "an index of a non-array value");
                return;
            }
            break;
        case Expr::Kind::Call:
            if (is_std_meta_builtin(e, program)) {
                const std::string& method = e.m_InstanceCall->m_Generic->m_Name;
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
                refuse(e.m_Span, "`meta::" + method + "` (borrows cannot run inside a `const fn`)");
                return;
            }
            if (!resolve(e)) {
                refuse(e.m_Span, "a call to a function that is not a `const fn`");
                return;
            }
            break;
        case Expr::Kind::Initializer:
        case Expr::Kind::ArrayLiteral:
        case Expr::Kind::ArrayRepeat:
            if (!runnable(e.m_Type, allow_type_param)) {
                refuse(e.m_Span, "a literal of a type const fn v1 cannot hold");
                return;
            }
            break;
        case Expr::Kind::PointerMethod:
            // L-7 slice 6: `memory::size_of<T>()` / `align_of<T>()` over a type parameter
            // (a concrete one folded above).
            if (e.m_Text == "type_id" || e.m_Text == "meta_has_hidden" ||
                e.m_Text == "meta_fn_annotation" || e.m_Text == "meta_fn_has_annotation" ||
                e.m_Text == "distinct_repr" || e.m_Text == "enum_from_raw" ||
                (e.m_Text == "uninit_value" && runnable(e.m_CastType.Get(), allow_type_param))) {
                return;
            }
            if (e.m_LayoutQuery && (e.m_Text == "size_of" || e.m_Text == "align_of")) {
                return;
            }
            refuse(e.m_Span, e.m_LayoutQuery ? "a layout query over a type parameter (const fn v1 "
                                            "answers size_of / align_of per instance)"
                                          : "a pointer operation");
            return;
        case Expr::Kind::RawAddress:
        case Expr::Kind::Dereference:
            refuse(e.m_Span, "a pointer operation");
            return;
        case Expr::Kind::New:
            refuse(e.m_Span, "a heap allocation");
            return;
        case Expr::Kind::Variant: // RF2.d.6 (D1098): payload fields walk below
            if (!runnable(e.m_Type, allow_type_param)) {
                refuse(e.m_Span, "this enum value");
                return;
            }
            break;
        case Expr::Kind::Match:
            if (e.m_Args.empty() || !e.m_Args[0] || !runnable(e.m_Args[0]->m_Type, allow_type_param)) {
                refuse(e.m_Span, "a match over a value const fn v1 cannot hold (it matches enums "
                               "and integers)");
                return;
            }
            for (const auto& arm : e.m_Arms) {
                if (arm->m_Wildcard && std::any_of(arm->m_Symbols.begin(), arm->m_Symbols.end(),
                                                 [](int symbol) { return symbol >= 0; })) {
                    refuse(arm->m_Span, "a binding of the whole match value");
                    return;
                }
                locals.insert(arm->m_Symbols.begin(), arm->m_Symbols.end());
                if (arm->m_Guard) {
                    expression(*arm->m_Guard);
                }
                if (arm->m_Body) { // D1107: an `if` arm's statements come before its value
                    statement(*arm->m_Body);
                }
                if (arm->m_Expr) {
                    expression(*arm->m_Expr);
                }
            }
            break;
        default:
            refuse(e.m_Span, "this expression");
            return;
        }
        if (e.m_Kind == Expr::Kind::Name && !runnable(e.m_Type, allow_type_param)) {
            refuse(e.m_Span, "a value of a type const fn v1 cannot hold (it runs integers, floats, "
                           "bools and structs / arrays of them)");
            return;
        }
        // Folded constants returned above; any other name must be a parameter or local
        // (the Machine reads only those), not a `static` / global.
        if (e.m_Kind == Expr::Kind::Name && !locals.contains(e.m_Symbol)) {
            refuse(e.m_Span, "a read of non-constant '" + e.m_Text + "'");
            return;
        }
        for (const auto& arg : e.m_Args) {
            if (arg) {
                expression(*arg);
            }
        }
    }
    void statement(const Stmt& st) {
        if (found) {
            return;
        }
        switch (st.m_Kind) {
        case Stmt::Kind::Block:
            if (st.m_UnsafeBlock) {
                refuse(st.m_Span, "an `unsafe` block");
                return;
            }
            break;
        case Stmt::Kind::Binding:
            locals.insert(st.m_Symbol);
            break;
        case Stmt::Kind::IfLet:
            if (!runnable(st.m_Type, allow_type_param) || !st.m_Condition ||
                st.m_Condition->m_Type.Reference()) {
                refuse(st.m_Span, "a borrowed or non-constant `if let`");
                return;
            }
            locals.insert(st.m_Symbol);
            break;
        case Stmt::Kind::ConstFor:
            locals.insert(st.m_Symbol);
            if (st.m_Body) {
                statement(*st.m_Body);
            }
            return;
        case Stmt::Kind::Expression:
        case Stmt::Kind::If:
        case Stmt::Kind::While:
        case Stmt::Kind::Return:
        case Stmt::Kind::Match: // RF2.d.6: its Expr::Kind::Match walks the arms
            break;
        case Stmt::Kind::Assign: {
            // A local or a field / element chain rooted at one (slice 4b).
            const Expr* root = st.m_Place.Get();
            while (root && (root->m_Kind == Expr::Kind::Member || root->m_Kind == Expr::Kind::Index) &&
                   !root->m_Args.empty()) {
                root = root->m_Args[0].Get();
            }
            if (!root || root->m_Kind != Expr::Kind::Name) {
                refuse(st.m_Span, "an assignment through a non-local place (const fn v1 writes "
                                "locals and their fields / elements)");
                return;
            }
            break;
        }
        case Stmt::Kind::Break:
        case Stmt::Kind::Continue:
            if (!st.m_Label.Empty()) {
                refuse(st.m_Span, "a labeled `break` / `continue`");
                return;
            }
            break;
        case Stmt::Kind::Defer:
            refuse(st.m_Span, "a `defer`");
            return;
        default:
            refuse(st.m_Span, "this statement");
            return;
        }
        for (const E* e : {&st.m_Expr, &st.m_Condition, &st.m_Place}) {
            if (*e) {
                expression(**e);
            }
        }
        for (const auto& child : st.m_Statements) {
            statement(*child);
        }
        for (const S* child : {&st.m_Body, &st.m_Otherwise, &st.m_Init, &st.m_Increment}) {
            if (*child) {
                statement(**child);
            }
        }
    }
};

} // namespace

std::optional<std::pair<Span, std::string>>
refused_construct(const Function& f, const Resolve& resolve, const Program* program) {
    const bool allow_owner_param = f.m_OwnerGenerics > 0;
    Subset subset{resolve, program, allow_owner_param};
    if (!runnable(f.m_Result, allow_owner_param)) {
        subset.refuse(f.m_Span, "a result type const fn v1 cannot hold (it returns integers, "
                              "floats, bools and structs / arrays of them)");
    }
    for (const auto& p : f.m_Parameters) {
        if (!runnable(p.m_Type, allow_owner_param)) {
            subset.refuse(f.m_Span, "a parameter type const fn v1 cannot hold (it takes integers, "
                                  "floats, bools and structs / arrays of them)");
        }
        subset.locals.insert(p.m_Symbol);
    }
    if (f.m_Body) {
        subset.statement(*f.m_Body);
    }
    return subset.found;
}

} // namespace Agni::const_eval
