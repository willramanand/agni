#include "sema/body/ClosureScope.hpp"

#include <memory>
#include <utility>

#include "sema/body/FunctionContext.hpp"

namespace Agni {

ClosureScope::ClosureScope(FunctionContext& context)
    : active_(context), saved_(std::make_unique<FunctionContext>()) {
  Exchange();
}

ClosureScope::~ClosureScope() { Exchange(); }

void ClosureScope::Exchange() noexcept {
  // Swap the pools first, then return the live module map to the current body.
  using std::swap;
  swap(active_.scopes, saved_->scopes);
  swap(active_.scopes.ModuleScope(), saved_->scopes.ModuleScope());
  swap(active_.current_function, saved_->current_function);
  swap(active_.result, saved_->result);
  swap(active_.inferred_return, saved_->inferred_return);
  swap(active_.scope_floor, saved_->scope_floor);
  swap(active_.unsafe_depth, saved_->unsafe_depth);
  swap(active_.defer_depth, saved_->defer_depth);
  swap(active_.defer_loop_floor, saved_->defer_loop_floor);
  swap(active_.loop_breaks, saved_->loop_breaks);
  swap(active_.feature_guards, saved_->feature_guards);
  swap(active_.exit_guard, saved_->exit_guard);
  swap(active_.const_for_params, saved_->const_for_params);
  swap(active_.allow_meta_receiver, saved_->allow_meta_receiver);
  swap(active_.allow_async_let_await, saved_->allow_async_let_await);
  swap(active_.callable_field_probe, saved_->callable_field_probe);
  swap(active_.if_statement_form_needed, saved_->if_statement_form_needed);
  swap(active_.statement_forms, saved_->statement_forms);
  swap(active_.constant_initializer, saved_->constant_initializer);
  swap(active_.repeat_in_static_or_const, saved_->repeat_in_static_or_const);
  swap(active_.infer_hint, saved_->infer_hint);
  swap(active_.allow_unsized, saved_->allow_unsized);
  swap(active_.generic_operator, saved_->generic_operator);
  swap(active_.assert_statement, saved_->assert_statement);
  swap(active_.cast_site, saved_->cast_site);
  swap(active_.hint_cache, saved_->hint_cache);
  swap(active_.owning_closure_context, saved_->owning_closure_context);
}

}  // namespace Agni
