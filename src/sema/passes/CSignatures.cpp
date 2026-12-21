#include "sema/passes/CSignatures.hpp"

#include <cstddef>
#include <set>
#include <string>
#include <vector>

#include "ir/Builder.hpp"
#include "ir/CheckedShape.hpp"
#include "model/Declarations.hpp"
#include "model/Display.hpp"
#include "model/Function.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "sema/generics/Parameters.hpp"
#include "sema/types/Aliases.hpp"
#include "sema/types/CRepresentation.hpp"
#include "source/PackageSpelling.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"
#include "Target.hpp"

namespace Agni
{

// H6.1 (spec 15): an `extern <abi>` signature names a convention the target has
// (E0608). H6.1b: vectorcall records and `i128` pass by value (HFA / HVA rule,
// lowering/c_abi.cpp).
auto CheckCallingConventionNonThrowing(const Program& program, Source& source, Agni::Abi abi, Span span) -> SemaBailKind
{
    if (!program.m_Target || abi == Agni::Abi::C)
    {
        return SemaBailKind::None;
    }
    if (const char* why = AbiUnsupported(*program.m_Target, abi))
    {
        return FailNonThrowing(source, "E0608",
                               std::string("calling convention '") + Agni::AbiName(abi) +
                                   "' is not available on target " + program.m_Target->m_Name + ": " + why,
                               span);
    }
    return SemaBailKind::None;
}
void CheckCallingConvention(const Program& program, Source& source, Agni::Abi abi, Span span)
{
    (void)CheckCallingConventionNonThrowing(program, source, abi, span);
}

auto CStorageFits(Program& program, Unit& unit, const Type& resolved, const Type& written) -> bool
{
    if (resolved.m_Form == Type::Form::Array)
    {
        // An alias of an array (`type BA = bool[2];`) is expanded first, in its own
        // unit, so the element is the one the alias writes.
        const auto [k_Expanded, k_Scope] = ExpandWrittenAlias(program, unit, written);
        return resolved.m_Length != Type::k_Unsized && resolved.m_Element &&
               CStorageFits(program, *k_Scope, *resolved.m_Element,
                            k_Expanded->m_Form == Type::Form::Array && k_Expanded->m_Element ? *k_Expanded->m_Element
                                                                                             : *k_Expanded);
    }
    const bool k_NativeBool = SpellsNativeBool(program, unit, written);
    const bool k_Scalar =
        resolved.m_Form == Type::Form::Named && !resolved.Character() && resolved.Bits() != 0 && resolved.Bits() <= 128;
    if ((k_Scalar && !k_NativeBool) || resolved.Pointer() || resolved.CFnPointer() || resolved.NullNiche() ||
        IsCDistinctValue(program, resolved))
    {
        return true;
    }
    if (CRecord(program, resolved))
    {
        Lowering::IrTypes types;
        std::set<std::string> open;
        const auto k_Laid = CheckedIrShape(types, program, resolved, open);
        return !k_Laid || types.AllocSize(*k_Laid) != 0;
    }
    return false;
}
// Spec 14 allowed ABI elements (R6a.1 subset): fixed-width integers / floats,
// target C scalars, `c_bool`, raw pointers; a void (or `never`) result.
// `written` = the parsed parameter types then the result, before resolution: a
// written native `bool` is refused.
auto CheckCSignatureType(Program& program, Unit& unit, Agni::Abi abi, const Type& resolved, const Type& spelled,
                         Span span, bool result) -> SemaBailKind
{
    const bool k_NativeBool = SpellsNativeBool(program, unit, spelled);
    const bool k_Scalar =
        resolved.m_Form == Type::Form::Named && !resolved.Character() && resolved.Bits() != 0 && resolved.Bits() <= 64;
    if ((k_Scalar && !k_NativeBool) || resolved.Pointer() || resolved.CFnPointer() || resolved.NullNiche() ||
        (result && resolved.m_Form == Type::Form::Named && resolved.m_Name == "void"))
    {
        return SemaBailKind::None;
    }
    if (IsCDistinctValue(program, resolved))
    {
        return SemaBailKind::None; // R6a.7 slice 3 / R6a.9b: a c enum / distinct crosses as its
                                   // integer
    }
    const auto k_Rule = ResolveCAggregateRule(*program.m_Target, abi);
    const std::string k_TargetName = program.m_Target->m_Name;
    if (const auto* record = CRecord(program, resolved))
    {
        Lowering::IrTypes types;
        std::set<std::string> open;
        const auto k_Laid = CheckedIrShape(types, program, resolved, open);
        if (k_Laid && types.AllocSize(*k_Laid) == 0)
        {
            return FailNonThrowing(*unit.m_Source, "E0609",
                                   std::string(record->m_CUnion ? "c union" : "c struct") + " '" +
                                       DisplayName(resolved.m_Name.Str()) +
                                       "' has size zero and cannot pass by value in a C "
                                       "signature; pass a pointer",
                                   span);
        }
        const char* held = k_Rule == CAggregateRule::Aapcs64
                               ? nullptr
                               : CRecordHolds(program, resolved, k_Rule == CAggregateRule::SysV);
        if (held)
        {
            return FailNonThrowing(*unit.m_Source, "E0609",
                                   std::string(record->m_CUnion ? "c union" : "c struct") + " '" +
                                       DisplayName(resolved.m_Name.Str()) + "' holds " + held +
                                       " field and cannot pass by value in a C signature on "
                                       "target " +
                                       k_TargetName + " yet; pass a pointer",
                                   span);
        }
        if (k_Rule != CAggregateRule::Unsupported)
        {
            return SemaBailKind::None;
        }
        return FailNonThrowing(*unit.m_Source, "E0609",
                               std::string(record->m_CUnion ? "c union" : "c struct") + " '" +
                                   DisplayName(resolved.m_Name.Str()) +
                                   "' cannot pass by value in a C signature on target " + k_TargetName +
                                   " yet (only x86_64 and aarch64 so far); pass a pointer",
                               span);
    }
    if (resolved.m_Form == Type::Form::Named && resolved.Integer() && resolved.Bits() == 128)
    {
        return SemaBailKind::None; // Win64 result: XMM0 `<2 x i64>`; elsewhere the plain scalar
                                   // (c_abi.cpp)
    }
    if (resolved.IsTupleType())
    {
        return FailNonThrowing(
            *unit.m_Source, "E0609",
            "tuple type '" + DisplayType(resolved) + "' cannot be exposed in a C signature; use a `c struct`", span);
    }
    const std::string k_Why =
        k_NativeBool                              ? "; use `c_bool`"
        : resolved.m_Form == Type::Form::Optional ? "; only a nullable raw or C fn pointer (`T*?`) crosses the C "
                                                    "boundary"
        : resolved.m_Form == Type::Form::Result   ? "; wrap it: status result plus an out pointer"
                                                  : "; use C scalars (`c_int`, ..), fixed-width numbers or raw "
                                                    "pointers";
    return FailNonThrowing(*unit.m_Source, "E0609",
                           std::string("native type '") + DisplayName(resolved.m_Name.Str()) +
                               "' cannot be exposed in a C signature" + k_Why,
                           span);
}
auto CheckCSignature(Program& program, Unit& unit, const Function& f, const std::vector<Type>& written) -> SemaBailKind
{
    const bool k_DeferParametric = f.m_CAbi == Function::CAbi::Export && !f.m_Generics.empty();
    for (size_t i = 0; i < f.m_Parameters.size(); ++i)
    {
        if (k_DeferParametric && TypeMentionsParameter(f.m_Parameters[i].m_Type))
        {
            continue;
        }
        if (const auto k_Bail = CheckCSignatureType(program, unit, f.m_Abi, f.m_Parameters[i].m_Type, written[i],
                                                    f.m_Parameters[i].m_Span, false);
            k_Bail != SemaBailKind::None)
        {
            return k_Bail;
        }
    }
    if (!k_DeferParametric || !TypeMentionsParameter(f.m_Result))
    {
        if (const auto k_Bail = CheckCSignatureType(program, unit, f.m_Abi, f.m_Result, written.back(), f.m_Span, true);
            k_Bail != SemaBailKind::None)
        {
            return k_Bail;
        }
    }
    if (!k_DeferParametric)
    {
        return CheckCallingConventionNonThrowing(program, *unit.m_Source, f.m_Abi, f.m_Span);
    }
    return SemaBailKind::None;
}

} // namespace Agni
