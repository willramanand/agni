#include <cstddef>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "ir/DataLayout.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Display.hpp"
#include "model/Function.hpp"
#include "model/GenericParam.hpp"
#include "model/Program.hpp"
#include "model/StorageLayout.hpp"
#include "model/StorePlan.hpp"
#include "model/Type.hpp"
#include "model/TypeEncoding.hpp"
#include "model/TypeName.hpp"
#include "model/Unit.hpp"
#include "model/WideConstant.hpp"
#include "partition/Instantiator.hpp"
#include "partition/Partition.hpp"
#include "sema/AssociatedTypes.hpp"
#include "sema/InstanceTypes.hpp"
#include "sema/ReceiverView.hpp"
#include "sema/Reflection.hpp"
#include "sema/Substitution.hpp"
#include "source/Span.hpp"

namespace Agni {

void Instantiator::PrewarmMemoTypes(
    const Function& g, const std::vector<Type>& args, size_t owner_unit,
    const std::vector<ParamWarmSpec>& specs,
    const std::vector<std::string>& encoded_args,
    std::unordered_map<const void*, std::unordered_set<std::string_view>>&
        warmed_single) {
  if (specs.empty()) {
    return;
  }
  bool ctx_set = false;
  for (const auto& sw : specs) {
    if (!sw.type) {
      continue;
    }
    if (sw.owner_decl && sw.single_arg_idx >= 0) {
      const size_t arg_idx = static_cast<size_t>(sw.single_arg_idx);
      if (arg_idx < encoded_args.size() &&
          !warmed_single[sw.owner_decl].emplace(encoded_args[arg_idx]).second) {
        continue;
      }
    }
    if (!ctx_set) {
      generic_ = &g;
      arguments_ = &args;
      current_ = 0;
      request_span_ = g.m_Span;
      request_unit_ = owner_unit;
      root_request_ = {g.m_Span, owner_unit};
      current_depth_ = 1;
      current_unit_ = owner_unit;
      ctx_set = true;
    }
    (void)Substitute(*sw.type);
  }
}

const Structure* Instantiator::FindStructure(const TypeName& name) const {
  if (!program_.m_Structures) {
    return nullptr;
  }
  const auto it = program_.m_Structures->find(name);
  return it != program_.m_Structures->end() ? it->second : nullptr;
}

const Structure* Instantiator::FindStructureSv(std::string_view name) const {
  if (!program_.m_Structures) {
    return nullptr;
  }
  const auto it = program_.m_Structures->find(name);
  return it != program_.m_Structures->end() ? it->second : nullptr;
}

const Enumeration* Instantiator::FindEnumeration(const TypeName& name) const {
  if (!program_.m_Enumerations) {
    return nullptr;
  }
  const auto it = program_.m_Enumerations->find(name);
  return it != program_.m_Enumerations->end() ? it->second : nullptr;
}

const Enumeration* Instantiator::FindEnumerationSv(
    std::string_view name) const {
  if (!program_.m_Enumerations) {
    return nullptr;
  }
  const auto it = program_.m_Enumerations->find(name);
  return it != program_.m_Enumerations->end() ? it->second : nullptr;
}

std::optional<size_t> Instantiator::CreateMemoized(
    const Function* tmpl, std::vector<Type> args, size_t owner_unit,
    std::string_view expected_link) {
  auto call = std::make_shared<InstanceCall>();
  call->m_Generic = tmpl;
  call->m_Args = std::move(args);
  unit_of_[tmpl] = owner_unit;
  const size_t idx = Create({call, tmpl->m_Span, owner_unit, 1});
  if (Bailed() || idx >= result_.instances.size() ||
      !result_.instances[idx] ||
      result_.instances[idx]->m_LinkName != expected_link) {
    return std::nullopt;
  }
  return idx;
}

std::unique_ptr<Function> Instantiator::CreateMemoShell(
    const Function& g, const std::vector<Type>& args, size_t owner_unit,
    std::string_view link_name) {
  generic_ = &g;
  arguments_ = &args;
  current_ = 0;
  request_span_ = g.m_Span;
  request_unit_ = owner_unit;
  root_request_ = {g.m_Span, owner_unit};
  current_depth_ = 1;
  current_unit_ = owner_unit;
  auto f = std::make_unique<Function>();
  f->m_Name = g.m_Name;
  f->m_LinkName = std::string(link_name);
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
  f->m_Instance = true;
  f->m_Result = Substitute(g.m_Result);
  f->m_Parameters.reserve(g.m_Parameters.size());
  for (const auto& p : g.m_Parameters) {
    auto copy = p;
    copy.m_Type = Substitute(p.m_Type);
    f->m_Parameters.push_back(std::move(copy));
  }
  if (!f->m_LinearConsumer && g.m_Receiver && g.m_OwnerGenerics &&
      !f->m_Parameters.empty()) {
    const auto& self = f->m_Parameters.front().m_Type;
    if (self.m_Form == Type::Form::Named && self.m_Traits && self.m_Traits->m_LinearRoot) {
      if (const Structure* owner = FindStructure(self.m_Name);
          owner && owner->m_InstanceOf) {
        const auto& decl = *owner->m_InstanceOf;
        f->m_LinearConsumer =
            !decl.m_Linear && !decl.m_RefStruct &&
            decl.m_ModuleName == program_.m_Units[current_unit_]->m_Module.m_Name;
      }
    }
  }
  if (f->m_ReceiverViewWritten) {
    if (!writable_program_) {
      RequestSerialBail("rcv");
      return f;
    }
    ResolveReceiverView(*program_.m_Units[current_unit_]->m_Source, program_, *f);
  }
  f->m_ReplacesParameters = g.m_ReplacesParameters;
  f->m_ReplacementSpans = g.m_ReplacementSpans;
  f->m_ReplacementCalls = g.m_ReplacementCalls;
  f->m_PartialMoves = g.m_PartialMoves;
  return f;
}

void Instantiator::CloneMemoBody(Function& f, const Function& g,
                                 const std::vector<Type>& args,
                                 size_t owner_unit, int next_sym_val) {
  generic_ = &g;
  arguments_ = &args;
  current_ = 0;
  request_span_ = g.m_Span;
  request_unit_ = owner_unit;
  root_request_ = {g.m_Span, owner_unit};
  current_depth_ = 1;
  current_unit_ = owner_unit;
  next_symbol_ = next_sym_val;
  if (Bailed() || !g.m_Body) {
    return;
  }
  active_partial_moves_ = &f.m_PartialMoves;
  f.m_Body = Clone(*g.m_Body);
  active_partial_moves_ = nullptr;
}

void Instantiator::MergeStorage(const Instantiator& other) {
  for (const auto& [k, v] : other.structural_storage_) {
    structural_storage_.try_emplace(k, v);
  }
}

}  // namespace Agni
