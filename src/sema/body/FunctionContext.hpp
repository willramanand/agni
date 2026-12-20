#pragma once

#include <array>
#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "model/Ast.hpp"
#include "model/Type.hpp"
#include "sema/body/BindingScopes.hpp"
#include "source/Span.hpp"

namespace Agni
{

struct GenericParam;
struct Function;
struct Field;

// Only the state isolated while checking a lifted closure belongs here.
// The outer checker retains symbol IDs, declarations and accumulated calls.
struct FunctionContext
{
    bool m_OwningClosureContext = false;
    BindingScopes m_Scopes;
    std::vector<const GenericParam*> m_ConstForParams;
    bool m_AllowMetaReceiver = false;
    // CI.3 (D-CI3-2): set while method_or_field looks up `v.f(..)`; find_method
    // then answers a fn-pointer field `f` with no method `f` by storing the field
    // here, not E0102.
    const Field** m_CallableFieldProbe = nullptr;
    bool m_IfStatementFormNeeded = false; // D1121 (value_match_block_arm)
    bool m_ConstantInitializer = false;
    bool m_RepeatInStaticOrConst = false;
    // Set while generic_call infers from an argument's hint: a nested generic
    // call's own parameters then hint nothing (see hint()).
    bool m_InferHint = false;
    // Unsized `T[]` places exist only as the base of an index, length, slice or
    // borrow.
    bool m_AllowUnsized = false;
    bool m_GenericOperator = false; // generic_call on an operator's method (`a == b`, generic owner)
    // One entry per enclosing loop: whether a `break` targets it, its L5 label
    // (empty = none) and whether a labeled jump names it.
    struct LoopFrame
    {
        bool m_Broke = false;
        bool m_LabelUsed = false;
        std::string_view m_Label;
    };
    std::vector<LoopFrame> m_LoopBreaks;
    Type m_Result;
    // Keep the source statement as rewrites insert helper statements around it.
    // A bare early return may precede the value that determines the result.
    struct InferredReturn
    {
        const Stmt* m_Site = nullptr;
        std::optional<Span> m_VoidReturn;
    } m_InferredReturn;
    // The function whose body is being checked (null outside bodies: constants,
    // defaults).
    Function* m_CurrentFunction = nullptr;
    // The expression statement being checked: the one place a block
    // `static_assert` may sit.
    const Expr* m_AssertStatement = nullptr;
    // SO.2 slice 2 (W0921): the argument / returned value being checked against a
    // fixed type (non-generic parameter, function result). Only there is a
    // written widening `as` redundant: a generic parameter infers from the cast,
    // an arithmetic operand computes in its type.
    struct ConversionSite
    {
        const Expr* m_Value = nullptr;
        const E* m_Slot = nullptr;          // stays valid when expand_name replaces the node
        const Function* m_Callee = nullptr; // null on a return
        bool m_Returned = false;            // includes arguments that supply a returned loan
    } m_CastSite;
    // `scopes` index where the current body's own scopes start (below it: module
    // constants).
    size_t m_ScopeFloor = 1;
    // Nesting of `unsafe { }` blocks around the statement being checked (D556).
    size_t m_UnsafeDepth = 0;
    // L7.7: nesting of `defer` bodies and the loop stack depth on entry to the
    // innermost `defer`.
    size_t m_DeferDepth = 0;
    size_t m_DeferLoopFloor = 0;
    // Whether the current Expr::Kind::Name is the direct operand of await.
    bool m_AllowAsyncLetAwait = false;
    // H7.4 (spec 15 SIMD rule 7): the literal names of each enclosing
    // `if (arch::has_feature("x") && ..)` then-block.
    std::vector<std::vector<std::string>> m_FeatureGuards;
    // H7.4 slice 2: names an exiting `if` just proved for the statements after
    // it.
    std::vector<std::string> m_ExitGuard;
    // D1121: the `if` expressions checked so far that take their statement form,
    // innermost first; the block holding the statement rewrites them
    // (if_statement_form).
    std::vector<Expr*> m_StatementForms;
    mutable std::array<std::unordered_map<const Expr*, std::optional<Type>>, 2> m_HintCache;
};

} // namespace Agni
