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

namespace Agni
{

auto Instantiator::MakeAsyncInstance(Function& f, const Structure& opTemplate, const Function& poll,
                                     const std::vector<Type>& args) -> std::unique_ptr<Function>
{
    auto& mutableProgram = MutableProgram();
    mutableProgram.m_PartitionMutatedAsync = true;
    const Type k_OpType = OperationInstanceType(mutableProgram, opTemplate, args);
    auto& op = *mutableProgram.m_Structures->at(k_OpType.m_Name);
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
    m_Result.m_BoundAsyncOps.Record(&op, nullptr,
                                    [](Structure* target, const Function*) noexcept
                                    {
                                        target->m_AsyncFn = nullptr;
                                        target->m_AsyncSlots.clear();
                                        target->m_AsyncStates = 0;
                                        target->m_Fields.clear();
                                    });
    AsyncTransformInstance(mutableProgram, *m_Program.m_Units[m_CurrentUnit]->m_Source, f, WorkCounters());
    m_Frames.push_back(&op);
    return made;
}

void Instantiator::FinishFrameLayouts()
{
    if (m_Frames.empty())
    {
        return;
    }
    auto& mutableProgram = MutableProgram();
    mutableProgram.m_PartitionMutatedAsync = true;
    RemeasureAsyncFrames(mutableProgram, m_Frames);
    for (const auto& [k_Name, k_Storage] : m_StructuralStorage)
    {
        CheckStorage(k_Storage.m_Type, k_Storage.m_Unit, k_Storage.m_Span);
    }
}

} // namespace Agni
