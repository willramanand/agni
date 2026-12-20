#include <memory>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "ir/DataLayout.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Display.hpp"
#include "model/Function.hpp"
#include "model/GenericParam.hpp"
#include "model/LinkName.hpp"
#include "model/Program.hpp"
#include "model/StorageLayout.hpp"
#include "model/Type.hpp"
#include "model/TypeEncoding.hpp"
#include "model/Unit.hpp"
#include "model/WideConstant.hpp"
#include "partition/Instantiator.hpp"
#include "partition/Partition.hpp"
#include "sema/AssociatedTypes.hpp"
#include "sema/InstanceTypes.hpp"
#include "sema/ReceiverView.hpp"
#include "sema/Reflection.hpp"
#include "sema/Substitution.hpp"
#include "sema/types/FrameLayout.hpp"
#include "source/Span.hpp"
#include "transform/AsyncTransform.hpp"

namespace Agni {

std::unique_ptr<Function> Instantiator::MakeAsyncInstance(
    Function& f, const Structure& op_template, const Function& poll,
    const std::vector<Type>& args) {
  auto& mutable_program = MutableProgram();
  mutable_program.m_PartitionMutatedAsync = true;
  const Type op_type =
      OperationInstanceType(mutable_program, op_template, args);
  auto& op = *mutable_program.m_Structures->at(op_type.m_Name);
  auto made = std::make_unique<Function>();
  auto& p = *made;
  p.m_Name = poll.m_Name;
  p.m_LinkName = InstanceLinkName(poll.m_LinkName, args);
  p.m_Span = poll.m_Span;
  p.m_PublicSymbol = poll.m_PublicSymbol;
  p.m_Receiver = poll.m_Receiver;
  p.m_MethodType = op.m_Type;
  p.m_Instance = true;
  p.m_Parameters = poll.m_Parameters;
  p.m_Parameters[0].m_Type = Type::Compose(Type::Form::MutableReference, op.m_Type);
  p.m_Result = Substitute(poll.m_Result);
  p.m_AsyncBody = &f;
  f.m_AsyncFunction = true;
  f.m_AsyncOp = &op;
  f.m_AsyncPoll = &p;
  op.m_AsyncFn = &f;
  AsyncTransformInstance(mutable_program,
                           *program_.m_Units[current_unit_]->m_Source, f,
                           WorkCounters());
  frames_.push_back(&op);
  return made;
}

void Instantiator::FinishFrameLayouts() {
  if (frames_.empty()) {
    return;
  }
  auto& mutable_program = MutableProgram();
  mutable_program.m_PartitionMutatedAsync = true;
  RemeasureAsyncFrames(mutable_program, frames_);
  for (const auto& [name, storage] : structural_storage_) {
    CheckStorage(storage.type, storage.unit, storage.span);
  }
}

}  // namespace Agni
