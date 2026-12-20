#include "sema/body/materialize.h"

#include <cstddef>

#include "diagnostics/recovery.h"
#include "diagnostics/stop.h"
#include "model/declarations.h"
#include "model/program.h"
#include "model/type.h"
#include "model/unit.h"
#include "sema/body/instance_request.h"
#include "sema/types/construction.h"

namespace crux {

InstanceMaterializer::InstanceMaterializer(Program& program)
    : program_(program),
      diagnostic_marks_(program.units.size(), 0),
      warning_marks_(program.units.size(), 0) {}

bool InstanceMaterializer::Try(Unit& unit,
                               const DeferredInstanceRequest& request) {
  for (size_t k = 0; k < program_.units.size(); ++k) {
    const auto* src = program_.units[k] ? program_.units[k]->source : nullptr;
    diagnostic_marks_[k] = src ? src->diagnostics.size() : 0;
    warning_marks_[k] = src ? src->warnings.size() : 0;
  }
  const size_t retained_name_bytes = program_.instance_name_bytes;
  const size_t s_inst0 = program_.structure_instances.size();
  const size_t e_inst0 = program_.enumeration_instances.size();
  const size_t tup0 = program_.tuple_structures.size();
  const size_t rshape0 = program_.result_shapes.size();
  const size_t unsettled0 = program_.unsettled_instances.size();
  const size_t ibc0 = program_.instance_bound_checks.size();
  const size_t abc0 = program_.alias_bound_checks.size();
  const ThreadBailKind saved_bail = CurrentThreadBail();
  ClearThreadBail();
  bool mat_failed = false;
  try {
    switch (request.kind) {
      case DeferredInstanceRequest::Kind::kTuple:
        (void)MakeTuple(program_, &unit, request.args, request.use_span);
        break;
      case DeferredInstanceRequest::Kind::kResultShape:
        if (request.args.size() == 2) {
          (void)ResolveResultShape(
              program_, unit, Type::result(request.args[0], request.args[1]),
              request.use_span);
        }
        break;
      case DeferredInstanceRequest::Kind::kStructureInstance: {
        auto it = program_.structures->find(request.template_name);
        if (it != program_.structures->end()) {
          (void)InstantiateType(program_, it->second, nullptr, request.args,
                                &unit, request.use_span);
        }
        break;
      }
      case DeferredInstanceRequest::Kind::kEnumerationInstance: {
        auto it = program_.enumerations->find(request.template_name);
        if (it != program_.enumerations->end()) {
          (void)InstantiateType(program_, nullptr, it->second, request.args,
                                &unit, request.use_span);
        }
        break;
      }
    }
  } catch (const Stop&) {
    mat_failed = true;
  } catch (const Poisoned&) {
    mat_failed = true;
  }
  if (HasThreadBail()) {
    mat_failed = true;
  }
  SetThreadBail(saved_bail);
  bool emitted = false;
  for (size_t k = 0; k < program_.units.size(); ++k) {
    const auto* src = program_.units[k] ? program_.units[k]->source : nullptr;
    if (src && (src->diagnostics.size() > diagnostic_marks_[k] ||
                src->warnings.size() > warning_marks_[k])) {
      emitted = true;
      break;
    }
  }
  if (mat_failed || emitted) {
    for (size_t k = 0; k < program_.units.size(); ++k) {
      if (auto* src = program_.units[k] ? program_.units[k]->source : nullptr) {
        src->diagnostics.resize(diagnostic_marks_[k]);
        src->warnings.resize(warning_marks_[k]);
      }
    }
    if (program_.structures) {
      for (size_t i = s_inst0; i < program_.structure_instances.size(); ++i) {
        program_.structures->erase(
            program_.structure_instances[i]->type.name.str());
      }
      for (size_t i = tup0; i < program_.tuple_structures.size(); ++i) {
        program_.structures->erase(
            program_.tuple_structures[i]->type.name.str());
      }
    }
    if (program_.enumerations) {
      for (size_t i = e_inst0; i < program_.enumeration_instances.size(); ++i) {
        program_.enumerations->erase(
            program_.enumeration_instances[i]->type.name.str());
      }
      for (size_t i = rshape0; i < program_.result_shapes.size(); ++i) {
        program_.enumerations->erase(
            program_.result_shapes[i]->type.name.str());
      }
    }
    // Discarded instances have no retained name. Serial checking will
    // charge any names it creates, just as it does without worker waves.
    program_.instance_name_bytes = retained_name_bytes;
    program_.structure_instances.resize(s_inst0);
    program_.enumeration_instances.resize(e_inst0);
    program_.tuple_structures.resize(tup0);
    program_.result_shapes.resize(rshape0);
    program_.unsettled_instances.resize(unsettled0);
    program_.instance_bound_checks.resize(ibc0);
    program_.alias_bound_checks.resize(abc0);
    return false;
  }
  return true;
}

}  // namespace crux
