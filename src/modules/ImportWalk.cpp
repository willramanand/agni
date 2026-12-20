#include <algorithm>
#include <cstddef>
#include <initializer_list>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "analysis/ModuleAdmission.hpp"
#include "base/Cancellation.hpp"
#include "diagnostic_rules.hpp"
#include "diagnostics/Diagnostic.hpp"
#include "diagnostics/Recovery.hpp"
#include "language/LangItems.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "modules/EmbeddedInputs.hpp"
#include "modules/Loader.hpp"
#include "modules/SnapshotProvider.hpp"
#include "source/BodySkips.hpp"
#include "source/SourceFile.hpp"
#include "source/SourceLimits.hpp"
#include "source/Span.hpp"
#include "syntax/Parser.hpp"
#include "syntax/Selection.hpp"

namespace Agni::modules_internal {

namespace {
void FailRuleAndStop(
    Source& source, diagnostic_rules::Rule rule, Span span, std::string message,
    std::string operation, std::string note, std::string place = {},
    std::initializer_list<diagnostic_rules::LocalOrigin> origins = {}) {
  auto diagnostic = diagnostic_rules::error(
      source, rule, span, std::move(message), std::move(operation),
      std::move(note));
  auto& facts = *diagnostic.m_Facts;
  facts.m_Place = std::move(place);
  for (const auto& item : origins) {
    if (item.span.m_Start < item.span.m_End &&
        item.span.m_End <= source.m_Text.size()) {
      facts.m_Origin.push_back(
          {item.role, source.Locate(item.span), item.message});
    }
  }
  RecordFailure(source, std::move(diagnostic));
}
}  // namespace

bool ModuleLoader::ResolveSymbol(Unit& unit, const Import& import,
                                 size_t dependency, const std::string& name,
                                 Unit::ImportedSymbol& out) {
  const auto& target = program_.units[dependency]->module;
  std::optional<Unit::ImportedSymbol> result;
  auto find = [&](const auto& declarations,
                  Unit::ImportedSymbol::Kind kind) -> bool {
    for (const auto& declaration : declarations) {
      if (declaration.name == name) {
        if (!declaration.public_symbol) {
          FailAndStop(*unit.source, "E0111",
                      "imported symbol '" + ImportSpelling(import.path) +
                          "' is private; expose it with pub",
                      import.span);
          return false;
        }
        result = Unit::ImportedSymbol{kind,        dependency,
                                      name,        declaration.span,
                                      import.span, import.public_symbol};
      }
    }
    return true;
  };
  if (!find(target.structures, Unit::ImportedSymbol::Structure) ||
      !find(target.enumerations, Unit::ImportedSymbol::Enumeration) ||
      !find(target.functions, Unit::ImportedSymbol::Function) ||
      !find(target.constants, Unit::ImportedSymbol::Constant) ||
      !find(target.aliases, Unit::ImportedSymbol::Alias) ||
      !find(target.interfaces,
            Unit::ImportedSymbol::Interface)) {  // D733: `import std::ops::Add;`
    return false;
  }
  if (result && !unit.shipped_std && target.is_std_only(name)) {
    FailAndStop(*unit.source, "E0111",
                "imported symbol '" + ImportSpelling(import.path) +
                    "' is std-internal (pub(std)); use the public std API",
                import.span);
    return false;
  }
  if (result && target.is_pkg_only(name) &&
      !same_package(unit, *program_.units[dependency])) {
    FailAndStop(*unit.source, "E0111",
                "imported symbol '" + ImportSpelling(import.path) +
                    "' is package-internal (pub(pkg)) in another package",
                import.span);
    return false;
  } else if (result && import.public_symbol && target.is_pkg_only(name)) {
    // A re-export would hand the item to other packages.
    FailAndStop(*unit.source, "E0111",
                "'" + ImportSpelling(import.path) +
                    "' is pub(pkg); a pub import cannot re-export it",
                import.span);
    return false;
  }
  if (!result) {
    // HX1.4 (H4.3): `import m::TICKS;` binds a `static` (not an `extern C`
    // global).
    for (const auto& global : target.globals) {
      if (!global.is_static || global.name != name) {
        continue;
      }
      if (!global.public_symbol) {
        FailAndStop(*unit.source, "E0111",
                    "imported symbol '" + ImportSpelling(import.path) +
                        "' is private; expose it with pub",
                    import.span);
        return false;
      }
      result = Unit::ImportedSymbol{Unit::ImportedSymbol::Static,
                                    dependency,
                                    name,
                                    global.span,
                                    import.span,
                                    import.public_symbol};
    }
  }
  if (!result) {
    // R5.3d: a `pub import` of the dependency re-exports the defining
    // declaration itself (same unit + name, never a copy); Follow() visited the
    // dependency first.
    const auto& bound = program_.units[dependency]->imported_symbols;
    if (auto found = bound.find(name); found != bound.end()) {
      if (!found->second.reexported) {
        FailAndStop(*unit.source, "E0110",
                    "module '" + target.name + "' imports '" + name +
                        "' without re-exporting it; only 'pub import' "
                        "re-exports",
                    import.span);
        return false;
      }
      result = found->second;
      result->import_span = import.span;
      result->reexported = import.public_symbol;
    }
  }
  if (!result) {
    FailAndStop(*unit.source, "E0110",
                "module '" + target.name + "' declares no symbol '" + name +
                    "'; imports do not re-export other imports",
                import.span);
    return false;
  }
  out = std::move(*result);
  return true;
}

ModuleLoader::Frame ModuleLoader::EnterUnit(size_t index) {
  auto& unit = *program_.units[index];
  active_.insert(index);
  Frame frame{index, std::make_unique<Introduced>(), 0};
  auto declarations = [&](const auto& members) {
    for (const auto& declaration : members) {
      frame.introduced->emplace(
          declaration.name,
          std::pair{declaration.span,
                    "declaration '" + declaration.name + "'"});
    }
  };
  declarations(unit.module.functions);
  declarations(unit.module.enumerations);
  declarations(unit.module.structures);
  declarations(unit.module.constants);
  declarations(unit.module.aliases);
  return frame;
}

bool ModuleLoader::Follow(Unit& unit, const Import& import,
                          Introduced& introduced, std::vector<Frame>& stack,
                          bool& deferred) {
  deferred = false;
  if (auto previous = introduced.find(import.alias);
      previous != introduced.end()) {
    Diagnostic diagnostic{"E0101",
                          "import '" + ImportSpelling(import.path) +
                              "' introduces conflicting name '" + import.alias +
                              "'; use 'as Alias' or a qualified name",
                          import.span, unit.source->Locate(import.span)};
    diagnostic.m_Related.push_back({unit.source->Locate(previous->second.first),
                                  "conflicts with " + previous->second.second});
    RecordFailure(*unit.source, std::move(diagnostic));
    return false;
  }
  introduced.emplace(
      import.alias,
      std::pair{import.span, "import '" + ImportSpelling(import.path) + "'"});
  if (import.path == Type::string_view_path) {
    // D780: `std::string::StringView` names the lang item in the leaf
    // (auto-loaded by the name), without loading std::string itself.
    unit.builtin_types[import.alias] = LangItem::StringView;
    return true;
  }
  if (import.path == Type::cstr_path || import.path == Type::wstr_path) {
    // SA.5 (D785): `std::ffi::CStr` / `WStr` name the lang items in the leaf
    // std::ffi::cstr (auto-loaded by the name), without loading std::ffi
    // itself.
    unit.builtin_types[import.alias] =
        import.path == Type::cstr_path ? LangItem::CStr : LangItem::WStr;
    return true;
  }
  Request selected;
  if (!ResolveRequest(unit, import, import.path, selected)) {
    return false;
  }
  std::string member;
  if (!selected.package_entry) {
    bool selected_available = false;
    if (!Available(unit, import, selected, selected_available)) {
      return false;
    }
    if (!selected_available) {
      const auto dot = import.path.find_last_of('.');
      if (dot != std::string::npos) {
        Request parent;
        if (!ResolveRequest(unit, import, import.path.substr(0, dot), parent)) {
          return false;
        }
        bool parent_available = false;
        if (!Available(unit, import, parent, parent_available)) {
          return false;
        }
        if (parent_available || parent.package_entry) {
          member = import.path.substr(dot + 1);
          selected = std::move(parent);
        }
      }
    }
  }
  if (!member.empty()) {
    Request routed_req;
    std::string routed_sym;
    if (ResolveExportRoute(unit, selected, member, routed_req, routed_sym)) {
      size_t dependency = 0;
      if (!LoadUnit(unit, import, routed_req, dependency)) {
        return false;
      }
      if (active_.contains(dependency)) {
        FailAndStop(*unit.source, "E0901",
                    "cyclic module imports are not implemented: '" +
                        ImportSpelling(import.path) + "'",
                    import.span);
        return false;
      }
      Unit::ImportedSymbol imported;
      if (!ResolveSymbol(unit, import, dependency, routed_sym, imported)) {
        return false;
      }
      unit.imported_symbols.emplace(import.alias, imported);
      unit.symbol_paths.emplace(import.path, std::move(imported));
      if (!complete_.contains(dependency)) {
        stack.push_back(EnterUnit(dependency));
      }
      return true;
    }
  }
  size_t dependency = 0;
  if (!LoadUnit(unit, import, selected, dependency)) {
    return false;
  }
  if (active_.contains(dependency)) {
    FailAndStop(*unit.source, "E0901",
                "cyclic module imports are not implemented: '" +
                    ImportSpelling(import.path) + "'",
                import.span);
    return false;
  }
  if (member.empty() && import.public_symbol) {
    const auto path = ImportSpelling(import.path);
    FailRuleAndStop(
        *unit.source, diagnostic_rules::module_reexport, import.span,
        "re-exporting module '" + path +
            "' is not implemented; re-export its items with "
            "'pub import path::Item;'",
        "reexport-module",
        "Re-export each public item by name, for example `pub import " + path +
            "::Item;`. Use `Item` directly in place of the module-qualified "
            "name.",
        path,
        {{"declaration", import.span,
          "this public import names a whole module"}});
    return false;
  }
  if (!member.empty() && !complete_.contains(dependency)) {
    const auto& imports = program_.units[dependency]->module.imports;
    if (std::any_of(imports.begin(), imports.end(),
                    [&](const Import& candidate) {
                      return candidate.alias == member;
                    })) {
      // The dependency binds `member` by an import: resolve its imports first.
      introduced.erase(import.alias);
      stack.push_back(EnterUnit(dependency));
      deferred = true;
      return true;
    }
  }
  if (member.empty()) {
    unit.imports[import.alias] = dependency;
    if (auto existing = unit.import_paths.find(import.path);
        existing != unit.import_paths.end() && existing->second != dependency) {
      FailAndStop(*unit.source, "E0112",
                  "one imported module path selects two identities",
                  import.span);
      return false;
    }
    unit.import_paths[import.path] = dependency;
  } else {
    Unit::ImportedSymbol imported;
    if (!ResolveSymbol(unit, import, dependency, member, imported)) {
      return false;
    }
    unit.imported_symbols.emplace(import.alias, imported);
    unit.symbol_paths.emplace(import.path, std::move(imported));
  }
  if (!complete_.contains(dependency)) {
    stack.push_back(EnterUnit(dependency));
  }
  return true;
}

void ModuleLoader::Forget(Unit& unit, const Import& import, size_t loaded,
                          bool alias_taken) {
  if (!alias_taken) {
    unit.imports.erase(import.alias);
  }
  std::erase_if(names_,
                [&](const auto& entry) { return entry.second >= loaded; });
  program_.units.erase(program_.units.begin() + static_cast<ptrdiff_t>(loaded),
                       program_.units.end());
  snapshots_.Trim(program_.units.size());
}

LoadOutcome ModuleLoader::VisitImports(size_t root_index) {
  if (complete_.contains(root_index)) {
    return LoadOutcome::kOk;
  }
  std::vector<Frame> stack;
  stack.push_back(EnterUnit(root_index));
  while (!stack.empty()) {
    if (PollCancellationNonThrowing()) {  // each module step (D212)
      return LoadOutcome::kCancelled;
    }
    auto& frame = stack.back();
    auto& unit = *program_.units[frame.index];
    if (frame.next == unit.module.imports.size()) {
      const LoadOutcome embeds =
          ResolveEmbeds(unit, root_, source_plan_, program_.inputs_log);
      if (embeds != LoadOutcome::kOk) {
        return embeds;
      }
      active_.erase(frame.index);
      complete_.insert(frame.index);
      program_.order.push_back(frame.index);
      stack.pop_back();
      continue;
    }
    const auto& import = unit.module.imports[frame.next++];
    // One recovery per import (D201); `frame` may move when Follow() queues a
    // visit.
    const size_t loaded = program_.units.size();
    const bool alias_taken = unit.imports.contains(import.alias);
    const size_t frame_index = stack.size() - 1;
    if (PollCancellationNonThrowing()) {
      return LoadOutcome::kCancelled;
    }
    const auto before = LastFailure().m_Count;
    bool deferred = false;
    bool followed = Follow(unit, import, *frame.introduced, stack, deferred);
    bool fatal_stop = false;
    if (!followed) {
      const auto mark = LastFailure();
      if (mark.m_Count == before || mark.m_Source != unit.source ||
          unit.source->m_Diagnostics.empty() ||
          unit.source->m_Diagnostics.back().m_Code == "E0002") {
        fatal_stop = true;
      } else if (const size_t limit = ErrorLimit();
                 limit != 0 && unit.source->m_Diagnostics.size() >= limit) {
        FailAndStop(*unit.source, "E0002", ErrorLimitNote(limit),
                    unit.source->m_Diagnostics.back().m_Span);
        fatal_stop = true;
      }
    }
    if (fatal_stop && !partial_) {
      return LoadOutcome::kStopped;
    }
    if (!followed) {
      Forget(unit, import, loaded, alias_taken);
    } else if (deferred) {
      --stack[frame_index].next;  // retried after the dependency's visit
    }
  }
  return LoadOutcome::kOk;
}

}  // namespace Agni::modules_internal
