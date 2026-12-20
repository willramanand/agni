#ifndef AGNI_SRC_SEMA_BODY_FUNCTION_CONTEXT_H_
#define AGNI_SRC_SEMA_BODY_FUNCTION_CONTEXT_H_

#include <array>
#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "model/Ast.hpp"
#include "model/Type.hpp"
#include "sema/body/binding_scopes.h"
#include "source/Span.hpp"

namespace Agni {

struct GenericParam;
struct Function;
struct Field;

// Only the state isolated while checking a lifted closure belongs here.
// The outer checker retains symbol IDs, declarations and accumulated calls.
struct FunctionContext {
  bool owning_closure_context = false;
  BindingScopes scopes;
  std::vector<const GenericParam*> const_for_params;
  bool allow_meta_receiver = false;
  // CI.3 (D-CI3-2): set while method_or_field looks up `v.f(..)`; find_method
  // then answers a fn-pointer field `f` with no method `f` by storing the field
  // here, not E0102.
  const Field** callable_field_probe = nullptr;
  bool if_statement_form_needed = false;  // D1121 (value_match_block_arm)
  bool constant_initializer = false;
  bool repeat_in_static_or_const = false;
  // Set while generic_call infers from an argument's hint: a nested generic
  // call's own parameters then hint nothing (see hint()).
  bool infer_hint = false;
  // Unsized `T[]` places exist only as the base of an index, length, slice or
  // borrow.
  bool allow_unsized = false;
  bool generic_operator =
      false;  // generic_call on an operator's method (`a == b`, generic owner)
  // One entry per enclosing loop: whether a `break` targets it, its L5 label
  // (empty = none) and whether a labeled jump names it.
  struct LoopFrame {
    bool broke = false;
    bool label_used = false;
    std::string_view label;
  };
  std::vector<LoopFrame> loop_breaks;
  Type result;
  // Keep the source statement as rewrites insert helper statements around it.
  // A bare early return may precede the value that determines the result.
  struct InferredReturn {
    const Stmt* site = nullptr;
    std::optional<Span> void_return;
  } inferred_return;
  // The function whose body is being checked (null outside bodies: constants,
  // defaults).
  Function* current_function = nullptr;
  // The expression statement being checked: the one place a block
  // `static_assert` may sit.
  const Expr* assert_statement = nullptr;
  // SO.2 slice 2 (W0921): the argument / returned value being checked against a
  // fixed type (non-generic parameter, function result). Only there is a
  // written widening `as` redundant: a generic parameter infers from the cast,
  // an arithmetic operand computes in its type.
  struct ConversionSite {
    const Expr* value = nullptr;
    const E* slot = nullptr;  // stays valid when expand_name replaces the node
    const Function* callee = nullptr;  // null on a return
    bool returned = false;  // includes arguments that supply a returned loan
  } cast_site;
  // `scopes` index where the current body's own scopes start (below it: module
  // constants).
  size_t scope_floor = 1;
  // Nesting of `unsafe { }` blocks around the statement being checked (D556).
  size_t unsafe_depth = 0;
  // L7.7: nesting of `defer` bodies and the loop stack depth on entry to the
  // innermost `defer`.
  size_t defer_depth = 0;
  size_t defer_loop_floor = 0;
  // Whether the current Expr::Kind::Name is the direct operand of await.
  bool allow_async_let_await = false;
  // H7.4 (spec 15 SIMD rule 7): the literal names of each enclosing
  // `if (arch::has_feature("x") && ..)` then-block.
  std::vector<std::vector<std::string>> feature_guards;
  // H7.4 slice 2: names an exiting `if` just proved for the statements after
  // it.
  std::vector<std::string> exit_guard;
  // D1121: the `if` expressions checked so far that take their statement form,
  // innermost first; the block holding the statement rewrites them
  // (if_statement_form).
  std::vector<Expr*> statement_forms;
  mutable std::array<std::unordered_map<const Expr*, std::optional<Type>>, 2>
      hint_cache;
};

}  // namespace Agni

#endif  // AGNI_SRC_SEMA_BODY_FUNCTION_CONTEXT_H_
