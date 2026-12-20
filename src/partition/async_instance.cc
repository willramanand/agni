#include <memory>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "ir/data_layout.h"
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
#include "partition/instantiator.h"
#include "partition/partition.h"
#include "sema/associated_types.h"
#include "sema/instance_types.h"
#include "sema/receiver_view.h"
#include "sema/reflection.h"
#include "sema/substitution.h"
#include "sema/types/FrameLayout.hpp"
#include "source/Span.hpp"
#include "transform/AsyncTransform.hpp"

namespace Agni {

std::unique_ptr<Function> Instantiator::MakeAsyncInstance(
    Function& f, const Structure& op_template, const Function& poll,
    const std::vector<Type>& args) {
  auto& mutable_program = MutableProgram();
  mutable_program.partition_mutated_async = true;
  const Type op_type =
      operation_instance_type(mutable_program, op_template, args);
  auto& op = *mutable_program.structures->at(op_type.name);
  auto made = std::make_unique<Function>();
  auto& p = *made;
  p.name = poll.name;
  p.link_name = instance_link_name(poll.link_name, args);
  p.span = poll.span;
  p.public_symbol = poll.public_symbol;
  p.receiver = poll.receiver;
  p.method_type = op.type;
  p.instance = true;
  p.parameters = poll.parameters;
  p.parameters[0].type = Type::compose(Type::MutableReference, op.type);
  p.result = Substitute(poll.result);
  p.async_body = &f;
  f.async_function = true;
  f.async_op = &op;
  f.async_poll = &p;
  op.async_fn = &f;
  async_transform_instance(mutable_program,
                           *program_.units[current_unit_]->source, f,
                           WorkCounters());
  frames_.push_back(&op);
  return made;
}

void Instantiator::FinishFrameLayouts() {
  if (frames_.empty()) {
    return;
  }
  auto& mutable_program = MutableProgram();
  mutable_program.partition_mutated_async = true;
  RemeasureAsyncFrames(mutable_program, frames_);
  for (const auto& [name, storage] : structural_storage_) {
    CheckStorage(storage.type, storage.unit, storage.span);
  }
}

}  // namespace Agni
