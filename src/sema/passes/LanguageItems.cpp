#include "sema/passes/LanguageItems.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>

#include "language/BuiltinRoles.hpp"
#include "language/LangItems.hpp"
#include "model/Annotation.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "sema/passes/DeclarationRecovery.hpp"
#include "source/SourceFile.hpp"

namespace Agni
{

namespace
{
// A recovered source overlay and a hydrated snapshot take the same path here. A
// declaration must match both the sealed annotation and its shipped home.
auto LanguageItemMarker(const Unit& unit, const auto& decl, SemaBailKind& bail) -> const BuiltinAnnotation*
{
    const BuiltinAnnotation* marker = nullptr;
    for (const auto& a : decl.m_Annotations)
    {
        if (a.m_Space == "runtime" && a.m_Name == "lang_item")
        {
            if (!unit.m_ShippedStd)
            {
                bail = FailNonThrowing(*unit.m_Source, "E0801",
                                       "@runtime::lang_item requires a declaration in shipped std", a.m_Span);
                return nullptr;
            }
            if (marker)
            {
                bail = FailNonThrowing(*unit.m_Source, "E0801", "duplicate @runtime::lang_item", a.m_Span);
                return nullptr;
            }
            marker = &a;
        }
    }
    return marker;
}

template <typename Decl>
auto BindLanguageItem(const Unit& unit, const Decl& decl, LangItemKind kind,
                      std::array<const Decl*, k_LangItemSpecs.size()>& slots) -> SemaBailKind
{
    SemaBailKind bail = SemaBailKind::None;
    const auto* marker = LanguageItemMarker(unit, decl, bail);
    if (bail != SemaBailKind::None)
    {
        return bail;
    }
    if (!unit.m_ShippedStd)
    {
        return SemaBailKind::None;
    }
    for (const auto& spec : k_LangItemSpecs)
    {
        const bool k_Home = unit.m_Module.m_Name == spec.Module() && decl.m_Name == spec.Name();
        if (!marker || marker->m_Text != spec.Name())
        {
            if (k_Home && !marker)
            {
                return FailNonThrowing(*unit.m_Source, "E0801", "missing @runtime::lang_item on " + decl.m_Name,
                                       decl.m_Span);
            }
            continue;
        }
        const std::string k_Name(spec.Name());
        if (!k_Home || kind != spec.m_Kind || decl.m_Generics.size() != spec.m_Arity || !decl.m_PublicSymbol)
        {
            std::string module(spec.Module());
            for (auto dot = module.find('.'); dot != std::string::npos; dot = module.find('.'))
            {
                module.replace(dot, 1, "::");
            }
            const auto* label = spec.m_Kind == LangItemKind::Interface   ? "interface "
                                : spec.m_Kind == LangItemKind::Enum      ? "enum "
                                : spec.m_Kind == LangItemKind::RefStruct ? "ref struct "
                                : spec.m_Kind == LangItemKind::CStruct   ? "c struct "
                                                                         : "struct ";
            std::string message = "lang item '";
            message.append(k_Name).append("' is the `").append(label).append(k_Name);
            message.append("` of ").append(module);
            return FailNonThrowing(*unit.m_Source, "E0801", std::move(message), marker->m_Span);
        }
        auto& slot = slots[static_cast<size_t>(spec.m_Id)];
        if (slot && slot != &decl)
        {
            return FailNonThrowing(*unit.m_Source, "E0801", "duplicate lang item '" + k_Name + "'", marker->m_Span);
        }
        slot = &decl;
        return SemaBailKind::None;
    }
    if (marker)
    {
        return FailNonThrowing(*unit.m_Source, "E0801", "unknown lang item", marker->m_Span);
    }
    return SemaBailKind::None;
}

auto BindFunctionLanguageItem(Program& program, const Unit& unit, Function& f) -> SemaBailKind
{
    f.m_ReflectSlot = k_ReflectItems.size();
    f.m_ContractSlot = k_ContractItems.size();
    SemaBailKind bail = SemaBailKind::None;
    const auto* marker = LanguageItemMarker(unit, f, bail);
    if (bail != SemaBailKind::None)
    {
        return bail;
    }
    const bool k_ReflectHome = unit.m_ShippedStd && unit.m_Module.m_Name == k_ReflectModule;
    if (k_ReflectHome || (marker && std::ranges::any_of(k_ReflectItems,
                                                        [&](const auto& spec)
                                                        {
                                                            return spec.m_Marker == marker->m_Text;
                                                        })))
    {
        for (size_t i = 0; i < k_ReflectItems.size(); ++i)
        {
            const auto& spec = k_ReflectItems[i];
            if (!marker || marker->m_Text != spec.m_Marker)
            {
                if (k_ReflectHome && !marker && f.m_Name == spec.m_Name)
                {
                    return FailNonThrowing(*unit.m_Source, "E0801", "missing @runtime::lang_item on " + f.m_Name,
                                           f.m_Span);
                }
                continue;
            }
            // Hydrated methods already include their owner's generics. Fresh
            // methods acquire them later in AdoptOwnerGenerics.
            const auto k_Dot = spec.m_Name.find('.');
            const bool k_Method = k_Dot != std::string_view::npos;
            const bool k_Self = !f.m_Parameters.empty() && f.m_Parameters.front().m_Name == "self";
            // Both descriptor methods validate annotation argument 1, after
            // the single type parameter introduced by the descriptor.
            const bool k_Owner = !k_Method || std::ranges::any_of(unit.m_Module.m_Structures,
                                                                  [&](const auto& s)
                                                                  {
                                                                      return s.m_Name == spec.m_Name.substr(0, k_Dot) &&
                                                                             s.m_Generics.size() == 1 &&
                                                                             s.m_PublicSymbol;
                                                                  });
            if (!k_ReflectHome || !k_Owner || f.m_Name != spec.m_Name || !f.m_PublicSymbol || f.m_PackageOnly ||
                unit.m_Module.IsStdOnly(f.m_Name) || f.m_Builtin || f.m_AsyncFunction ||
                f.m_Generics.size() != f.m_OwnerGenerics + spec.m_Arity || f.m_Parameters.size() != spec.m_Parameters ||
                k_Self != k_Method || (k_Method && f.m_Parameters.front().m_Type.m_Form != Type::Form::SharedReference))
            {
                return FailNonThrowing(*unit.m_Source, "E0801",
                                       "lang item '" + *marker->m_Text + "' is the `fn " + std::string(spec.m_Name) +
                                           "` of std::reflect",
                                       marker->m_Span);
            }
            auto& slot = program.m_ReflectDeclarations[i];
            if (slot && slot != &f)
            {
                return FailNonThrowing(*unit.m_Source, "E0801", "duplicate lang item '" + *marker->m_Text + "'",
                                       marker->m_Span);
            }
            slot = &f;
            f.m_ReflectSlot = static_cast<uint8_t>(i);
            return SemaBailKind::None;
        }
    }
    for (size_t i = 0; i < k_ContractItems.size(); ++i)
    {
        const auto& spec = k_ContractItems[i];
        const bool k_Home = unit.m_ShippedStd && unit.m_Module.m_Name == spec.m_Module;
        if (!marker || marker->m_Text != spec.m_Marker)
        {
            if (k_Home && !marker && f.m_Name == spec.m_Name)
            {
                return FailNonThrowing(*unit.m_Source, "E0801", "missing @runtime::lang_item on " + f.m_Name, f.m_Span);
            }
            continue;
        }
        const auto k_Dot = spec.m_Name.find('.');
        const bool k_Method = k_Dot != std::string_view::npos;
        const bool k_Self = !f.m_Parameters.empty() && f.m_Parameters.front().m_Name == "self";
        if (!k_Home || f.m_Name != spec.m_Name || !f.m_PublicSymbol || f.m_PackageOnly ||
            unit.m_Module.IsStdOnly(f.m_Name) || f.m_Builtin || f.m_AsyncFunction ||
            f.m_Generics.size() != f.m_OwnerGenerics + spec.m_Arity || f.m_Parameters.size() != spec.m_Parameters ||
            k_Self != k_Method)
        {
            std::string moduleDisplay(spec.m_Module);
            for (auto pos = moduleDisplay.find('.'); pos != std::string::npos; pos = moduleDisplay.find('.'))
            {
                moduleDisplay.replace(pos, 1, "::");
            }
            return FailNonThrowing(*unit.m_Source, "E0801",
                                   "lang item '" + *marker->m_Text + "' is the `fn " + std::string(spec.m_Name) +
                                       "` of " + moduleDisplay,
                                   marker->m_Span);
        }
        auto& slot = program.m_ContractDeclarations[i];
        if (slot && slot != &f)
        {
            return FailNonThrowing(*unit.m_Source, "E0801", "duplicate lang item '" + *marker->m_Text + "'",
                                   marker->m_Span);
        }
        slot = &f;
        f.m_ContractSlot = static_cast<uint8_t>(i);
        for (auto& gp : f.m_Generics)
        {
            for (const auto& b : gp.m_Bounds)
            {
                if (b == "NoDrop")
                {
                    gp.m_NoDropBound = true;
                }
                else if (b == "Owned")
                {
                    gp.m_OwnedBound = true;
                }
            }
        }
        return SemaBailKind::None;
    }
    if (marker)
    {
        return FailNonThrowing(*unit.m_Source, "E0801", "unknown function lang item", marker->m_Span);
    }
    return SemaBailKind::None;
}

auto BindBuiltin(Program& program, const Unit& unit, Function& function) -> SemaBailKind
{
    function.m_BuiltinSlot = k_BuiltinRoles.size();
    if (!unit.m_ShippedStd)
    {
        return FailNonThrowing(*unit.m_Source, "E0801", "@runtime::builtin attaches to fn declarations in shipped std",
                               function.m_Span);
    }
    for (size_t slot = 0; slot < k_BuiltinRoles.size(); ++slot)
    {
        const auto& role = k_BuiltinRoles[slot];
        if (role.m_Name != function.m_Name || role.Module() != unit.m_Module.m_Name)
        {
            continue;
        }
        if (program.m_BuiltinDeclarations[slot])
        {
            return FailNonThrowing(*unit.m_Source, "E0801", "duplicate runtime builtin '" + function.m_Name + "'",
                                   function.m_Span);
        }
        program.m_BuiltinDeclarations[slot] = &function;
        function.m_BuiltinSlot = static_cast<uint8_t>(slot);
        return SemaBailKind::None;
    }
    return FailNonThrowing(*unit.m_Source, "E0801",
                           "unknown runtime builtin '" + function.m_Name + "' in " + unit.m_Module.m_Name,
                           function.m_Span);
}

} // namespace
void BindLanguageItems(Program& program, DeclarationRecovery& recovery)
{
    size_t structCount = 0;
    size_t enumCount = 0;
    program.m_LangStructs.fill(nullptr);
    program.m_LangEnums.fill(nullptr);
    program.m_LangInterfaces.fill(nullptr);
    program.m_BuiltinDeclarations.fill(nullptr);
    program.m_ReflectDeclarations.fill(nullptr);
    program.m_ContractDeclarations.fill(nullptr);
    for (const auto& unit : program.m_Units)
    {
        structCount += unit->m_Module.m_Structures.size();
        enumCount += unit->m_Module.m_Enumerations.size();
        // Rebind before skipping hydrated or unchanged units. Snapshots store
        // the annotation and generic template, never an address into a Program.
        for (auto& structure : unit->m_Module.m_Structures)
        {
            if (unit->m_ShippedStd || !structure.m_Annotations.empty())
            {
                recovery.Check(*unit->m_Source, structure,
                               [&]() -> SemaBailKind
                               {
                                   const auto k_Kind = structure.m_RefStruct ? LangItemKind::RefStruct
                                                       : structure.m_CLayout ? LangItemKind::CStruct
                                                                             : LangItemKind::Struct;
                                   return BindLanguageItem(*unit, structure, k_Kind, program.m_LangStructs);
                               });
            }
        }
        for (auto& enumeration : unit->m_Module.m_Enumerations)
        {
            if (unit->m_ShippedStd || !enumeration.m_Annotations.empty())
            {
                recovery.Check(*unit->m_Source, enumeration,
                               [&]() -> SemaBailKind
                               {
                                   return BindLanguageItem(*unit, enumeration, LangItemKind::Enum, program.m_LangEnums);
                               });
            }
        }
        for (auto& interface : unit->m_Module.m_Interfaces)
        {
            if (unit->m_ShippedStd || !interface.m_Annotations.empty())
            {
                recovery.Check(*unit->m_Source, interface,
                               [&]() -> SemaBailKind
                               {
                                   return BindLanguageItem(*unit, interface, LangItemKind::Interface,
                                                           program.m_LangInterfaces);
                               });
            }
        }
        for (auto& function : unit->m_Module.m_Functions)
        {
            if (!function.m_Annotations.empty() || unit->m_ShippedStd)
            {
                recovery.Check(*unit->m_Source, function,
                               [&]() -> SemaBailKind
                               {
                                   return BindFunctionLanguageItem(program, *unit, function);
                               });
            }
            if (function.m_Builtin)
            {
                recovery.Check(*unit->m_Source, function,
                               [&]() -> SemaBailKind
                               {
                                   return BindBuiltin(program, *unit, function);
                               });
            }
        }
    }
    program.m_Structures->reserve(program.m_Structures->size() + structCount);
    program.m_Enumerations->reserve(program.m_Enumerations->size() + enumCount);
}

} // namespace Agni
