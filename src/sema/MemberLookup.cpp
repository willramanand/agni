#include "sema/MemberLookup.hpp"

#include <cstdio>
#include <cstdlib>
#include <expected>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>

#include "language/LangItems.hpp"
#include "diagnostics/Recovery.hpp"
#include "model/Declarations.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "sema/body/WorkerContext.hpp"
#include "sema/Context.hpp"
#include "sema/DeclarationIndex.hpp"
#include "sema/ImportedSymbols.hpp"
#include "sema/NameLookup.hpp"
#include "sema/passes/Deprecation.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"

namespace Agni {

namespace {
Unit* LookupUnit(const Program& program, const Module& module) {
  if (program.m_CheckIndex) {
    return program.m_CheckIndex->Declarations().UnitFor(module);
  }
  for (auto& u : program.m_Units) {
    if (&u->m_Module == &module) {
      return u.get();
    }
  }
  return nullptr;
}
}  // namespace
Unit* FindDeclaringUnit(Program& program, const Module& module) {
  return LookupUnit(program, module);
}
const Unit* FindDeclaringUnit(const Program& program, const Module& module) {
  return LookupUnit(program, module);
}

Module* ExactModule(Program& program, Unit& unit, const std::string& prefix) {
  // Every unit is owned mutable by `program`; exact_unit is const only to serve
  // the LSP.
  const auto* found = exact_unit(program, unit, prefix);
  return found ? &const_cast<Unit*>(found)->m_Module : nullptr;
}
// `prefix::name` through a module import: the module and the member's name in
// it. A member the module only re-exports (`pub import`, R5.3d) resolves to the
// defining module and item; the module is null when `prefix` names no imported
// module.
std::pair<Module*, std::string> ExactMember(Program& program, Unit& unit,
                                            const std::string& prefix,
                                            const std::string& name) {
  const auto* found = exact_unit(program, unit, prefix);
  if (!found) {
    return {nullptr, name};
  }
  if (auto re = found->m_ImportedSymbols.find(name);
      found != &unit && re != found->m_ImportedSymbols.end() &&
      re->second.m_Reexported) {
    return {&program.m_Units[re->second.m_Unit]->m_Module, re->second.m_Name};
  }
  return {&const_cast<Unit*>(found)->m_Module, name};
}
std::optional<std::pair<Module*, std::string>> FindModuleMember(
    Program& program, Unit& unit, const std::string& name) {
  if (const auto* symbol = FindImportedSymbol(unit, name)) {
    return std::pair{&program.m_Units[symbol->m_Unit]->m_Module, symbol->m_Name};
  }
  auto boundary = name.find_last_of('.');
  while (boundary != std::string::npos) {
    if (const auto* symbol =
            FindImportedSymbol(unit, name.substr(0, boundary))) {
      return std::pair{&program.m_Units[symbol->m_Unit]->m_Module,
                       symbol->m_Name + name.substr(boundary)};
    }
    if (const auto* found =
            exact_unit(program, unit, name.substr(0, boundary))) {
      auto rest = name.substr(boundary + 1);
      // R5.3d: `facade::X` names what the facade's `pub import` re-exports: the
      // defining declaration (same identity), never a copy in the facade.
      const auto first = rest.find('.');
      if (auto re = found->m_ImportedSymbols.find(rest.substr(0, first));
          found != &unit && re != found->m_ImportedSymbols.end() &&
          re->second.m_Reexported) {
        return std::pair{
            &program.m_Units[re->second.m_Unit]->m_Module,
            re->second.m_Name +
                (first == std::string::npos ? "" : rest.substr(first))};
      }
      return std::pair{&const_cast<Unit*>(found)->m_Module, std::move(rest)};
    }
    boundary = boundary == 0 ? std::string::npos
                             : name.find_last_of('.', boundary - 1);
  }
  // A built-in type import (`import std::ffi::CStr;`, D780 / D785) binds no
  // symbol: its static members (`CStr.from_bytes_with_nul_unchecked`) live in
  // the lang item's leaf module.
  const auto root = name.find('.');
  if (const auto builtin = unit.m_BuiltinTypes.find(name.substr(0, root));
      root != std::string::npos && builtin != unit.m_BuiltinTypes.end()) {
    const std::string_view internal = LangItemSpec(builtin->second).m_Path;
    const auto dot = internal.rfind('.');
    const std::string_view mod_name = internal.substr(0, dot);
    if (program.m_CheckIndex) {
      const auto found =
          program.m_CheckIndex->Declarations().UnitsNamed(mod_name);
      if (!found.empty()) {
        return std::pair{
            &found.front()->m_Module,
            std::string(internal.substr(dot + 1)) + name.substr(root)};
      }
    } else {
      for (auto& candidate : program.m_Units) {
        if (candidate->m_Module.m_Name == mod_name) {
          return std::pair{
              &candidate->m_Module,
              std::string(internal.substr(dot + 1)) + name.substr(root)};
        }
      }
    }
  }
  return {};
}

std::expected<const Constant*, std::string> FindConstant(
    const Module& module, const std::string& name) {
  if (!module.m_ConstantIndex) {
    return std::unexpected("constant lookup before the declare pass");
  }
  auto found = module.m_ConstantIndex->find(name);
  return found == module.m_ConstantIndex->end()
             ? nullptr
             : &module.m_Constants[found->second];
}

const Constant* LookupConstantOrAbort(const Module& module,
                                      const std::string& name) {
  const auto lookup = FindConstant(module, name);
  if (!lookup) {
    std::fprintf(stderr, "internal error: %s\n", lookup.error().c_str());
    std::fflush(stderr);
    std::abort();
  }
  return *lookup;
}

namespace {
// Both declaration registration and a written interface reference need the
// first matching declaration. The latter also checks visibility and arity.
const Interface* LookupInterface(Program& program, Unit& unit,
                                 const Type& written, Module*& home) {
  std::string name = written.m_Name;
  home = &unit.m_Module;
  if (auto dot = name.rfind('.'); dot != std::string::npos) {
    std::tie(home, name) =
        ExactMember(program, unit, name.substr(0, dot), name.substr(dot + 1));
  } else if (Module* imported = FindImportedInterface(program, unit, name)) {
    home = imported;
  }
  if (!home) {
    return nullptr;
  }
  for (const auto& candidate : home->m_Interfaces) {
    if (candidate.m_Name != name) {
      continue;
    }

    return &candidate;
  }
  return nullptr;
}
}  // namespace

const Interface* FindWrittenInterface(Program& program, Unit& unit,
                                      const Type& written) {
  Module* home = nullptr;
  return LookupInterface(program, unit, written, home);
}
// R4d d1: the interface a written `&X` / `&mut X` referent names (`I`, `m::I`,
// an imported `I`), else null. Privacy and generic interfaces are refused here
// (E0111 / E0901).

const Interface* ReferenceInterface(Program& program, Unit& unit,
                                    const Type& written, Span span) {
  if (written.m_Form != Type::Form::Named) {
    return nullptr;
  }
  Module* home = nullptr;
  const auto* found = LookupInterface(program, unit, written, home);
  if (!found) {
    return nullptr;
  }
  const auto& candidate = *found;
  Source* source_ptr = ActiveUnitSource(unit);
  if (!source_ptr) {
    return nullptr;
  }
  auto& source = *source_ptr;
  if (home != &unit.m_Module && !candidate.m_PublicSymbol) {
    RecordThreadStop(
        source, "E0111",
        "interface '" + written.m_Name + "' is private to module " + home->m_Name,
        span);
    return nullptr;
  }
  if (!candidate.m_Generics.empty() || written.m_Args) {
    RecordThreadStop(source, "E0901",
                     "a reference to generic interface '" + written.m_Name +
                         "' (dynamic dispatch) is not implemented",
                     span);
    return nullptr;
  }
  if (const auto info = FindDeprecation(candidate.m_Annotations)) {
    EmitDeprecationWarning(program, unit, source, span, candidate.m_Name, *info,
                           &candidate);
  }

  return found;
}

// R4d d1: the interface an interface reference's referent names
// (Type::Form::Interface).
const Interface* InterfaceOf(const Program& program, const Type& referent) {
  const std::string& name = referent.m_Name;
  const auto dot = name.rfind('.');
  if (dot == std::string::npos) {
    return nullptr;
  }
  const std::string_view mod_name = std::string_view(name).substr(0, dot);
  const std::string_view iface_name = std::string_view(name).substr(dot + 1);
  if (program.m_CheckIndex) {
    for (const Unit* u :
         program.m_CheckIndex->Declarations().UnitsNamed(mod_name)) {
      for (const auto& candidate : u->m_Module.m_Interfaces) {
        if (candidate.m_Name == iface_name) {
          return &candidate;
        }
      }
    }
    return nullptr;
  }
  for (const auto& u : program.m_Units) {
    if (u->m_Module.m_Name != mod_name) {
      continue;
    }
    for (const auto& candidate : u->m_Module.m_Interfaces) {
      if (candidate.m_Name == iface_name) {
        return &candidate;
      }
    }
  }
  return nullptr;
}

}  // namespace Agni
