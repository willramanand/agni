#include "syntax/selection.h"

#include <algorithm>
#include <cstddef>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "diagnostics/diagnostic.h"
#include "diagnostics/recovery.h"
#include "diagnostics/stop.h"
#include "model/annotation.h"
#include "model/declarations.h"
#include "model/function.h"
#include "model/module.h"
#include "support/json_escape/JsonEscape.hpp"
#include "source/source_file.h"
#include "source/span.h"
#include "target.hpp"

namespace crux {

bool EvaluateTarget(const TargetPredicate& condition,
                    const BuildConfig& build) {
  const auto& target = *build.target;
  switch (condition.kind) {
    case TargetPredicate::Any:
      return std::any_of(condition.children.begin(), condition.children.end(),
                         [&](const TargetPredicate& child) {
                           return EvaluateTarget(child, build);
                         });
    case TargetPredicate::All:
      return EvaluateTarget(condition.children, build);
    case TargetPredicate::Not:
      return !condition.children.empty() &&
             !EvaluateTarget(condition.children.front(), build);
    case TargetPredicate::Leaf:
      break;
  }
  const std::string_view predicate = condition.predicate,
                         value = condition.value;
  if (predicate == "os") {
    return value == target.os;
  }
  if (predicate == "arch") {
    return value == target.arch;
  }
  if (predicate == "family") {
    return target.family(value);
  }
  if (predicate == "abi") {
    return value == target.abi;
  }
  if (predicate == "env") {
    return value == target.environment;
  }
  if (predicate == "endian") {
    return value == "little";  // every configured profile is little-endian
  }
  if (predicate == "pointer_width") {
    return value == std::to_string(target.pointer_bits);
  }
  if (predicate == "build::profile") {
    return build.profile(value);
  }
  if (predicate == "build::feature") {
    return build.feature(value);
  }
  if (predicate == "build::test") {
    return build.test_build;
  }
  if (predicate == "feature") {
    return build.target_feature(value);
  }
  return false;
}
bool EvaluateTarget(const std::vector<TargetPredicate>& conditions,
                    const BuildConfig& build) {
  return std::all_of(conditions.begin(), conditions.end(),
                     [&](const TargetPredicate& condition) {
                       return EvaluateTarget(condition, build);
                     });
}
std::string TargetConditionText(const TargetPredicate& condition) {
  if (condition.kind == TargetPredicate::Leaf) {
    if (condition.predicate == "build::test") {
      return "build::test";
    }
    return condition.predicate + "(" + Agni::Support::JsonString(condition.value) + ")";
  }
  std::string text = condition.kind == TargetPredicate::Any   ? "any("
                     : condition.kind == TargetPredicate::All ? "all("
                                                              : "not(";
  for (size_t i = 0; i < condition.children.size(); ++i) {
    text += (i ? ", " : "") + TargetConditionText(condition.children[i]);
  }
  return text + ")";
}
std::string TargetAnnotationText(const TargetPredicate& condition) {
  return (condition.predicate.starts_with("build::") ? "@" : "@target::") +
         TargetConditionText(condition);
}
bool TrySelectTarget(Source& source, Module& module,
                     const TargetDescription& target,
                     std::vector<Span>& inactive_spans) {
  return TrySelectTarget(source, module, BuildConfig{&target}, inactive_spans);
}
void SelectTarget(Source& source, Module& module,
                  const TargetDescription& target,
                  std::vector<Span>& inactive_spans) {
  if (!TrySelectTarget(source, module, target, inactive_spans)) {
    throw Stop{};  // Wave R6e: remove once Stop is eliminated globally
  }
}
void SelectTarget(Source& source, Module& module, const BuildConfig& build,
                  std::vector<Span>& inactive_spans) {
  if (!TrySelectTarget(source, module, build, inactive_spans)) {
    throw Stop{};  // Wave R6e: remove once Stop is eliminated globally
  }
}
bool TrySelectTarget(Source& source, Module& module, const BuildConfig& build,
                     std::vector<Span>& inactive_spans) {
  const auto& target = *build.target;
  bool failed = false;
  // H5.3b E0804 (spec 16 rule 4): an undeclared feature name; a `pub` item a
  // feature can switch off (feature under an odd number of `not`s: features are
  // additive). Checked on every item, active or not, so the verdict is the same
  // in every configuration. H5.3a slice 2: the same walk records each build
  // leaf's value (condition_inputs).
  std::set<std::string> inputs;
  auto features = [&](const auto& self, const TargetPredicate& condition,
                      bool negated, bool visible) -> void {
    if (failed) {
      return;
    }
    if (condition.kind != TargetPredicate::Leaf) {
      for (const auto& child : condition.children) {
        self(self, child, negated != (condition.kind == TargetPredicate::Not),
             visible);
        if (failed) {
          return;
        }
      }
      return;
    }
    if (condition.predicate == "build::profile") {
      inputs.insert("profile:" + condition.value +
                    (build.profile(condition.value) ? "=1" : "=0"));
      return;
    }
    if (condition.predicate == "build::test") {
      inputs.insert(build.test_build ? "test=1" : "test=0");
      return;
    }
    if (condition.predicate != "build::feature") {
      return;
    }
    inputs.insert("feature:" + condition.value +
                  (build.feature(condition.value) ? "=1" : "=0"));
    if (build.features_declared &&
        std::find(build.declared_features.begin(),
                  build.declared_features.end(),
                  condition.value) == build.declared_features.end()) {
      RecordFailure(
          source, Diagnostic{"E0804",
                             "feature '" + condition.value +
                                 "' is not declared by this package",
                             condition.span, source.locate(condition.span)});
      failed = true;
      return;
    }
    if (negated && visible) {
      RecordFailure(
          source, Diagnostic{"E0804",
                             "a `pub` item may not be removed by enabling "
                             "feature '" +
                                 condition.value + "' (features are additive)",
                             condition.span, source.locate(condition.span)});
      failed = true;
      return;
    }
  };
  auto matches = [&](const auto& declaration) {
    bool visible = false;
    if constexpr (requires { declaration.public_symbol; }) {
      visible = declaration.public_symbol;
    }
    for (const auto& condition : declaration.target_conditions) {
      features(features, condition, false, visible);
      if (failed) {
        return false;
      }
    }
    return EvaluateTarget(declaration.target_conditions, build);
  };
  if (!module.target_conditions.empty()) {
    for (const auto& condition : module.target_conditions) {
      features(features, condition, false, false);
      if (failed) {
        return false;
      }
    }
    if (!EvaluateTarget(module.target_conditions, build)) {
      // RF1.b (D1030): the whole module is inactive: loaded but empty (no
      // declarations, no imports opened, no embeds read).
      Module gated;
      gated.name = std::move(module.name);
      gated.declared_std_root = module.declared_std_root;
      gated.doc = module.doc;
      gated.target_conditions = std::move(module.target_conditions);
      gated.inactive = true;
      gated.condition_inputs.assign(inputs.begin(), inputs.end());
      module = std::move(gated);
      inactive_spans.push_back({0, source.text.size()});
      return true;
    }
  }
  std::vector<Span> removed;
  // H5.4: inner blocks come first, so a block is emptied only after the blocks
  // inside it were visited (their pointers stay valid); declarations are
  // filtered after this.
  for (auto& site : module.condition_blocks) {
    const auto& conditions =
        site.arm ? site.arm->target_conditions : site.conditions;
    for (const auto& condition : conditions) {
      features(features, condition, false, false);
      if (failed) {
        return false;
      }
    }
    if (EvaluateTarget(conditions, build)) {
      continue;
    }
    const Span span = site.arm ? site.arm->span : site.block->span;
    inactive_spans.push_back(span);
    removed.push_back(span);
    if (site.arm) {
      std::erase_if(site.match->arms,
                    [&](const auto& arm) { return arm.get() == site.arm; });
    } else {
      site.block->statements.clear();
    }
  }
  module.condition_blocks.clear();
  auto filter = [&](auto& declarations) {
    if (failed) {
      return;
    }
    std::erase_if(declarations, [&](const auto& declaration) {
      if (failed) {
        return false;
      }
      if (matches(declaration)) {
        return false;
      }
      if (failed) {
        return false;
      }
      inactive_spans.push_back(declaration.span);
      removed.push_back(declaration.span);
      return true;
    });
  };
  auto filter_indexed = [&](auto& declarations) {
    std::vector<std::optional<size_t>> remap(declarations.size());
    if (failed) {
      return remap;
    }
    size_t write = 0;
    for (size_t read = 0; read < declarations.size(); ++read) {
      if (matches(declarations[read])) {
        remap[read] = write;
        if (write != read) {
          declarations[write] = std::move(declarations[read]);
        }
        ++write;
      } else if (failed) {
        return remap;
      } else {
        inactive_spans.push_back(declarations[read].span);
        removed.push_back(declarations[read].span);
      }
    }
    declarations.erase(declarations.begin() + static_cast<ptrdiff_t>(write),
                       declarations.end());
    return remap;
  };
  filter(module.imports);
  filter(module.functions);
  const auto structure_remap = filter_indexed(module.structures);
  const auto enumeration_remap = filter_indexed(module.enumerations);
  filter(module.constants);
  filter(module.globals);
  filter(module.aliases);
  filter(module.interfaces);
  filter(module.associated_definitions);
  if (failed) {
    return false;
  }
  std::erase_if(module.conformances, [&](ConformanceDecl& decl) {
    if (failed) {
      return false;
    }
    if (!matches(decl)) {
      if (failed) {
        return false;
      }
      if (!decl.owner) {
        inactive_spans.push_back(decl.span);
        removed.push_back(decl.span);
      }
      return true;
    }
    if (decl.owner) {
      const auto& remap =
          decl.owner_enumeration ? enumeration_remap : structure_remap;
      if (*decl.owner >= remap.size() || !remap[*decl.owner]) {
        return true;
      }
      decl.owner = remap[*decl.owner];
    }
    return false;
  });
  filter(module.static_asserts);
  if (failed) {
    return false;
  }
  // A closure literal is lifted to a module fn (`$closure<N>`) with no
  // conditions of its own; it goes with the inactive fn or block that holds it
  // (its captures are that body's locals).
  if (!removed.empty()) {
    std::erase_if(module.functions, [&](const Function& function) {
      return function.closure &&
             std::any_of(removed.begin(), removed.end(), [&](Span span) {
               return function.span.start >= span.start &&
                      function.span.start < span.end;
             });
    });
  }
  // H5.4b: an inactive variant keeps its place (discriminant, D-H5.10) without
  // a payload (its types may be inactive too); uses of it fail to resolve
  // (checker, D-H5.11).
  for (auto& enumeration : module.enumerations) {
    for (auto& variant : enumeration.variants) {
      for (const auto& condition : variant.target_conditions) {
        features(features, condition, false, enumeration.public_symbol);
        if (failed) {
          return false;
        }
      }
      if (!variant.target_conditions.empty() &&
          !EvaluateTarget(variant.target_conditions, build)) {
        variant.inactive = true;
        variant.fields.clear();
        inactive_spans.push_back(variant.span);
      }
    }
  }
  module.condition_inputs.assign(inputs.begin(), inputs.end());
  // L4: an inactive declaration's `@build::embed` is freed with it and never
  // read (a file for another target need not exist here).
  if (!removed.empty()) {
    std::erase_if(module.embeds, [&](const Module::EmbedSite& site) {
      return std::any_of(removed.begin(), removed.end(), [&](Span span) {
        return site.start >= span.start && site.start < span.end;
      });
    });
  }
  struct Definition {
    Span span;
    bool conditional;
  };
  std::map<std::string, Definition> names;
  auto declare = [&](const std::string& name, Span span, bool conditional) {
    if (failed) {
      return;
    }
    auto [previous, inserted] =
        names.emplace(name, Definition{span, conditional});
    if (!inserted && (conditional || previous->second.conditional)) {
      Diagnostic diagnostic{"E0123",
                            "multiple active definitions of '" + name +
                                "' for target '" + target.name +
                                "'; target conditions have no precedence",
                            span, source.locate(span)};
      diagnostic.related.push_back(
          {source.locate(previous->second.span), "other active definition"});
      RecordFailure(source, std::move(diagnostic));
      failed = true;
    }
  };
  for (const auto& import : module.imports) {
    declare(import.alias, import.span, !import.target_conditions.empty());
  }
  auto declarations = [&](const auto& records) {
    for (const auto& record : records) {
      declare(record.name, record.span, !record.target_conditions.empty());
    }
  };
  declarations(module.functions);
  declarations(module.structures);
  declarations(module.enumerations);
  declarations(module.constants);
  declarations(module.globals);
  declarations(module.aliases);
  if (failed) {
    return false;
  }
  // R6a.7 slice 4 + H4.3: `extern C let / var` (foreign storage) and `static`
  // are the global storage forms; a plain module `let` / `var` stays refused
  // (spec 4: no `static mut`).
  for (const auto& global : module.globals) {
    if (!global.c_extern && !global.is_static) {
      RecordFailure(
          source, Diagnostic{"E0901",
                             "active global variable storage is not implemented; "
                             "use const or explicit local state",
                             global.span, source.locate(global.span)});
      return false;
    }
  }
  std::sort(inactive_spans.begin(), inactive_spans.end(),
            [](auto left, auto right) { return left.start < right.start; });
  return true;
}

}  // namespace crux
