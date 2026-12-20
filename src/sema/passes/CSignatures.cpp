#include "sema/passes/CSignatures.hpp"

#include <cstddef>
#include <set>
#include <string>
#include <vector>

#include "ir/builder.h"
#include "ir/checked_shape.h"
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
#include "target.hpp"

namespace Agni {

// H6.1 (spec 15): an `extern <abi>` signature names a convention the target has
// (E0608). H6.1b: vectorcall records and `i128` pass by value (HFA / HVA rule,
// lowering/c_abi.cpp).
SemaBailKind CheckCallingConventionNonThrowing(const Program& program,
                                               Source& source, Agni::Abi abi,
                                               Span span) {
  if (!program.m_Target || abi == Agni::Abi::C) {
    return SemaBailKind::None;
  }
  if (const char* why = abi_unsupported(*program.m_Target, abi)) {
    return FailNonThrowing(
        source, "E0608",
        std::string("calling convention '") + Agni::AbiName(abi) +
            "' is not available on target " + program.m_Target->name + ": " + why,
        span);
  }
  return SemaBailKind::None;
}
void CheckCallingConvention(const Program& program, Source& source, Agni::Abi abi,
                            Span span) {
  (void)CheckCallingConventionNonThrowing(program, source, abi, span);
}

bool CStorageFits(Program& program, Unit& unit, const Type& resolved,
                  const Type& written) {
  if (resolved.m_Form == Type::Form::Array) {
    // An alias of an array (`type BA = bool[2];`) is expanded first, in its own
    // unit, so the element is the one the alias writes.
    const auto [expanded, scope] = ExpandWrittenAlias(program, unit, written);
    return resolved.m_Length != Type::k_Unsized && resolved.m_Element &&
           CStorageFits(program, *scope, *resolved.m_Element,
                        expanded->m_Form == Type::Form::Array && expanded->m_Element
                            ? *expanded->m_Element
                            : *expanded);
  }
  const bool native_bool = SpellsNativeBool(program, unit, written);
  const bool scalar = resolved.m_Form == Type::Form::Named && !resolved.Character() &&
                      resolved.Bits() != 0 && resolved.Bits() <= 128;
  if ((scalar && !native_bool) || resolved.Pointer() ||
      resolved.CFnPointer() || resolved.NullNiche() ||
      IsCDistinctValue(program, resolved)) {
    return true;
  }
  if (CRecord(program, resolved)) {
    lowering::IrTypes types;
    std::set<std::string> open;
    const auto laid = CheckedIrShape(types, program, resolved, open);
    return !laid || types.alloc_size(*laid) != 0;
  }
  return false;
}
// Spec 14 allowed ABI elements (R6a.1 subset): fixed-width integers / floats,
// target C scalars, `c_bool`, raw pointers; a void (or `never`) result.
// `written` = the parsed parameter types then the result, before resolution: a
// written native `bool` is refused.
SemaBailKind CheckCSignatureType(Program& program, Unit& unit, Agni::Abi abi,
                                 const Type& resolved, const Type& spelled,
                                 Span span, bool result) {
  const bool native_bool = SpellsNativeBool(program, unit, spelled);
  const bool scalar = resolved.m_Form == Type::Form::Named && !resolved.Character() &&
                      resolved.Bits() != 0 && resolved.Bits() <= 64;
  if ((scalar && !native_bool) || resolved.Pointer() ||
      resolved.CFnPointer() || resolved.NullNiche() ||
      (result && resolved.m_Form == Type::Form::Named && resolved.m_Name == "void")) {
    return SemaBailKind::None;
  }
  if (IsCDistinctValue(program, resolved)) {
    return SemaBailKind::None;  // R6a.7 slice 3 / R6a.9b: a c enum / distinct crosses as its
                                 // integer
  }
  const auto rule = c_aggregate_rule(*program.m_Target, abi);
  const std::string target_name = program.m_Target->name;
  if (const auto* record = CRecord(program, resolved)) {
    lowering::IrTypes types;
    std::set<std::string> open;
    const auto laid = CheckedIrShape(types, program, resolved, open);
    if (laid && types.alloc_size(*laid) == 0) {
      return FailNonThrowing(
          *unit.m_Source, "E0609",
          std::string(record->m_CUnion ? "c union" : "c struct") + " '" +
              DisplayName(resolved.m_Name.Str()) +
              "' has size zero and cannot pass by value in a C "
              "signature; pass a pointer",
          span);
    }
    const char* held =
        rule == CAggregateRule::Aapcs64
            ? nullptr
            : CRecordHolds(program, resolved, rule == CAggregateRule::SysV);
    if (held) {
      return FailNonThrowing(
          *unit.m_Source, "E0609",
          std::string(record->m_CUnion ? "c union" : "c struct") + " '" +
              DisplayName(resolved.m_Name.Str()) + "' holds " + held +
              " field and cannot pass by value in a C signature on "
              "target " +
              target_name + " yet; pass a pointer",
          span);
    }
    if (rule != CAggregateRule::Unsupported) {
      return SemaBailKind::None;
    }
    return FailNonThrowing(
        *unit.m_Source, "E0609",
        std::string(record->m_CUnion ? "c union" : "c struct") + " '" +
            DisplayName(resolved.m_Name.Str()) +
            "' cannot pass by value in a C signature on target " + target_name +
            " yet (only x86_64 and aarch64 so far); pass a pointer",
        span);
  }
  if (resolved.m_Form == Type::Form::Named && resolved.Integer() &&
      resolved.Bits() == 128) {
    return SemaBailKind::None;  // Win64 result: XMM0 `<2 x i64>`; elsewhere the plain scalar
                                 // (c_abi.cpp)
  }
  if (resolved.IsTupleType()) {
    return FailNonThrowing(
        *unit.m_Source, "E0609",
        "tuple type '" + DisplayType(resolved) +
            "' cannot be exposed in a C signature; use a `c struct`",
        span);
  }
  std::string why =
      native_bool ? "; use `c_bool`"
      : resolved.m_Form == Type::Form::Optional
          ? "; only a nullable raw or C fn pointer (`T*?`) crosses the C "
            "boundary"
      : resolved.m_Form == Type::Form::Result
          ? "; wrap it: status result plus an out pointer"
          : "; use C scalars (`c_int`, ..), fixed-width numbers or raw "
            "pointers";
  return FailNonThrowing(*unit.m_Source, "E0609",
                         std::string("native type '") +
                             DisplayName(resolved.m_Name.Str()) +
                             "' cannot be exposed in a C signature" + why,
                         span);
}
SemaBailKind CheckCSignature(Program& program, Unit& unit, const Function& f,
                             const std::vector<Type>& written) {
  const bool defer_parametric =
      f.m_CAbi == Function::CAbi::Export && !f.m_Generics.empty();
  for (size_t i = 0; i < f.m_Parameters.size(); ++i) {
    if (defer_parametric && TypeMentionsParameter(f.m_Parameters[i].m_Type)) {
      continue;
    }
    if (const auto bail =
            CheckCSignatureType(program, unit, f.m_Abi, f.m_Parameters[i].m_Type,
                                written[i], f.m_Parameters[i].m_Span, false);
        bail != SemaBailKind::None) {
      return bail;
    }
  }
  if (!defer_parametric || !TypeMentionsParameter(f.m_Result)) {
    if (const auto bail = CheckCSignatureType(
            program, unit, f.m_Abi, f.m_Result, written.back(), f.m_Span, true);
        bail != SemaBailKind::None) {
      return bail;
    }
  }
  if (!defer_parametric) {
    return CheckCallingConventionNonThrowing(program, *unit.m_Source, f.m_Abi,
                                             f.m_Span);
  }
  return SemaBailKind::None;
}

}  // namespace Agni
