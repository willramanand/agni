#include "syntax/Selection.hpp"

#include <algorithm>
#include <cstddef>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "diagnostics/Diagnostic.hpp"
#include "diagnostics/Recovery.hpp"
#include "model/Annotation.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/Module.hpp"
#include "support/json_escape/JsonEscape.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"
#include "Target.hpp"

namespace Agni
{

auto EvaluateTarget(const TargetPredicate& condition, const BuildConfig& build) -> bool
{
    const auto& target = *build.m_Target;
    switch (condition.m_Kind)
    {
    case TargetPredicate::Kind::Any:
        return std::any_of(condition.m_Children.begin(), condition.m_Children.end(),
                           [&](const TargetPredicate& child)
                           {
                               return EvaluateTarget(child, build);
                           });
    case TargetPredicate::Kind::All:
        return EvaluateTarget(condition.m_Children, build);
    case TargetPredicate::Kind::Not:
        return !condition.m_Children.empty() && !EvaluateTarget(condition.m_Children.front(), build);
    case TargetPredicate::Kind::Leaf:
        break;
    }
    const std::string_view k_Predicate = condition.m_Predicate;
    const std::string_view k_Value = condition.m_Value;
    if (k_Predicate == "os")
    {
        return k_Value == target.m_Os;
    }
    if (k_Predicate == "arch")
    {
        return k_Value == target.m_Arch;
    }
    if (k_Predicate == "family")
    {
        return target.Family(k_Value);
    }
    if (k_Predicate == "abi")
    {
        return k_Value == target.m_Abi;
    }
    if (k_Predicate == "env")
    {
        return k_Value == target.m_Environment;
    }
    if (k_Predicate == "endian")
    {
        return k_Value == "little"; // every configured profile is little-endian
    }
    if (k_Predicate == "pointer_width")
    {
        return k_Value == std::to_string(target.m_PointerBits);
    }
    if (k_Predicate == "build::profile")
    {
        return build.Profile(k_Value);
    }
    if (k_Predicate == "build::feature")
    {
        return build.Feature(k_Value);
    }
    if (k_Predicate == "build::test")
    {
        return build.m_TestBuild;
    }
    if (k_Predicate == "feature")
    {
        return build.TargetFeature(k_Value);
    }
    return false;
}
auto EvaluateTarget(const std::vector<TargetPredicate>& conditions, const BuildConfig& build) -> bool
{
    return std::all_of(conditions.begin(), conditions.end(),
                       [&](const TargetPredicate& condition)
                       {
                           return EvaluateTarget(condition, build);
                       });
}
auto TargetConditionText(const TargetPredicate& condition) -> std::string
{
    if (condition.m_Kind == TargetPredicate::Kind::Leaf)
    {
        if (condition.m_Predicate == "build::test")
        {
            return "build::test";
        }
        return condition.m_Predicate + "(" + Agni::Support::JsonString(condition.m_Value) + ")";
    }
    std::string text = condition.m_Kind == TargetPredicate::Kind::Any   ? "any("
                       : condition.m_Kind == TargetPredicate::Kind::All ? "all("
                                                                        : "not(";
    for (size_t i = 0; i < condition.m_Children.size(); ++i)
    {
        text += (i ? ", " : "") + TargetConditionText(condition.m_Children[i]);
    }
    return text + ")";
}
auto TargetAnnotationText(const TargetPredicate& condition) -> std::string
{
    return (condition.m_Predicate.starts_with("build::") ? "@" : "@target::") + TargetConditionText(condition);
}
auto TrySelectTarget(Source& source, Module& module, const TargetDescription& target, std::vector<Span>& inactiveSpans)
    -> bool
{
    return TrySelectTarget(source, module, BuildConfig{&target}, inactiveSpans);
}
void SelectTarget(Source& source, Module& module, const TargetDescription& target, std::vector<Span>& inactiveSpans)
{
    if (!TrySelectTarget(source, module, target, inactiveSpans))
    {
        SetThreadBail(ThreadBailKind::Stop);
    }
}
void SelectTarget(Source& source, Module& module, const BuildConfig& build, std::vector<Span>& inactiveSpans)
{
    if (!TrySelectTarget(source, module, build, inactiveSpans))
    {
        SetThreadBail(ThreadBailKind::Stop);
    }
}
auto TrySelectTarget(Source& source, Module& module, const BuildConfig& build, std::vector<Span>& inactiveSpans) -> bool
{
    const auto& target = *build.m_Target;
    bool failed = false;
    // H5.3b E0804 (spec 16 rule 4): an undeclared feature name; a `pub` item a
    // feature can switch off (feature under an odd number of `not`s: features are
    // additive). Checked on every item, active or not, so the verdict is the same
    // in every configuration. H5.3a slice 2: the same walk records each build
    // leaf's value (condition_inputs).
    std::set<std::string> inputs;
    auto features = [&](const auto& self, const TargetPredicate& condition, bool negated, bool visible) -> void
    {
        if (failed)
        {
            return;
        }
        if (condition.m_Kind != TargetPredicate::Kind::Leaf)
        {
            for (const auto& child : condition.m_Children)
            {
                self(self, child, negated != (condition.m_Kind == TargetPredicate::Kind::Not), visible);
                if (failed)
                {
                    return;
                }
            }
            return;
        }
        if (condition.m_Predicate == "build::profile")
        {
            inputs.insert("profile:" + condition.m_Value + (build.Profile(condition.m_Value) ? "=1" : "=0"));
            return;
        }
        if (condition.m_Predicate == "build::test")
        {
            inputs.insert(build.m_TestBuild ? "test=1" : "test=0");
            return;
        }
        if (condition.m_Predicate != "build::feature")
        {
            return;
        }
        inputs.insert("feature:" + condition.m_Value + (build.Feature(condition.m_Value) ? "=1" : "=0"));
        if (build.m_FeaturesDeclared && std::find(build.m_DeclaredFeatures.begin(), build.m_DeclaredFeatures.end(),
                                                  condition.m_Value) == build.m_DeclaredFeatures.end())
        {
            RecordFailure(source,
                          Diagnostic{"E0804", "feature '" + condition.m_Value + "' is not declared by this package",
                                     condition.m_Span, source.Locate(condition.m_Span)});
            failed = true;
            return;
        }
        if (negated && visible)
        {
            RecordFailure(source, Diagnostic{"E0804",
                                             "a `pub` item may not be removed by enabling "
                                             "feature '" +
                                                 condition.m_Value + "' (features are additive)",
                                             condition.m_Span, source.Locate(condition.m_Span)});
            failed = true;
            return;
        }
    };
    auto matches = [&](const auto& declaration)
    {
        const bool k_Visible = [&]
        {
            if constexpr (requires { declaration.m_PublicSymbol; })
            {
                return declaration.m_PublicSymbol;
            }
            else
            {
                return false;
            }
        }();
        for (const auto& condition : declaration.m_TargetConditions)
        {
            features(features, condition, false, k_Visible);
            if (failed)
            {
                return false;
            }
        }
        if constexpr (requires { declaration.m_Test; })
        {
            if (declaration.m_Test)
            {
                inputs.insert(build.m_TestBuild ? "test=1" : "test=0");
                if (!build.m_TestBuild)
                {
                    return false;
                }
            }
        }
        return EvaluateTarget(declaration.m_TargetConditions, build);
    };
    if (!module.m_TargetConditions.empty())
    {
        for (const auto& condition : module.m_TargetConditions)
        {
            features(features, condition, false, false);
            if (failed)
            {
                return false;
            }
        }
        if (!EvaluateTarget(module.m_TargetConditions, build))
        {
            // RF1.b (D1030): the whole module is inactive: loaded but empty (no
            // declarations, no imports opened, no embeds read).
            Module gated;
            gated.m_Name = std::move(module.m_Name);
            gated.m_DeclaredStdRoot = module.m_DeclaredStdRoot;
            gated.m_Doc = module.m_Doc;
            gated.m_TargetConditions = std::move(module.m_TargetConditions);
            gated.m_Inactive = true;
            gated.m_LanguageMode = module.m_LanguageMode;
            gated.m_ConditionInputs.assign(inputs.begin(), inputs.end());
            module = std::move(gated);
            inactiveSpans.push_back({0, source.m_Text.size()});
            return true;
        }
    }
    std::vector<Span> removed;
    // H5.4: inner blocks come first, so a block is emptied only after the blocks
    // inside it were visited (their pointers stay valid); declarations are
    // filtered after this.
    for (auto& site : module.m_ConditionBlocks)
    {
        const auto& conditions = site.m_Arm ? site.m_Arm->m_TargetConditions : site.m_Conditions;
        for (const auto& condition : conditions)
        {
            features(features, condition, false, false);
            if (failed)
            {
                return false;
            }
        }
        if (EvaluateTarget(conditions, build))
        {
            continue;
        }
        const Span k_Span = site.m_Arm ? site.m_Arm->m_Span : site.m_Block->m_Span;
        inactiveSpans.push_back(k_Span);
        removed.push_back(k_Span);
        if (site.m_Arm)
        {
            std::erase_if(site.m_Match->m_Arms,
                          [&](const auto& arm)
                          {
                              return arm.Get() == site.m_Arm;
                          });
        }
        else
        {
            site.m_Block->m_Statements.clear();
        }
    }
    module.m_ConditionBlocks.clear();
    const auto k_Filter = [&](auto& declarations)
    {
        if (failed)
        {
            return;
        }
        std::erase_if(declarations,
                      [&](const auto& declaration)
                      {
                          if (failed)
                          {
                              return false;
                          }
                          if (matches(declaration))
                          {
                              return false;
                          }
                          if (failed)
                          {
                              return false;
                          }
                          inactiveSpans.push_back(declaration.m_Span);
                          removed.push_back(declaration.m_Span);
                          return true;
                      });
    };
    const auto k_FilterIndexed = [&](auto& declarations)
    {
        std::vector<std::optional<size_t>> remap(declarations.size());
        if (failed)
        {
            return remap;
        }
        size_t write = 0;
        for (size_t read = 0; read < declarations.size(); ++read)
        {
            if (matches(declarations[read]))
            {
                remap[read] = write;
                if (write != read)
                {
                    declarations[write] = std::move(declarations[read]);
                }
                ++write;
            }
            else if (failed)
            {
                return remap;
            }
            else
            {
                inactiveSpans.push_back(declarations[read].m_Span);
                removed.push_back(declarations[read].m_Span);
            }
        }
        declarations.erase(declarations.begin() + static_cast<ptrdiff_t>(write), declarations.end());
        return remap;
    };
    k_Filter(module.m_Imports);
    k_Filter(module.m_Functions);
    const auto k_StructureRemap = k_FilterIndexed(module.m_Structures);
    const auto k_EnumerationRemap = k_FilterIndexed(module.m_Enumerations);
    k_Filter(module.m_Constants);
    k_Filter(module.m_Globals);
    k_Filter(module.m_Aliases);
    k_Filter(module.m_Interfaces);
    k_Filter(module.m_AssociatedDefinitions);
    if (failed)
    {
        return false;
    }
    std::erase_if(module.m_Conformances,
                  [&](ConformanceDecl& decl)
                  {
                      if (failed)
                      {
                          return false;
                      }
                      if (!matches(decl))
                      {
                          if (failed)
                          {
                              return false;
                          }
                          if (!decl.m_Owner)
                          {
                              inactiveSpans.push_back(decl.m_Span);
                              removed.push_back(decl.m_Span);
                          }
                          return true;
                      }
                      if (decl.m_Owner)
                      {
                          const auto& remap = decl.m_OwnerEnumeration ? k_EnumerationRemap : k_StructureRemap;
                          if (*decl.m_Owner >= remap.size() || !remap[*decl.m_Owner])
                          {
                              return true;
                          }
                          decl.m_Owner = remap[*decl.m_Owner];
                      }
                      return false;
                  });
    k_Filter(module.m_StaticAsserts);
    if (failed)
    {
        return false;
    }
    // A closure literal is lifted to a module fn (`$closure<N>`) with no
    // conditions of its own; it goes with the inactive fn or block that holds it
    // (its captures are that body's locals).
    if (!removed.empty())
    {
        std::erase_if(module.m_Functions,
                      [&](const Function& function)
                      {
                          return function.m_Closure && std::any_of(removed.begin(), removed.end(),
                                                                   [&](Span span)
                                                                   {
                                                                       return function.m_Span.m_Start >= span.m_Start &&
                                                                              function.m_Span.m_Start < span.m_End;
                                                                   });
                      });
    }
    // H5.4b: an inactive variant keeps its place (discriminant, D-H5.10) without
    // a payload (its types may be inactive too); uses of it fail to resolve
    // (checker, D-H5.11).
    for (auto& enumeration : module.m_Enumerations)
    {
        for (auto& variant : enumeration.m_Variants)
        {
            for (const auto& condition : variant.m_TargetConditions)
            {
                features(features, condition, false, enumeration.m_PublicSymbol);
                if (failed)
                {
                    return false;
                }
            }
            if (!variant.m_TargetConditions.empty() && !EvaluateTarget(variant.m_TargetConditions, build))
            {
                variant.m_Inactive = true;
                variant.m_Fields.clear();
                inactiveSpans.push_back(variant.m_Span);
            }
        }
    }
    module.m_ConditionInputs.assign(inputs.begin(), inputs.end());
    // L4: an inactive declaration's `@build::embed` is freed with it and never
    // read (a file for another target need not exist here).
    if (!removed.empty())
    {
        std::erase_if(module.m_Embeds,
                      [&](const Module::EmbedSite& site)
                      {
                          return std::any_of(removed.begin(), removed.end(),
                                             [&](Span span)
                                             {
                                                 return site.m_Start >= span.m_Start && site.m_Start < span.m_End;
                                             });
                      });
    }
    struct Definition
    {
        Span m_Span;
        bool m_Conditional;
    };
    std::map<std::string, Definition> names;
    auto declare = [&](const std::string& name, Span span, bool conditional)
    {
        if (failed)
        {
            return;
        }
        auto [previous, inserted] = names.emplace(name, Definition{span, conditional});
        if (!inserted && (conditional || previous->second.m_Conditional))
        {
            Diagnostic diagnostic{"E0123",
                                  "multiple active definitions of '" + name + "' for target '" + target.m_Name +
                                      "'; target conditions have no precedence",
                                  span, source.Locate(span)};
            diagnostic.m_Related.push_back({source.Locate(previous->second.m_Span), "other active definition"});
            RecordFailure(source, std::move(diagnostic));
            failed = true;
        }
    };
    for (const auto& import : module.m_Imports)
    {
        declare(import.m_Alias, import.m_Span, !import.m_TargetConditions.empty());
    }
    const auto k_Declarations = [&](const auto& records)
    {
        for (const auto& record : records)
        {
            declare(record.m_Name, record.m_Span, !record.m_TargetConditions.empty());
        }
    };
    k_Declarations(module.m_Functions);
    k_Declarations(module.m_Structures);
    k_Declarations(module.m_Enumerations);
    k_Declarations(module.m_Constants);
    k_Declarations(module.m_Globals);
    k_Declarations(module.m_Aliases);
    if (failed)
    {
        return false;
    }
    // R6a.7 slice 4 + H4.3: `extern C let / var` (foreign storage) and `static`
    // are the global storage forms; a plain module `let` / `var` stays refused
    // (spec 4: no `static mut`).
    for (const auto& global : module.m_Globals)
    {
        if (!global.m_CExtern && !global.m_IsStatic)
        {
            RecordFailure(source, Diagnostic{"E0901",
                                             "active global variable storage is not implemented; "
                                             "use const or explicit local state",
                                             global.m_Span, source.Locate(global.m_Span)});
            return false;
        }
    }
    std::sort(inactiveSpans.begin(), inactiveSpans.end(),
              [](auto left, auto right)
              {
                  return left.m_Start < right.m_Start;
              });
    return true;
}

} // namespace Agni
