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

#include "ir/data_layout.h"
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
#include "partition/instantiator.h"
#include "partition/partition.h"
#include "sema/associated_types.h"
#include "sema/instance_types.h"
#include "sema/receiver_view.h"
#include "sema/reflection.h"
#include "sema/substitution.h"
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
      request_span_ = g.span;
      request_unit_ = owner_unit;
      root_request_ = {g.span, owner_unit};
      current_depth_ = 1;
      current_unit_ = owner_unit;
      ctx_set = true;
    }
    (void)Substitute(*sw.type);
  }
}

const Structure* Instantiator::FindStructure(const TypeName& name) const {
  if (!program_.structures) {
    return nullptr;
  }
  const auto it = program_.structures->find(name);
  return it != program_.structures->end() ? it->second : nullptr;
}

const Structure* Instantiator::FindStructureSv(std::string_view name) const {
  if (!program_.structures) {
    return nullptr;
  }
  const auto it = program_.structures->find(name);
  return it != program_.structures->end() ? it->second : nullptr;
}

const Enumeration* Instantiator::FindEnumeration(const TypeName& name) const {
  if (!program_.enumerations) {
    return nullptr;
  }
  const auto it = program_.enumerations->find(name);
  return it != program_.enumerations->end() ? it->second : nullptr;
}

const Enumeration* Instantiator::FindEnumerationSv(
    std::string_view name) const {
  if (!program_.enumerations) {
    return nullptr;
  }
  const auto it = program_.enumerations->find(name);
  return it != program_.enumerations->end() ? it->second : nullptr;
}

std::optional<size_t> Instantiator::CreateMemoized(
    const Function* tmpl, std::vector<Type> args, size_t owner_unit,
    std::string_view expected_link) {
  auto call = std::make_shared<InstanceCall>();
  call->generic = tmpl;
  call->args = std::move(args);
  unit_of_[tmpl] = owner_unit;
  const size_t idx = Create({call, tmpl->span, owner_unit, 1});
  if (Bailed() || idx >= result_.instances.size() ||
      !result_.instances[idx] ||
      result_.instances[idx]->link_name != expected_link) {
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
  request_span_ = g.span;
  request_unit_ = owner_unit;
  root_request_ = {g.span, owner_unit};
  current_depth_ = 1;
  current_unit_ = owner_unit;
  auto f = std::make_unique<Function>();
  f->name = g.name;
  f->link_name = std::string(link_name);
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
  f->instance = true;
  f->result = Substitute(g.result);
  f->parameters.reserve(g.parameters.size());
  for (const auto& p : g.parameters) {
    auto copy = p;
    copy.type = Substitute(p.type);
    f->parameters.push_back(std::move(copy));
  }
  if (!f->linear_consumer && g.receiver && g.owner_generics &&
      !f->parameters.empty()) {
    const auto& self = f->parameters.front().type;
    if (self.form == Type::Named && self.traits && self.traits->linear_root) {
      if (const Structure* owner = FindStructure(self.name);
          owner && owner->instance_of) {
        const auto& decl = *owner->instance_of;
        f->linear_consumer =
            !decl.linear && !decl.ref_struct &&
            decl.module_name == program_.units[current_unit_]->module.name;
      }
    }
  }
  if (f->receiver_view_written) {
    if (!writable_program_) {
      RequestSerialBail("rcv");
      return f;
    }
    resolve_receiver_view(*program_.units[current_unit_]->source, program_, *f);
  }
  f->replaces_parameters = g.replaces_parameters;
  f->replacement_spans = g.replacement_spans;
  f->replacement_calls = g.replacement_calls;
  f->partial_moves = g.partial_moves;
  return f;
}

void Instantiator::CloneMemoBody(Function& f, const Function& g,
                                 const std::vector<Type>& args,
                                 size_t owner_unit, int next_sym_val) {
  generic_ = &g;
  arguments_ = &args;
  current_ = 0;
  request_span_ = g.span;
  request_unit_ = owner_unit;
  root_request_ = {g.span, owner_unit};
  current_depth_ = 1;
  current_unit_ = owner_unit;
  next_symbol_ = next_sym_val;
  if (Bailed() || !g.body) {
    return;
  }
  active_partial_moves_ = &f.partial_moves;
  f.body = Clone(*g.body);
  active_partial_moves_ = nullptr;
}

void Instantiator::MergeStorage(const Instantiator& other) {
  for (const auto& [k, v] : other.structural_storage_) {
    structural_storage_.try_emplace(k, v);
  }
}

}  // namespace Agni
