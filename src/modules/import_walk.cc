#include <algorithm>
#include <cstddef>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "analysis/module_admission.h"
#include "base/cancellation.h"
#include "diagnostic_rules.hpp"
#include "diagnostics/diagnostic.h"
#include "diagnostics/recovery.h"
#include "diagnostics/stop.h"
#include "language/lang_items.h"
#include "model/ast.h"
#include "model/declarations.h"
#include "model/module.h"
#include "model/program.h"
#include "model/type.h"
#include "model/unit.h"
#include "modules/EmbeddedInputs.hpp"
#include "modules/loader.h"
#include "modules/snapshot_provider.h"
#include "source/body_skips.h"
#include "source/source_file.h"
#include "source/span.h"
#include "syntax/parser.h"
#include "syntax/selection.h"

namespace crux::modules_internal {

Unit::ImportedSymbol ModuleLoader::ResolveSymbol(Unit& unit,
                                                 const Import& import,
                                                 size_t dependency,
                                                 const std::string& name) {
  const auto& target = program_.units[dependency]->module;
  std::optional<Unit::ImportedSymbol> result;
  auto find = [&](const auto& declarations, Unit::ImportedSymbol::Kind kind) {
    for (const auto& declaration : declarations) {
      if (declaration.name == name) {
        if (!declaration.public_symbol) {
          unit.source->fail("E0111",
                            "imported symbol '" + ImportSpelling(import.path) +
                                "' is private; expose it with pub",
                            import.span);
        }
        result = Unit::ImportedSymbol{kind,        dependency,
                                      name,        declaration.span,
                                      import.span, import.public_symbol};
      }
    }
  };
  find(target.structures, Unit::ImportedSymbol::Structure);
  find(target.enumerations, Unit::ImportedSymbol::Enumeration);
  find(target.functions, Unit::ImportedSymbol::Function);
  find(target.constants, Unit::ImportedSymbol::Constant);
  find(target.aliases, Unit::ImportedSymbol::Alias);
  find(target.interfaces,
       Unit::ImportedSymbol::Interface);  // D733: `import std::ops::Add;`
  if (result && !unit.shipped_std && target.is_std_only(name)) {
    unit.source->fail(
        "E0111",
        "imported symbol '" + ImportSpelling(import.path) +
            "' is std-internal (pub(std)); use the public std API",
        import.span);
  }
  if (result && target.is_pkg_only(name) &&
      !same_package(unit, *program_.units[dependency])) {
    unit.source->fail("E0111",
                      "imported symbol '" + ImportSpelling(import.path) +
                          "' is package-internal (pub(pkg)) in another package",
                      import.span);
  } else if (result && import.public_symbol && target.is_pkg_only(name)) {
    // A re-export would hand the item to other packages.
    unit.source->fail("E0111",
                      "'" + ImportSpelling(import.path) +
                          "' is pub(pkg); a pub import cannot re-export it",
                      import.span);
  }
  if (!result) {
    // HX1.4 (H4.3): `import m::TICKS;` binds a `static` (not an `extern C`
    // global).
    for (const auto& global : target.globals) {
      if (!global.is_static || global.name != name) {
        continue;
      }
      if (!global.public_symbol) {
        unit.source->fail("E0111",
                          "imported symbol '" + ImportSpelling(import.path) +
                              "' is private; expose it with pub",
                          import.span);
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
        unit.source->fail("E0110",
                          "module '" + target.name + "' imports '" + name +
                              "' without re-exporting it; only 'pub import' "
                              "re-exports",
                          import.span);
      }
      result = found->second;
      result->import_span = import.span;
      result->reexported = import.public_symbol;
    }
  }
  if (!result) {
    unit.source->fail("E0110",
                      "module '" + target.name + "' declares no symbol '" +
                          name + "'; imports do not re-export other imports",
                      import.span);
  }
  return *result;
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
                          Introduced& introduced, std::vector<Frame>& stack) {
  if (auto previous = introduced.find(import.alias);
      previous != introduced.end()) {
    Diagnostic diagnostic{"E0101",
                          "import '" + ImportSpelling(import.path) +
                              "' introduces conflicting name '" + import.alias +
                              "'; use 'as Alias' or a qualified name",
                          import.span, unit.source->locate(import.span)};
    diagnostic.related.push_back({unit.source->locate(previous->second.first),
                                  "conflicts with " + previous->second.second});
    unit.source->fail(std::move(diagnostic));
  }
  introduced.emplace(
      import.alias,
      std::pair{import.span, "import '" + ImportSpelling(import.path) + "'"});
  if (import.path == Type::string_view_path) {
    // D780: `std::string::StringView` names the lang item in the leaf
    // (auto-loaded by the name), without loading std::string itself.
    unit.builtin_types[import.alias] = LangItem::StringView;
    return false;
  }
  if (import.path == Type::cstr_path || import.path == Type::wstr_path) {
    // SA.5 (D785): `std::ffi::CStr` / `WStr` name the lang items in the leaf
    // std::ffi::cstr (auto-loaded by the name), without loading std::ffi
    // itself.
    unit.builtin_types[import.alias] =
        import.path == Type::cstr_path ? LangItem::CStr : LangItem::WStr;
    return false;
  }
  auto selected = ResolveRequest(unit, import, import.path);
  std::string member;
  if (!selected.package_entry && !Available(unit, import, selected)) {
    const auto dot = import.path.find_last_of('.');
    if (dot != std::string::npos) {
      auto parent = ResolveRequest(unit, import, import.path.substr(0, dot));
      if (Available(unit, import, parent) || parent.package_entry) {
        member = import.path.substr(dot + 1);
        selected = std::move(parent);
      }
    }
  }
  if (!member.empty()) {
    Request routed_req;
    std::string routed_sym;
    if (ResolveExportRoute(unit, selected, member, routed_req, routed_sym)) {
      const size_t dependency = LoadUnit(unit, import, routed_req);
      if (active_.contains(dependency)) {
        unit.source->fail("E0901",
                          "cyclic module imports are not implemented: '" +
                              ImportSpelling(import.path) + "'",
                          import.span);
      }
      auto imported = ResolveSymbol(unit, import, dependency, routed_sym);
      unit.imported_symbols.emplace(import.alias, imported);
      unit.symbol_paths.emplace(import.path, std::move(imported));
      if (!complete_.contains(dependency)) {
        stack.push_back(EnterUnit(dependency));
      }
      return false;
    }
  }
  const size_t dependency = LoadUnit(unit, import, selected);
  if (active_.contains(dependency)) {
    unit.source->fail("E0901",
                      "cyclic module imports are not implemented: '" +
                          ImportSpelling(import.path) + "'",
                      import.span);
  }
  if (member.empty() && import.public_symbol) {
    const auto path = ImportSpelling(import.path);
    diagnostic_rules::fail(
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
      return true;
    }
  }
  if (member.empty()) {
    unit.imports[import.alias] = dependency;
    if (auto existing = unit.import_paths.find(import.path);
        existing != unit.import_paths.end() && existing->second != dependency) {
      unit.source->fail("E0112",
                        "one imported module path selects two identities",
                        import.span);
    }
    unit.import_paths[import.path] = dependency;
  } else {
    auto imported = ResolveSymbol(unit, import, dependency, member);
    unit.imported_symbols.emplace(import.alias, imported);
    unit.symbol_paths.emplace(import.path, std::move(imported));
  }
  if (!complete_.contains(dependency)) {
    stack.push_back(EnterUnit(dependency));
  }
  return false;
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

void ModuleLoader::VisitImports(size_t root_index) {
  if (complete_.contains(root_index)) {
    return;
  }
  std::vector<Frame> stack;
  stack.push_back(EnterUnit(root_index));
  while (!stack.empty()) {
    PollCancellation();  // each module step (D212)
    auto& frame = stack.back();
    auto& unit = *program_.units[frame.index];
    if (frame.next == unit.module.imports.size()) {
      ResolveEmbeds(unit, root_, source_plan_, program_.inputs_log);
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
    bool followed = false, deferred = false;
    try {
      followed = recover(*unit.source, [&] {
        deferred = Follow(unit, import, *frame.introduced, stack);
      });
    } catch (const Stop&) {
      if (!partial_) {
        throw;
      }
    }
    if (!followed) {
      Forget(unit, import, loaded, alias_taken);
    } else if (deferred) {
      --stack[frame_index].next;  // retried after the dependency's visit
    }
  }
}

}  // namespace crux::modules_internal
