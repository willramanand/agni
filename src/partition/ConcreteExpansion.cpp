#include <cstddef>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "ir/DataLayout.hpp"
#include "model/Ast.hpp"
#include "model/Display.hpp"
#include "model/Function.hpp"
#include "model/GenericParam.hpp"
#include "model/StorageLayout.hpp"
#include "model/StorePlan.hpp"
#include "model/Type.hpp"
#include "model/TypeEncoding.hpp"
#include "model/WideConstant.hpp"
#include "partition/InstanceQueries.hpp"
#include "partition/Instantiator.hpp"
#include "partition/Partition.hpp"
#include "sema/ReceiverView.hpp"
#include "sema/Reflection.hpp"
#include "sema/Substitution.hpp"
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
  request_span_ = g.m_Span;
  request_unit_ = unit;
  struct ConcreteGuard {
    bool& flag;
    bool prev;
    ~ConcreteGuard() { flag = prev; }
  } concrete_guard{expanding_concrete_, expanding_concrete_};
  expanding_concrete_ = true;
  auto f = std::make_unique<Function>();
  f->m_Name = g.m_Name;
  f->m_LinkName = g.m_LinkName;
  f->m_InlineHint = g.m_InlineHint;
  f->m_BorrowFrom = g.m_BorrowFrom;
  f->m_BorrowSource = g.m_BorrowSource;
  f->m_BorrowFromFields = g.m_BorrowFromFields;
  f->m_BorrowFromMore = g.m_BorrowFromMore;
  f->m_BorrowSourcesMore = g.m_BorrowSourcesMore;
  f->m_BorrowField = g.m_BorrowField;
  f->m_BorrowCarried = g.m_BorrowCarried;
  f->m_StoreInto = g.m_StoreInto;
  f->m_StoreResult = g.m_StoreResult;
  f->m_ReceiverViewWritten = g.m_ReceiverViewWritten;
  f->m_ReceiverViewSpan = g.m_ReceiverViewSpan;
  f->m_ReceiverViewEntries = g.m_ReceiverViewEntries;
  f->m_ExportedReceiverView = g.m_ExportedReceiverView;
  f->m_InferredReceiverView = g.m_InferredReceiverView;
  f->m_Span = g.m_Span;
  f->m_Receiver = g.m_Receiver;
  f->m_UnsafeFunction = g.m_UnsafeFunction;
  f->m_UserAnnotations = g.m_UserAnnotations;
  f->m_TargetFeatures = g.m_TargetFeatures;
  f->m_CAbi = g.m_CAbi;
  f->m_Abi = g.m_Abi;
  f->m_NeverResult = g.m_NeverResult;
  f->m_FreshLoan = g.m_FreshLoan;
  f->m_CarriedView = g.m_CarriedView;
  f->m_LinearConsumer = g.m_LinearConsumer;
  f->m_ScopeBody = g.m_ScopeBody;
  f->m_Test = g.m_Test;
  f->m_Bench = g.m_Bench;
  f->m_Result = g.m_Result;
  f->m_Parameters = g.m_Parameters;
  f->m_ReplacesParameters = g.m_ReplacesParameters;
  f->m_ReplacementSpans = g.m_ReplacementSpans;
  f->m_ReplacementCalls = g.m_ReplacementCalls;
  f->m_PartialMoves = g.m_PartialMoves;
  next_symbol_ = CachedMaxSymbol(g) + 1;
  active_partial_moves_ = &f->m_PartialMoves;
  f->m_Body = Clone(*g.m_Body);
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
