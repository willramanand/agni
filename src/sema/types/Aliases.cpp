#include "sema/types/Aliases.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <optional>
#include <string>

#include "model/Declarations.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "sema/Context.hpp"
#include "sema/DeclarationIndex.hpp"
#include "sema/MemberLookup.hpp"

namespace Agni
{

auto FindAlias(Module& module, const std::string& name) -> TypeAlias*
{
    if (!module.m_AliasIndex)
    {
        std::fputs("internal error: type alias lookup before the declare pass\n", stderr);
        std::fflush(stderr);
        std::abort();
    }
    const auto k_Found = module.m_AliasIndex->find(name);
    return k_Found == module.m_AliasIndex->end() ? nullptr : &module.m_Aliases[k_Found->second];
}
auto OwnerUnit(const Program& program, const Module& module) -> Unit&
{
    if (program.m_CheckIndex)
    {
        if (Unit* owner = program.m_CheckIndex->Declarations().UnitFor(module))
        {
            return *owner;
        }
    }
    for (const auto& unit : program.m_Units)
    {
        if (&unit->m_Module == &module)
        {
            return *unit;
        }
    }
    std::fputs("internal error: type alias module has no unit\n", stderr);
    std::fflush(stderr);
    std::abort();
}
auto FindVisibleAlias(Program& program, Unit& unit, const std::string& name) -> std::optional<VisibleAlias>
{
    const auto k_Selected = FindModuleMember(program, unit, name);
    if (!k_Selected && name.find('.') != std::string::npos)
    {
        return {};
    }
    Module* target = k_Selected ? k_Selected->first : &unit.m_Module;
    const std::string& member = k_Selected ? k_Selected->second : name;
    if (!target->m_AliasIndex)
    {
        return {};
    }
    const auto* alias = FindAlias(*target, member);
    if (!alias || (target != &unit.m_Module && !alias->m_PublicSymbol))
    {
        return {};
    }
    return VisibleAlias{OwnerUnit(program, *target), *alias};
}
auto ExpandWrittenAlias(Program& program, Unit& unit, const Type& written) -> WrittenType
{
    WrittenType current{&written, &unit};
    for (;;)
    {
        if (current.m_Type->m_Form != Type::Form::Named || current.m_Type->m_Args || current.m_Type->m_Name == "bool")
        {
            return current;
        }
        auto alias = FindVisibleAlias(program, *current.m_Scope, current.m_Type->m_Name.Str());
        if (!alias || !alias->m_Alias.m_Generics.empty())
        {
            return current;
        }
        current = {&alias->m_Alias.m_Target, const_cast<Unit*>(&alias->m_Owner)};
    }
}
// Whether a written C-boundary type is native `bool`, spelled directly or
// through type aliases; `c_bool` (bool inside Agni, `_Bool` at the boundary)
// and its aliases are not.
auto SpellsNativeBool(Program& program, Unit& unit, const Type& written) -> bool
{
    const Type& type = *ExpandWrittenAlias(program, unit, written).m_Type;
    return type.m_Form == Type::Form::Named && !type.m_Args && type.m_Name == "bool";
}

namespace
{
// IS1 A7 slice 2 (D726): one spelling-independent text per written type, so a
// qualifier read through an import alias, a module path or a type alias
// (`o::Mul<F>`, `m::Vec3`) compares equal to its declaration's (`Mul<f32>`).
// Unresolved names keep their text; a const value argument has no canonical
// text (nullopt: only the written spelling matches).
auto SpellingKeyAtDepth(Program& program, Unit& unit, const Type& type, int depth) -> std::optional<std::string>
{
    if (depth > 64)
    {
        return std::nullopt; // an alias cycle; resolve_type reports it
    }
    if (type.m_Form != Type::Form::Named)
    {
        // A leaf form keeps its name (`T` / `U` of Type::Form::Parameter differ).
        std::string text = std::to_string(static_cast<int>(type.m_Form)) + '(' + type.m_Name.Str();
        if (type.m_Element)
        {
            auto element = SpellingKeyAtDepth(program, unit, *type.m_Element, depth + 1);
            if (!element)
            {
                return std::nullopt;
            }
            text += *element;
        }
        if (type.m_Error)
        {
            auto error = SpellingKeyAtDepth(program, unit, *type.m_Error, depth + 1);
            if (!error)
            {
                return std::nullopt;
            }
            text += ',' + *error;
        }
        if (type.m_Form == Type::Form::Array)
        {
            text += '[' + (type.m_LengthText.Empty() ? std::to_string(type.m_Length) : type.m_LengthText.Str()) + ']';
        }
        return text + ')';
    }
    std::string args;
    if (type.m_Args)
    {
        for (const auto& a : *type.m_Args)
        {
            if (a.m_Value)
            {
                return std::nullopt;
            }
            auto text = SpellingKeyAtDepth(program, unit, a.m_Type, depth + 1);
            if (!text)
            {
                return std::nullopt;
            }
            args += (args.empty() ? "<" : ",") + *text;
        }
        args += args.empty() ? "" : ">";
    }
    const std::string k_Name = type.m_Name.Str();
    const auto k_Member = FindModuleMember(program, unit, k_Name);
    const Module* home = k_Member ? k_Member->first : &unit.m_Module;
    const std::string& local = k_Member ? k_Member->second : k_Name;
    for (const auto& alias : home->m_Aliases)
    {
        if (alias.m_Name == local && alias.m_Generics.empty() && !type.m_Args)
        {
            Unit* owner = FindDeclaringUnit(program, *home);
            return owner ? SpellingKeyAtDepth(program, *owner, alias.m_Target, depth + 1) : std::nullopt;
        }
    }
    const bool k_Declared = std::ranges::any_of(home->m_Structures,
                                                [&](const auto& s)
                                                {
                                                    return s.m_Name == local;
                                                }) ||
                            std::ranges::any_of(home->m_Enumerations,
                                                [&](const auto& e)
                                                {
                                                    return e.m_Name == local;
                                                }) ||
                            std::ranges::any_of(home->m_Interfaces,
                                                [&](const auto& i)
                                                {
                                                    return i.m_Name == local;
                                                });
    if (k_Declared || home != &unit.m_Module)
    {
        return home->m_Name + "::" + local + args;
    }
    return k_Name + args; // a primitive or an unknown name
}
} // namespace
auto SpellingKey(Program& program, Unit& unit, const Type& type) -> std::optional<std::string>
{
    return SpellingKeyAtDepth(program, unit, type, 0);
}
} // namespace Agni
