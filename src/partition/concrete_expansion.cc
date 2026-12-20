#include <cstddef>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "ir/data_layout.h"
#include "model/Ast.hpp"
#include "model/Display.hpp"
#include "model/Function.hpp"
#include "model/GenericParam.hpp"
#include "model/StorageLayout.hpp"
#include "model/StorePlan.hpp"
#include "model/Type.hpp"
#include "model/TypeEncoding.hpp"
#include "model/WideConstant.hpp"
#include "partition/instance_queries.h"
#include "partition/instantiator.h"
#include "partition/partition.h"
#include "sema/receiver_view.h"
#include "sema/reflection.h"
#include "sema/substitution.h"
#include "source/Span.hpp"

namespace Agni {

const Function* Instantiator::ExpandConcrete(const Function& g, size_t unit) {
  if (Bailed()) {
    return &g;
  }
  generic_ = nullptr;
  arguments_ = nullptr;
  current_ = 0;
  current_depth_ = 1;
  current_unit_ = unit;
  request_span_ = g.span;
  request_unit_ = unit;
  struct ConcreteGuard {
    bool& flag;
    bool prev;
    ~ConcreteGuard() { flag = prev; }
  } concrete_guard{expanding_concrete_, expanding_concrete_};
  expanding_concrete_ = true;
  auto f = std::make_unique<Function>();
  f->name = g.name;
  f->link_name = g.link_name;
  f->inline_hint = g.inline_hint;
  f->borrow_from = g.borrow_from;
  f->borrow_source = g.borrow_source;
  f->borrow_from_fields = g.borrow_from_fields;
  f->borrow_from_more = g.borrow_from_more;
  f->borrow_sources_more = g.borrow_sources_more;
  f->borrow_field = g.borrow_field;
  f->borrow_carried = g.borrow_carried;
  f->store_into = g.store_into;
  f->store_result = g.store_result;
  f->receiver_view_written = g.receiver_view_written;
  f->receiver_view_span = g.receiver_view_span;
  f->receiver_view_entries = g.receiver_view_entries;
  f->exported_receiver_view = g.exported_receiver_view;
  f->inferred_receiver_view = g.inferred_receiver_view;
  f->span = g.span;
  f->receiver = g.receiver;
  f->unsafe_function = g.unsafe_function;
  f->user_annotations = g.user_annotations;
  f->target_features = g.target_features;
  f->c_abi = g.c_abi;
  f->abi = g.abi;
  f->never_result = g.never_result;
  f->fresh_loan = g.fresh_loan;
  f->carried_view = g.carried_view;
  f->linear_consumer = g.linear_consumer;
  f->scope_body = g.scope_body;
  f->test = g.test;
  f->bench = g.bench;
  f->result = g.result;
  f->parameters = g.parameters;
  f->replaces_parameters = g.replaces_parameters;
  f->replacement_spans = g.replacement_spans;
  f->replacement_calls = g.replacement_calls;
  f->partial_moves = g.partial_moves;
  next_symbol_ = CachedMaxSymbol(g) + 1;
  active_partial_moves_ = &f->partial_moves;
  f->body = Clone(*g.body);
  active_partial_moves_ = nullptr;
  if (Bailed()) {
    return &g;
  }
  const Function* ptr = f.get();
  result_.expanded_functions.push_back(std::move(f));
  result_.expanded_units.push_back(unit);
  return ptr;
}

int Instantiator::CachedMaxSymbol(const Function& g) {
  if (const auto it = max_sym_cache_.find(&g); it != max_sym_cache_.end()) {
    return it->second;
  }
  const int val = MaxSymbolInFn(g);
  max_sym_cache_.emplace(&g, val);
  return val;
}

int Instantiator::RemapSymbol(int sym) const {
  if (sym < 0) {
    return sym;
  }
  for (auto it = symbol_remaps_.rbegin(); it != symbol_remaps_.rend(); ++it) {
    if (const auto found = it->find(sym); found != it->end()) {
      return found->second;
    }
  }
  return sym;
}

int Instantiator::DeclareRemappedSymbol(int sym) {
  if (symbol_remaps_.empty() || sym < 0) {
    return sym;
  }
  const int fresh = next_symbol_++;
  symbol_remaps_.back()[sym] = fresh;
  if (active_partial_moves_) {
    const size_t n = active_partial_moves_->size();
    for (size_t i = 0; i < n; ++i) {
      if ((*active_partial_moves_)[i].first == sym) {
        active_partial_moves_->emplace_back(fresh,
                                            (*active_partial_moves_)[i].second);
      }
    }
  }
  return fresh;
}

}  // namespace Agni
