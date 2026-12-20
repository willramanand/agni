#include "model/BodySummaries.hpp"

#include <cstddef>
#include <string>
#include <string_view>
#include <utility>

#include "model/Ast.hpp"
#include "model/BodyEffects.hpp"
#include "model/Function.hpp"
#include "model/Program.hpp"
#include "model/StatementQueries.hpp"
#include "model/Unit.hpp"
#include "source/Span.hpp"

namespace Agni {

std::string_view SummaryExclusion(const Function& f) {
  if (!f.generics.empty() || f.owner_generics != 0) {
    return "generic";
  }
  if (f.const_fn) {
    return "const";
  }
  if (f.async_function) {
    return "async";
  }
  if (f.closure) {
    return "closure";
  }
  if (f.instance) {
    return "instance";
  }
  if (!f.body) {
    return "no_body";
  }
  if (ContainsConstFor(*f.body)) {
    return "const_for";
  }
  // inline_projection needs one `return` statement; anything that shape stays
  // checked.
  if (f.body->kind == Stmt::Block && f.body->statements.size() == 1 &&
      f.body->statements[0] && f.body->statements[0]->kind == Stmt::Return) {
    return "single_return";
  }
  return {};
}

bool SummaryPlainFunction(const Function& f) {
  return SummaryExclusion(f).empty();
}

void SummaryObservation::Record(const Function& function, BodyEffects effects) {
  if (first == SummaryEffect::kCount) {
    first = effects.first;
    first_function = function.name;
  }
  auto& stored = functions[function.link_name];
  if (stored.kinds.none()) {
    stored.first = effects.first;
  }
  stored.kinds |= effects.kinds;
}

bool BodySummaries::CommitPendingEffects(std::size_t index) {
  if (index >= recorded.size() || index >= recorded_keys.size()) {
    pending_effects.clear();
    return false;
  }
  auto& out = recorded[index];
  auto& keys = recorded_keys[index];
  for (auto& fx : pending_effects) {
    if (!ValidateRecordedEffect(fx)) {
      pending_effects.clear();
      return false;
    }
    std::string key;
    key.reserve(fx.primary.size() + fx.member.size() + 32);
    key.push_back(static_cast<char>(fx.kind));
    key += ':';
    key += std::to_string(fx.primary.size()) + ':' + fx.primary;
    key += std::to_string(fx.member.size()) + ':' + fx.member;
    key += std::to_string(fx.args.size()) + ':';
    for (const auto& arg : fx.args) {
      key += std::to_string(arg.size()) + ':' + arg;
    }
    if (!keys.insert(std::move(key)).second) {
      continue;
    }
    if (out.size() >= kSummaryEffectLimit) {
      pending_effects.clear();
      return false;
    }
    out.push_back(std::move(fx));
  }
  pending_effects.clear();
  return true;
}

void ApplySummaryBits(Program& program) {
  auto* summaries = program.body_summaries;
  if (!summaries) {
    return;
  }
  for (size_t index = 0; index < program.units.size(); ++index) {
    if (!summaries->Skips(index)) {
      continue;
    }
    auto& functions = program.units[index]->module.functions;
    for (const auto& recorded : summaries->used[index]->functions) {
      auto& f = functions[recorded.index];
      f.replaces_parameters = recorded.replaces;
      if (f.replaces_parameters.empty()) {
        f.replaces_parameters.assign(f.parameters.size(), false);
      }
      f.replacement_spans.assign(f.parameters.size(), Span{});
      f.replacement_calls.clear();
    }
    auto& synth = program.units[index]->module.synthesized_methods;
    for (const auto& iv : summaries->used[index]->inferred_views) {
      if (!iv.is_synthesized && iv.fn_index < functions.size() &&
          (iv.link_name.empty() ||
           functions[iv.fn_index].link_name == iv.link_name)) {
        functions[iv.fn_index].inferred_receiver_view = iv.view;
      } else if (iv.is_synthesized && iv.fn_index < synth.size() &&
                 synth[iv.fn_index] &&
                 (iv.link_name.empty() ||
                  synth[iv.fn_index]->link_name == iv.link_name)) {
        synth[iv.fn_index]->inferred_receiver_view = iv.view;
      }
    }
  }
}

}  // namespace Agni
