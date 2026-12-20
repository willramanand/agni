#include "sema/passes/c_signatures.h"

#include <cstddef>
#include <set>
#include <string>
#include <vector>

#include "ir/builder.h"
#include "ir/checked_shape.h"
#include "model/declarations.h"
#include "model/display.h"
#include "model/function.h"
#include "model/program.h"
#include "model/type.h"
#include "model/unit.h"
#include "sema/generics/parameters.h"
#include "sema/types/aliases.h"
#include "sema/types/c_representation.h"
#include "source/package_spelling.h"
#include "source/source_file.h"
#include "source/span.h"
#include "target.hpp"

namespace crux {

// H6.1 (spec 15): an `extern <abi>` signature names a convention the target has
// (E0608). H6.1b: vectorcall records and `i128` pass by value (HFA / HVA rule,
// lowering/c_abi.cpp).
void CheckCallingConvention(const Program& program, Source& source, Agni::Abi abi,
                            Span span) {
  if (!program.target || abi == Agni::Abi::C) {
    return;
  }
  if (const char* why = abi_unsupported(*program.target, abi)) {
    source.fail("E0608",
                std::string("calling convention '") + Agni::AbiName(abi) +
                    "' is not available on target " + program.target->name +
                    ": " + why,
                span);
  }
}

bool CStorageFits(Program& program, Unit& unit, const Type& resolved,
                  const Type& written) {
  if (resolved.form == Type::Array) {
    // An alias of an array (`type BA = bool[2];`) is expanded first, in its own
    // unit, so the element is the one the alias writes.
    const auto [expanded, scope] = ExpandWrittenAlias(program, unit, written);
    return resolved.length != Type::unsized && resolved.element &&
           CStorageFits(program, *scope, *resolved.element,
                        expanded->form == Type::Array && expanded->element
                            ? *expanded->element
                            : *expanded);
  }
  const bool native_bool = SpellsNativeBool(program, unit, written);
  const bool scalar = resolved.form == Type::Named && !resolved.character() &&
                      resolved.bits() != 0 && resolved.bits() <= 128;
  if ((scalar && !native_bool) || resolved.pointer() ||
      resolved.c_fn_pointer() || resolved.null_niche() ||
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
void CheckCSignatureType(Program& program, Unit& unit, Agni::Abi abi,
                         const Type& resolved, const Type& spelled, Span span,
                         bool result) {
  const bool native_bool = SpellsNativeBool(program, unit, spelled);
  const bool scalar = resolved.form == Type::Named && !resolved.character() &&
                      resolved.bits() != 0 && resolved.bits() <= 64;
  if ((scalar && !native_bool) || resolved.pointer() ||
      resolved.c_fn_pointer() || resolved.null_niche() ||
      (result && resolved.form == Type::Named && resolved.name == "void")) {
    return;
  }
  if (IsCDistinctValue(program, resolved)) {
    return;  // R6a.7 slice 3 / R6a.9b: a c enum / distinct crosses as its
             // integer
  }
  const auto rule = c_aggregate_rule(*program.target, abi);
  const std::string target_name = program.target->name;
  if (const auto* record = CRecord(program, resolved)) {
    lowering::IrTypes types;
    std::set<std::string> open;
    const auto laid = CheckedIrShape(types, program, resolved, open);
    if (laid && types.alloc_size(*laid) == 0) {
      unit.source->fail("E0609",
                        std::string(record->c_union ? "c union" : "c struct") +
                            " '" + display_name(resolved.name.str()) +
                            "' has size zero and cannot pass by value in a C "
                            "signature; pass a pointer",
                        span);
      return;
    }
    const char* held =
        rule == CAggregateRule::Aapcs64
            ? nullptr
            : CRecordHolds(program, resolved, rule == CAggregateRule::SysV);
    if (held) {
      unit.source->fail(
          "E0609",
          std::string(record->c_union ? "c union" : "c struct") + " '" +
              display_name(resolved.name.str()) + "' holds " + held +
              " field and cannot pass by value in a C signature on "
              "target " +
              target_name + " yet; pass a pointer",
          span);
      return;
    }
    if (rule != CAggregateRule::Unsupported) {
      return;
    }
    unit.source->fail(
        "E0609",
        std::string(record->c_union ? "c union" : "c struct") + " '" +
            display_name(resolved.name.str()) +
            "' cannot pass by value in a C signature on target " + target_name +
            " yet (only x86_64 and aarch64 so far); pass a pointer",
        span);
    return;
  }
  if (resolved.form == Type::Named && resolved.integer() &&
      resolved.bits() == 128) {
    return;  // Win64 result: XMM0 `<2 x i64>`; elsewhere the plain scalar
             // (c_abi.cpp)
  }
  if (resolved.is_tuple_type()) {
    unit.source->fail(
        "E0609",
        "tuple type '" + display_type(resolved) +
            "' cannot be exposed in a C signature; use a `c struct`",
        span);
    return;
  }
  std::string why =
      native_bool ? "; use `c_bool`"
      : resolved.form == Type::Optional
          ? "; only a nullable raw or C fn pointer (`T*?`) crosses the C "
            "boundary"
      : resolved.form == Type::Result
          ? "; wrap it: status result plus an out pointer"
          : "; use C scalars (`c_int`, ..), fixed-width numbers or raw "
            "pointers";
  unit.source->fail("E0609",
                    std::string("native type '") +
                        display_name(resolved.name.str()) +
                        "' cannot be exposed in a C signature" + why,
                    span);
}
void CheckCSignature(Program& program, Unit& unit, const Function& f,
                     const std::vector<Type>& written) {
  const bool defer_parametric =
      f.c_abi == Function::CAbi::Export && !f.generics.empty();
  for (size_t i = 0; i < f.parameters.size(); ++i) {
    if (defer_parametric && TypeMentionsParameter(f.parameters[i].type)) {
      continue;
    }
    CheckCSignatureType(program, unit, f.abi, f.parameters[i].type, written[i],
                        f.parameters[i].span, false);
  }
  if (!defer_parametric || !TypeMentionsParameter(f.result)) {
    CheckCSignatureType(program, unit, f.abi, f.result, written.back(), f.span,
                        true);
  }
  if (!defer_parametric) {
    CheckCallingConvention(program, *unit.source, f.abi, f.span);
  }
}

}  // namespace crux
