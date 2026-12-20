#include "sema/body/Materialize.hpp"

#include <cstddef>

#include "diagnostics/Recovery.hpp"
#include "model/Declarations.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "sema/body/InstanceRequest.hpp"
#include "sema/types/Construction.hpp"

namespace Agni {

InstanceMaterializer::InstanceMaterializer(Program& program)
    : program_(program),
      diagnostic_marks_(program.m_Units.size(), 0),
      warning_marks_(program.m_Units.size(), 0) {}

bool InstanceMaterializer::Try(Unit& unit,
                               const DeferredInstanceRequest& request) {
  for (size_t k = 0; k < program_.m_Units.size(); ++k) {
    const auto* src = program_.m_Units[k] ? program_.m_Units[k]->m_Source : nullptr;
    diagnostic_marks_[k] = src ? src->m_Diagnostics.size() : 0;
    warning_marks_[k] = src ? src->m_Warnings.size() : 0;
  }
  const size_t retained_name_bytes = program_.m_InstanceNameBytes;
  const size_t s_inst0 = program_.m_StructureInstances.size();
  const size_t e_inst0 = program_.m_EnumerationInstances.size();
  const size_t tup0 = program_.m_TupleStructures.size();
  const size_t rshape0 = program_.m_ResultShapes.size();
  const size_t unsettled0 = program_.m_UnsettledInstances.size();
  const size_t ibc0 = program_.m_InstanceBoundChecks.size();
  const size_t abc0 = program_.m_AliasBoundChecks.size();
  const ThreadBailKind saved_bail = CurrentThreadBail();
  ClearThreadBail();
  bool mat_failed = false;
  switch (request.kind) {
    case DeferredInstanceRequest::Kind::kTuple:
      (void)MakeTuple(program_, &unit, request.args, request.use_span);
      break;
    case DeferredInstanceRequest::Kind::kResultShape:
      if (request.args.size() == 2) {
        (void)ResolveResultShape(
            program_, unit, Type::Result(request.args[0], request.args[1]),
            request.use_span);
      }
      break;
    case DeferredInstanceRequest::Kind::kStructureInstance: {
      auto it = program_.m_Structures->find(request.template_name);
      if (it != program_.m_Structures->end()) {
        (void)InstantiateType(program_, it->second, nullptr, request.args,
                              &unit, request.use_span);
      }
      break;
    }
    case DeferredInstanceRequest::Kind::kEnumerationInstance: {
      auto it = program_.m_Enumerations->find(request.template_name);
      if (it != program_.m_Enumerations->end()) {
        (void)InstantiateType(program_, nullptr, it->second, request.args,
                              &unit, request.use_span);
      }
      break;
    }
  }
  if (HasThreadBail()) {
    mat_failed = true;
  }
  if (CurrentThreadBail() != ThreadBailKind::Cancelled) {
    SetThreadBail(saved_bail);
  }
  bool emitted = false;
  for (size_t k = 0; k < program_.m_Units.size(); ++k) {
    const auto* src = program_.m_Units[k] ? program_.m_Units[k]->m_Source : nullptr;
    if (src && (src->m_Diagnostics.size() > diagnostic_marks_[k] ||
                src->m_Warnings.size() > warning_marks_[k])) {
      emitted = true;
      break;
    }
  }
  if (mat_failed || emitted) {
    for (size_t k = 0; k < program_.m_Units.size(); ++k) {
      if (auto* src = program_.m_Units[k] ? program_.m_Units[k]->m_Source : nullptr) {
        src->m_Diagnostics.resize(diagnostic_marks_[k]);
        src->m_Warnings.resize(warning_marks_[k]);
      }
    }
    if (program_.m_Structures) {
      for (size_t i = s_inst0; i < program_.m_StructureInstances.size(); ++i) {
        program_.m_Structures->erase(
            program_.m_StructureInstances[i]->m_Type.m_Name.Str());
      }
      for (size_t i = tup0; i < program_.m_TupleStructures.size(); ++i) {
        program_.m_Structures->erase(
            program_.m_TupleStructures[i]->m_Type.m_Name.Str());
      }
    }
    if (program_.m_Enumerations) {
      for (size_t i = e_inst0; i < program_.m_EnumerationInstances.size(); ++i) {
        program_.m_Enumerations->erase(
            program_.m_EnumerationInstances[i]->m_Type.m_Name.Str());
      }
      for (size_t i = rshape0; i < program_.m_ResultShapes.size(); ++i) {
        program_.m_Enumerations->erase(
            program_.m_ResultShapes[i]->m_Type.m_Name.Str());
      }
    }
    // Discarded instances have no retained name. Serial checking will
    // charge any names it creates, just as it does without worker waves.
    program_.m_InstanceNameBytes = retained_name_bytes;
    program_.m_StructureInstances.resize(s_inst0);
    program_.m_EnumerationInstances.resize(e_inst0);
    program_.m_TupleStructures.resize(tup0);
    program_.m_ResultShapes.resize(rshape0);
    program_.m_UnsettledInstances.resize(unsettled0);
    program_.m_InstanceBoundChecks.resize(ibc0);
    program_.m_AliasBoundChecks.resize(abc0);
    return false;
  }
  return true;
}

}  // namespace Agni
