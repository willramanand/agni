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

namespace Agni
{

namespace
{
auto LookupUnit(const Program& program, const Module& module) -> Unit*
{
    if (program.m_CheckIndex)
    {
        return program.m_CheckIndex->Declarations().UnitFor(module);
    }
    for (const auto& u : program.m_Units)
    {
        if (&u->m_Module == &module)
        {
            return u.get();
        }
    }
    return nullptr;
}
auto MutableModule(const Program& program, const Unit* found) -> Module*
{
    if (!found)
    {
        return nullptr;
    }
    auto* unit = LookupUnit(program, found->m_Module);
    return unit ? &unit->m_Module : nullptr;
}
} // namespace
// NOLINTNEXTLINE(misc-const-correctness) -- public overload preserves Program& -> Unit* return type
auto FindDeclaringUnit(Program& program, const Module& module) -> Unit*
{
    return LookupUnit(program, module);
}
auto FindDeclaringUnit(const Program& program, const Module& module) -> const Unit*
{
    return LookupUnit(program, module);
}

auto ExactModule(const Program& program, const Unit& unit, const std::string& prefix) -> Module*
{
    return MutableModule(program, ExactUnit(program, unit, prefix));
}
// `prefix::name` through a module import: the module and the member's name in
// it. A member the module only re-exports (`pub import`, R5.3d) resolves to the
// defining module and item; the module is null when `prefix` names no imported
// module.
auto ExactMember(Program& program, const Unit& unit, const std::string& prefix, const std::string& name)
    -> std::pair<Module*, std::string>
{
    const auto* found = ExactUnit(program, unit, prefix);
    if (!found)
    {
        return {nullptr, name};
    }
    if (const auto k_Re = found->m_ImportedSymbols.find(name);
        found != &unit && k_Re != found->m_ImportedSymbols.end() && k_Re->second.m_Reexported)
    {
        return {&program.m_Units[k_Re->second.m_Unit]->m_Module, k_Re->second.m_Name};
    }
    return {MutableModule(program, found), name};
}
auto FindModuleMember(Program& program, Unit& unit, const std::string& name)
    -> std::optional<std::pair<Module*, std::string>>
{
    if (const auto* symbol = FindImportedSymbol(unit, name))
    {
        return std::pair{&program.m_Units[symbol->m_Unit]->m_Module, symbol->m_Name};
    }
    auto boundary = name.find_last_of('.');
    while (boundary != std::string::npos)
    {
        const auto k_Prefix = name.substr(0, boundary);
        if (const auto* found = ExactUnit(program, unit, k_Prefix))
        {
            auto rest = name.substr(boundary + 1);
            // R5.3d: `facade::X` names what the facade's `pub import` re-exports: the
            // defining declaration (same identity), never a copy in the facade.
            const auto k_First = rest.find('.');
            if (const auto k_Re = found->m_ImportedSymbols.find(rest.substr(0, k_First));
                found != &unit && k_Re != found->m_ImportedSymbols.end() && k_Re->second.m_Reexported)
            {
                return std::pair{&program.m_Units[k_Re->second.m_Unit]->m_Module,
                                 k_Re->second.m_Name + (k_First == std::string::npos ? "" : rest.substr(k_First))};
            }
            return std::pair{MutableModule(program, found), std::move(rest)};
        }
        if (const auto* symbol = FindImportedSymbol(unit, k_Prefix);
            symbol && symbol->m_Kind != Unit::ImportedSymbol::Kind::Function)
        {
            return std::pair{&program.m_Units[symbol->m_Unit]->m_Module, symbol->m_Name + name.substr(boundary)};
        }
        boundary = boundary == 0 ? std::string::npos : name.find_last_of('.', boundary - 1);
    }
    // A built-in type import (`import std::ffi::CStr;`, D780 / D785) binds no
    // symbol: its static members (`CStr.from_bytes_with_nul_unchecked`) live in
    // the lang item's leaf module.
    const auto k_Root = name.find('.');
    if (const auto k_Builtin = unit.m_BuiltinTypes.find(name.substr(0, k_Root));
        k_Root != std::string::npos && k_Builtin != unit.m_BuiltinTypes.end())
    {
        const std::string_view k_Internal = LangItemSpec(k_Builtin->second).m_Path;
        const auto k_Dot = k_Internal.rfind('.');
        const std::string_view k_ModName = k_Internal.substr(0, k_Dot);
        if (program.m_CheckIndex)
        {
            const auto k_Found = program.m_CheckIndex->Declarations().UnitsNamed(k_ModName);
            if (!k_Found.empty())
            {
                return std::pair{&k_Found.front()->m_Module,
                                 std::string(k_Internal.substr(k_Dot + 1)) + name.substr(k_Root)};
            }
        }
        else
        {
            for (const auto& candidate : program.m_Units)
            {
                if (candidate->m_Module.m_Name == k_ModName)
                {
                    return std::pair{&candidate->m_Module,
                                     std::string(k_Internal.substr(k_Dot + 1)) + name.substr(k_Root)};
                }
            }
        }
    }
    return {};
}

auto FindConstant(const Module& module, const std::string& name) -> std::expected<const Constant*, std::string>
{
    if (!module.m_ConstantIndex)
    {
        return std::unexpected("constant lookup before the declare pass");
    }
    const auto k_Found = module.m_ConstantIndex->find(name);
    return k_Found == module.m_ConstantIndex->end() ? nullptr : &module.m_Constants[k_Found->second];
}

auto LookupConstantOrAbort(const Module& module, const std::string& name) -> const Constant*
{
    const auto k_Lookup = FindConstant(module, name);
    if (!k_Lookup)
    {
        std::fprintf(stderr, "internal error: %s\n", k_Lookup.error().c_str());
        std::fflush(stderr);
        std::abort();
    }
    return *k_Lookup;
}

namespace
{
// Both declaration registration and a written interface reference need the
// first matching declaration. The latter also checks visibility and arity.
auto LookupInterface(Program& program, Unit& unit, const Type& written, Module*& home) -> const Interface*
{
    std::string name = written.m_Name;
    home = &unit.m_Module;
    if (const auto k_Dot = name.rfind('.'); k_Dot != std::string::npos)
    {
        std::tie(home, name) = ExactMember(program, unit, name.substr(0, k_Dot), name.substr(k_Dot + 1));
    }
    else if (Module* imported = FindImportedInterface(program, unit, name))
    {
        home = imported;
    }
    if (!home)
    {
        return nullptr;
    }
    for (const auto& candidate : home->m_Interfaces)
    {
        if (candidate.m_Name != name)
        {
            continue;
        }

        return &candidate;
    }
    return nullptr;
}
} // namespace

auto FindWrittenInterface(Program& program, Unit& unit, const Type& written) -> const Interface*
{
    Module* home = nullptr;
    return LookupInterface(program, unit, written, home);
}
// R4d d1: the interface a written `&X` / `&mut X` referent names (`I`, `m::I`,
// an imported `I`), else null. Privacy and generic interfaces are refused here
// (E0111 / E0901).

auto ReferenceInterface(Program& program, Unit& unit, const Type& written, Span span) -> const Interface*
{
    if (written.m_Form != Type::Form::Named)
    {
        return nullptr;
    }
    Module* home = nullptr;
    const auto* found = LookupInterface(program, unit, written, home);
    if (!found)
    {
        return nullptr;
    }
    const auto& candidate = *found;
    Source* sourcePtr = ActiveUnitSource(unit);
    if (!sourcePtr)
    {
        return nullptr;
    }
    auto& source = *sourcePtr;
    if (home != &unit.m_Module && !candidate.m_PublicSymbol)
    {
        RecordThreadStop(source, "E0111", "interface '" + written.m_Name + "' is private to module " + home->m_Name,
                         span);
        return nullptr;
    }
    if (!candidate.m_Generics.empty() || written.m_Args)
    {
        RecordThreadStop(
            source, "E0901",
            "a reference to generic interface '" + written.m_Name + "' (dynamic dispatch) is not implemented", span);
        return nullptr;
    }
    if (const auto k_Info = FindDeprecation(candidate.m_Annotations))
    {
        EmitDeprecationWarning(program, unit, source, span, candidate.m_Name, *k_Info, &candidate);
    }

    return found;
}

// R4d d1: the interface an interface reference's referent names
// (Type::Form::Interface).
auto InterfaceOf(const Program& program, const Type& referent) -> const Interface*
{
    const std::string& name = referent.m_Name;
    const auto k_Dot = name.rfind('.');
    if (k_Dot == std::string::npos)
    {
        return nullptr;
    }
    const std::string_view k_ModName = std::string_view(name).substr(0, k_Dot);
    const std::string_view k_IfaceName = std::string_view(name).substr(k_Dot + 1);
    if (program.m_CheckIndex)
    {
        for (const Unit* u : program.m_CheckIndex->Declarations().UnitsNamed(k_ModName))
        {
            for (const auto& candidate : u->m_Module.m_Interfaces)
            {
                if (candidate.m_Name == k_IfaceName)
                {
                    return &candidate;
                }
            }
        }
        return nullptr;
    }
    for (const auto& u : program.m_Units)
    {
        if (u->m_Module.m_Name != k_ModName)
        {
            continue;
        }
        for (const auto& candidate : u->m_Module.m_Interfaces)
        {
            if (candidate.m_Name == k_IfaceName)
            {
                return &candidate;
            }
        }
    }
    return nullptr;
}

} // namespace Agni
