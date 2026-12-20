#include "sema/passes/AnnotationDeclarations.hpp"

#include <cstddef>
#include <cstdint>
#include <set>
#include <string>

#include "model/Annotation.hpp"
#include "model/Declarations.hpp"
#include "model/Display.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "sema/passes/DeclarationRecovery.hpp"
#include "sema/passes/Units.hpp"
#include "source/SourceFile.hpp"

namespace Agni
{

namespace
{
auto Representable(const Program& program, const Type& t, std::set<std::string>& seen, std::string& reason) -> bool
{
    if (t.m_Form == Type::Form::Named)
    {
        if (t.m_Name == "bool" || t.Integer() || t.Floating() || t.Character() || t.StringView())
        {
            return true;
        }
        if (const auto k_En = program.m_Enumerations->find(t.m_Name); k_En != program.m_Enumerations->end())
        {
            for (const auto& variant : k_En->second->m_Variants)
            {
                if (!variant.m_Inactive && !variant.m_Fields.empty())
                {
                    reason = DisplayType(t) + " (payload-carrying enum)";
                    return false;
                }
            }
            return true;
        }
        if (const auto k_St = program.m_Structures->find(t.m_Name); k_St != program.m_Structures->end())
        {
            const Structure& nested = *k_St->second;
            if (nested.m_CUnion || nested.m_Distinct || nested.m_CEnum || nested.m_COpaque || nested.m_Linear ||
                nested.m_Tuple || !nested.m_Type.Copyable())
            {
                reason = DisplayType(t);
                return false;
            }
            if (!seen.insert(nested.m_Type.m_Name.Str()).second)
            {
                return true;
            }
            for (const auto& f : nested.m_Fields)
            {
                if (!f.m_Type.Copyable() || !Representable(program, f.m_Type, seen, reason))
                {
                    if (reason.empty())
                    {
                        reason = DisplayType(f.m_Type);
                    }
                    seen.erase(nested.m_Type.m_Name.Str());
                    return false;
                }
            }
            seen.erase(nested.m_Type.m_Name.Str());
            return true;
        }
        reason = DisplayType(t);
        return false;
    }
    if (t.m_Form == Type::Form::Array)
    {
        if (t.m_Length == Type::k_Unsized || !t.m_Element)
        {
            reason = DisplayType(t);
            return false;
        }
        return Representable(program, *t.m_Element, seen, reason);
    }
    reason = DisplayType(t);
    return false;
}
auto AnnotationTargets(const BuiltinAnnotation& annotation) -> uint8_t
{
    unsigned targets = 0;
    const auto k_AddTarget = [&](const std::string& t)
    {
        if (t == "struct")
        {
            targets |= 1U << 0U;
        }
        else if (t == "enum")
        {
            targets |= 1U << 1U;
        }
        else if (t == "field")
        {
            targets |= 1U << 2U;
        }
        else if (t == "variant")
        {
            targets |= 1U << 3U;
        }
        else if (t == "fn")
        {
            targets |= 1U << 4U;
        }
    };
    if (annotation.m_Text)
    {
        k_AddTarget(*annotation.m_Text);
    }
    for (const auto& more : annotation.m_MoreTexts)
    {
        k_AddTarget(more);
    }

    return static_cast<uint8_t>(targets);
}
} // namespace

void CheckAnnotationDeclarations(Program& program, const PhaseUnits& units, DeclarationRecovery& recovery)
{
    for (const size_t k_Index : units.DeclarationOrder())
    {
        auto& unit = program.m_Units[k_Index];
        for (auto& structure : unit->m_Module.m_Structures)
        {
            const BuiltinAnnotation* metaAnn = nullptr;
            for (const auto& a : structure.m_Annotations)
            {
                if (a.m_Space == "meta" && a.m_Name == "annotation")
                {
                    metaAnn = &a;
                    break;
                }
            }
            if (!metaAnn || structure.m_Poisoned)
            {
                continue;
            }

            structure.m_MetaAnnotationTargets = AnnotationTargets(*metaAnn);
            recovery.Check(*unit->m_Source, structure,
                           [&]() -> SemaBailKind
                           {
                               if (!structure.m_Generics.empty())
                               {
                                   return FailNonThrowing(*unit->m_Source, "E0901",
                                                          "generic `@meta::annotation` structs are not supported",
                                                          structure.m_Span);
                               }
                               if (structure.m_CUnion || structure.m_Distinct || structure.m_CEnum ||
                                   structure.m_COpaque || structure.m_Linear)
                               {
                                   return FailNonThrowing(*unit->m_Source, "E0807",
                                                          "@meta::annotation cannot mark '" + structure.m_Name + "'",
                                                          structure.m_Span);
                               }
                               if (!structure.m_Type.Copyable())
                               {
                                   return FailNonThrowing(*unit->m_Source, "E0807",
                                                          "@meta::annotation struct '" + structure.m_Name +
                                                              "' must be Copy",
                                                          structure.m_Span);
                               }
                               for (const auto& field : structure.m_Fields)
                               {
                                   std::set<std::string> seen{structure.m_Type.m_Name.Str()};
                                   std::string bad;
                                   if (!field.m_Type.Copyable() || !Representable(program, field.m_Type, seen, bad))
                                   {
                                       if (bad.empty())
                                       {
                                           bad = DisplayType(field.m_Type);
                                       }
                                       return FailNonThrowing(*unit->m_Source, "E0807",
                                                              "@meta::annotation struct '" + structure.m_Name +
                                                                  "' field '" + field.m_Name +
                                                                  "' has non-const-representable type `" + bad + "`",
                                                              field.m_Span);
                                   }
                               }
                               return SemaBailKind::None;
                           });
        }
    }
}

} // namespace Agni
