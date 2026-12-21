#include "sema/passes/BodySignatures.hpp"

#include "DiagnosticRules.hpp"
#include "model/Function.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "sema/generics/TypeParameters.hpp"
#include "sema/passes/DeclarationRecovery.hpp"
#include "sema/types/ArrayStorage.hpp"
#include "sema/types/ResultPositions.hpp"

namespace Agni
{

void CheckBodySignatures(Program& program, Unit& unit, DeclarationRecovery& recovery)
{
    for (auto& structure : unit.m_Module.m_Structures)
    {
        if (!structure.m_Generics.empty())
        {
            recovery.Check(*unit.m_Source, structure,
                           [&]
                           {
                               struct TypeParamGuard
                               {
                                   Program& m_Program;
                                   const std::vector<GenericParam>* m_Outer;
                                   ~TypeParamGuard()
                                   {
                                       m_Program.m_TypeParameters = m_Outer;
                                   }
                               };
                               const TypeParamGuard k_Guard{program, program.m_TypeParameters};
                               program.m_TypeParameters = &structure.m_Generics;
                               for (const auto& field : structure.m_Fields)
                               {
                                   RejectLinearArrays(program, *unit.m_Source, field.m_Type, field.m_Span);
                               }
                           });
            continue;
        }
        recovery.Check(*unit.m_Source, structure,
                       [&]
                       {
                           const UninitLinearArrayScope k_UninitScope(structure.m_Type.m_Traits &&
                                                                      structure.m_Type.m_Traits->m_NeverDrops);
                           for (const auto& field : structure.m_Fields)
                           {
                               ValidateArrayStorage(program, *unit.m_Source, field.m_Type, field.m_Span);
                           }
                           ValidateArrayStorage(program, *unit.m_Source, structure.m_Type, structure.m_Span);
                       });
    }
    for (auto& enumeration : unit.m_Module.m_Enumerations)
    {
        if (!enumeration.m_Generics.empty())
        {
            recovery.Check(*unit.m_Source, enumeration,
                           [&]
                           {
                               struct TypeParamGuard
                               {
                                   Program& m_Program;
                                   const std::vector<GenericParam>* m_Outer;
                                   ~TypeParamGuard()
                                   {
                                       m_Program.m_TypeParameters = m_Outer;
                                   }
                               };
                               const TypeParamGuard k_Guard{program, program.m_TypeParameters};
                               program.m_TypeParameters = &enumeration.m_Generics;
                               for (const auto& variant : enumeration.m_Variants)
                               {
                                   for (const auto& field : variant.m_Fields)
                                   {
                                       RejectLinearArrays(program, *unit.m_Source, field.m_Type, field.m_Span);
                                   }
                               }
                           });
            continue;
        }
        recovery.Check(*unit.m_Source, enumeration,
                       [&]
                       {
                           for (const auto& variant : enumeration.m_Variants)
                           {
                               for (const auto& field : variant.m_Fields)
                               {
                                   ValidateArrayStorage(program, *unit.m_Source, field.m_Type, field.m_Span);
                               }
                           }
                           ValidateArrayStorage(program, *unit.m_Source, enumeration.m_Type, enumeration.m_Span);
                       });
    }
    for (auto& function : unit.m_Module.m_Functions)
    {
        recovery.Check(*unit.m_Source, function,
                       [&]
                       {
                           const TypeParameters k_Scope(program, function);
                           ValidateArrayStorage(program, *unit.m_Source, function.m_Result, function.m_Span);
                           for (const auto& parameter : function.m_Parameters)
                           {
                               ValidateArrayStorage(program, *unit.m_Source, parameter.m_Type, parameter.m_Span);
                           }
                       });
    }
    for (auto& fp : unit.m_Module.m_SynthesizedMethods)
    {
        if (!fp->m_DefaultBodyTemplate)
        {
            continue;
        }
        recovery.Check(*unit.m_Source, *fp,
                       [&]
                       {
                           const TypeParameters k_Scope(program, *fp);
                           ValidateArrayStorage(program, *unit.m_Source, fp->m_Result, fp->m_Span);
                           for (const auto& parameter : fp->m_Parameters)
                           {
                               ValidateArrayStorage(program, *unit.m_Source, parameter.m_Type, parameter.m_Span);
                           }
                       });
    }
    const auto k_CheckResult = [&](const Function& f) -> SemaBailKind
    {
        if (f.m_Result.m_Form == Type::Form::SharedReference && f.m_Result.m_Element->m_Form == Type::Form::Named &&
            f.m_Result.m_Element->RefStruct() && f.m_Result.m_Element->ContainsMutableBorrow())
        {
            auto d = DiagnosticRules::Error(*unit.m_Source, DiagnosticRules::k_MutableCarrier, f.m_Span,
                                            "a returned shared reference to a ref struct or ref "
                                            "enum cannot carry mutable borrows yet",
                                            "declare-result",
                                            "The checker cannot preserve exclusive access through a shared "
                                            "result. Return a shared view of just the data the caller needs.");
            const Span k_Sig = DiagnosticRules::Signature(f);
            if (k_Sig.m_Start < k_Sig.m_End && k_Sig.m_End <= unit.m_Source->m_Text.size())
            {
                d.m_Facts->m_Origin.push_back(
                    {"contract", unit.m_Source->Locate(k_Sig), "the referenced result type contains a mutable borrow"});
            }
            return RecordStop(*unit.m_Source, std::move(d));
        }
        ChargeNominalResults(program, *unit.m_Source, f.m_Result, f.m_Span);
        return SemaBailKind::None;
    };
    for (auto& function : unit.m_Module.m_Functions)
    {
        recovery.Check(*unit.m_Source, function,
                       [&]() -> SemaBailKind
                       {
                           if (const auto k_Bail = k_CheckResult(function); k_Bail != SemaBailKind::None)
                           {
                               return k_Bail;
                           }
                           for (const auto& parameter : function.m_Parameters)
                           {
                               ChargeNominalResults(program, *unit.m_Source, parameter.m_Type, parameter.m_Span);
                           }
                           return SemaBailKind::None;
                       });
    }
    for (auto& fp : unit.m_Module.m_SynthesizedMethods)
    {
        if (!fp->m_DefaultBodyTemplate)
        {
            continue;
        }
        recovery.Check(*unit.m_Source, *fp,
                       [&]() -> SemaBailKind
                       {
                           if (const auto k_Bail = k_CheckResult(*fp); k_Bail != SemaBailKind::None)
                           {
                               return k_Bail;
                           }
                           for (const auto& parameter : fp->m_Parameters)
                           {
                               ChargeNominalResults(program, *unit.m_Source, parameter.m_Type, parameter.m_Span);
                           }
                           return SemaBailKind::None;
                       });
    }
    recovery.Propagate(program);
}

} // namespace Agni
