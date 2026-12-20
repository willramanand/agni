#include "sema/passes/body_signatures.h"

#include "diagnostic_rules.hpp"
#include "diagnostics/stop.h"
#include "model/function.h"
#include "model/program.h"
#include "model/type.h"
#include "model/unit.h"
#include "sema/generics/type_parameters.h"
#include "sema/passes/declaration_recovery.h"
#include "sema/types/array_storage.h"
#include "sema/types/result_positions.h"

namespace crux {

void CheckBodySignatures(Program& program, Unit& unit,
                         DeclarationRecovery& recovery) {
  for (auto& structure : unit.module.structures) {
    if (!structure.generics.empty()) {
      recovery.Check(*unit.source, structure, [&] {
        struct TypeParamGuard {
          Program& program;
          const std::vector<GenericParam>* outer;
          ~TypeParamGuard() { program.type_parameters = outer; }
        } guard{program, program.type_parameters};
        program.type_parameters = &structure.generics;
        for (const auto& field : structure.fields) {
          RejectLinearArrays(program, *unit.source, field.type, field.span);
        }
      });
      continue;
    }
    recovery.Check(*unit.source, structure, [&] {
      const UninitLinearArrayScope uninit_scope(
          structure.type.traits && structure.type.traits->never_drops);
      for (const auto& field : structure.fields) {
        ValidateArrayStorage(program, *unit.source, field.type, field.span);
      }
      ValidateArrayStorage(program, *unit.source, structure.type,
                           structure.span);
    });
  }
  for (auto& enumeration : unit.module.enumerations) {
    if (!enumeration.generics.empty()) {
      recovery.Check(*unit.source, enumeration, [&] {
        struct TypeParamGuard {
          Program& program;
          const std::vector<GenericParam>* outer;
          ~TypeParamGuard() { program.type_parameters = outer; }
        } guard{program, program.type_parameters};
        program.type_parameters = &enumeration.generics;
        for (const auto& variant : enumeration.variants) {
          for (const auto& field : variant.fields) {
            RejectLinearArrays(program, *unit.source, field.type, field.span);
          }
        }
      });
      continue;
    }
    recovery.Check(*unit.source, enumeration, [&] {
      for (const auto& variant : enumeration.variants) {
        for (const auto& field : variant.fields) {
          ValidateArrayStorage(program, *unit.source, field.type, field.span);
        }
      }
      ValidateArrayStorage(program, *unit.source, enumeration.type,
                           enumeration.span);
    });
  }
  for (auto& function : unit.module.functions) {
    recovery.Check(*unit.source, function, [&] {
      const TypeParameters scope(program, function);
      ValidateArrayStorage(program, *unit.source, function.result,
                           function.span);
      for (const auto& parameter : function.parameters) {
        ValidateArrayStorage(program, *unit.source, parameter.type,
                             parameter.span);
      }
    });
  }
  for (auto& fp : unit.module.synthesized_methods) {
    if (!fp->default_body_template) {
      continue;
    }
    recovery.Check(*unit.source, *fp, [&] {
      const TypeParameters scope(program, *fp);
      ValidateArrayStorage(program, *unit.source, fp->result, fp->span);
      for (const auto& parameter : fp->parameters) {
        ValidateArrayStorage(program, *unit.source, parameter.type,
                             parameter.span);
      }
    });
  }
  const auto check_result = [&](const Function& f) -> SemaBailKind {
    if (f.result.form == Type::SharedReference &&
        f.result.element->form == Type::Named &&
        f.result.element->ref_struct() &&
        f.result.element->contains_mutable_borrow()) {
      auto d = diagnostic_rules::error(
          *unit.source, diagnostic_rules::mutable_carrier, f.span,
          "a returned shared reference to a ref struct or ref "
          "enum cannot carry mutable borrows yet",
          "declare-result",
          "The checker cannot preserve exclusive access through a shared "
          "result. Return a shared view of just the data the caller needs.");
      const Span sig = diagnostic_rules::signature(f);
      if (sig.start < sig.end && sig.end <= unit.source->text.size()) {
        d.facts->origin.push_back(
            {"contract", unit.source->locate(sig),
             "the referenced result type contains a mutable borrow"});
      }
      return RecordStop(*unit.source, std::move(d));
    }
    ChargeNominalResults(program, *unit.source, f.result, f.span);
    return SemaBailKind::kNone;
  };
  for (auto& function : unit.module.functions) {
    recovery.Check(*unit.source, function, [&]() -> SemaBailKind {
      if (const auto bail = check_result(function);
          bail != SemaBailKind::kNone) {
        return bail;
      }
      for (const auto& parameter : function.parameters) {
        ChargeNominalResults(program, *unit.source, parameter.type,
                             parameter.span);
      }
      return SemaBailKind::kNone;
    });
  }
  for (auto& fp : unit.module.synthesized_methods) {
    if (!fp->default_body_template) {
      continue;
    }
    recovery.Check(*unit.source, *fp, [&]() -> SemaBailKind {
      if (const auto bail = check_result(*fp); bail != SemaBailKind::kNone) {
        return bail;
      }
      for (const auto& parameter : fp->parameters) {
        ChargeNominalResults(program, *unit.source, parameter.type,
                             parameter.span);
      }
      return SemaBailKind::kNone;
    });
  }
  recovery.Propagate(program);
#if defined(__cpp_exceptions)
  // Wave R6e: remove once BodyScheduling.cpp checks recovery.stopped()
  if (recovery.stopped()) {
    recovery.clear_stopped();
    throw Stop{};
  }
#endif
}

}  // namespace crux
