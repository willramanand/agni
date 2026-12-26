#include <algorithm>
#include <cstddef>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "base/DepthLimits.hpp"
#include "base/OriginWork.hpp"
#include "ir/DataLayout.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Display.hpp"
#include "model/Function.hpp"
#include "model/GenericParam.hpp"
#include "model/LinkName.hpp"
#include "model/Program.hpp"
#include "model/StorageLayout.hpp"
#include "model/StorePlan.hpp"
#include "model/Type.hpp"
#include "model/TypeEncoding.hpp"
#include "model/Unit.hpp"
#include "model/WideConstant.hpp"
#include "partition/InstanceQueries.hpp"
#include "partition/Instantiator.hpp"
#include "partition/Partition.hpp"
#include "sema/AssociatedTypes.hpp"
#include "sema/InstanceTypes.hpp"
#include "sema/ReceiverView.hpp"
#include "sema/Reflection.hpp"
#include "sema/Substitution.hpp"
#include "source/Span.hpp"

namespace Agni
{

namespace
{
auto TypeDepth(const Type& t) -> size_t
{
    size_t depth = 1;
    if (t.m_Element)
    {
        depth = std::max(depth, 1 + TypeDepth(*t.m_Element));
    }
    if (t.m_Error)
    {
        depth = std::max(depth, 1 + TypeDepth(*t.m_Error));
    }
    if (t.m_Params)
    {
        for (const auto& p : *t.m_Params)
        {
            depth = std::max(depth, 1 + TypeDepth(p));
        }
    }
    return depth;
}
} // namespace
auto Instantiator::Create(const InstantiationRequest& request) -> size_t
{
    if (Bailed())
    {
        return 0;
    }
    const auto& call = *request.m_Call;
    if (call.m_Generic->m_Builtin)
    {
        // SA.6 slice 3: the checker binds a builtin by its direct call only; no
        // body to clone.
        Fail(request.m_SpanUnit, "E9000",
             "internal compiler error: instance of @runtime::builtin fn '" + call.m_Generic->m_Name +
                 "' requested; please report",
             request.m_Span);
        return 0;
    }
    const auto k_Link = InstanceLinkName(call.m_Generic->m_LinkName, call.m_Args);
    ++m_Result.m_SpecStats.m_Requests;
    // A request includes cache hits. Attribute it to the template, even when
    // called by another module. Async construction can create a second instance
    // for poll.
    auto* counts = m_Counters.m_User && m_Program.m_Units[m_UnitOf.at(call.m_Generic)]->m_ShippedStd
                       ? m_Counters.m_Standard
                       : m_Counters.m_User;
    if (counts)
    {
        ++counts->m_InstancesRequested;
    }
    if (const auto k_Found = m_ByName.find(k_Link); k_Found != m_ByName.end())
    {
        ++m_Result.m_SpecStats.m_SameRequestDedupHits;
        return k_Found->second;
    }
    if (const Function* body = call.m_Generic->m_AsyncBody; body && !body->m_Generics.empty())
    {
        // R9 s5: `await` on a generic async fn's operation instance names the
        // template's poll; the async fn's instance makes that poll beside itself.
        const auto k_Owner = std::make_shared<InstanceCall>();
        k_Owner->m_Generic = body;
        k_Owner->m_Args = call.m_Args;
        Create({k_Owner, request.m_Span, request.m_SpanUnit, request.m_Depth});
        if (Bailed())
        {
            return 0;
        }
        return m_ByName.at(k_Link);
    }
    // D117: bounded by the representation limits only; polymorphic recursion
    // (`f<&T>` from `f<T>`) grows the argument types until the type nesting limit
    // stops it: E0002.
    const size_t k_Limit = GetDepthLimits().m_Type;
    for (const auto& argument : call.m_Args)
    {
        if (m_Expanding.contains(call.m_Generic) || request.m_Depth > k_Limit || TypeDepth(argument) > k_Limit)
        {
            Fail(request.m_SpanUnit, "E0002",
                 "generic instantiation of '" + call.m_Generic->m_Name +
                     "' nests too deeply (polymorphic recursion?): type nesting "
                     "exceeds the "
                     "compiler's stack-derived limit of " +
                     std::to_string(k_Limit) + " levels",
                 request.m_Span);
            return 0;
        }
    }
    // c4 slice 2 (D465): arguments with cleanup need no instance-side facts:
    // lowering drops and moves by the substituted types (runtime live / moved
    // flags), and the generic body's borrow check already treated each unbounded
    // parameter as a move-only value.
    const size_t k_OwnerUnit = m_UnitOf.at(call.m_Generic);
    const size_t k_Index = m_Result.m_Instances.size();
    if (!m_MemoReplay)
    {
        m_ByName.emplace(k_Link, k_Index);
        m_Callees.emplace_back();
        m_CalleeUnits.emplace_back();
        m_Owners.push_back(k_OwnerUnit);
        m_Templates.push_back(call.m_Generic);
        m_ArgsOf.push_back(call.m_Args);
    }
    const auto k_RollbackSlot = [&]
    {
        if (!m_MemoReplay)
        {
            m_ByName.erase(k_Link);
            if (k_Index + 1 == m_Owners.size())
            {
                m_Callees.pop_back();
                m_CalleeUnits.pop_back();
                m_Owners.pop_back();
                m_Templates.pop_back();
                m_ArgsOf.pop_back();
            }
        }
    };
    m_Generic = call.m_Generic;
    m_Arguments = &call.m_Args;
    m_InstanceSubCache.clear();
    m_SubCacheGeneric = m_Generic;
    m_SubCacheArgs = m_Arguments;
    m_Current = k_Index;
    m_RequestSpan = request.m_Span;
    m_RequestUnit = request.m_SpanUnit;
    m_RootRequest = request.m_Root.value_or(std::pair{request.m_Span, request.m_SpanUnit});
    m_CurrentDepth = request.m_Depth;
    m_CurrentUnit = k_OwnerUnit;
    const auto& g = *call.m_Generic;
    auto f = std::make_unique<Function>();
    f->m_Name = g.m_Name;
    f->m_LinkName = k_Link;
    f->m_InlineHint = g.m_InlineHint;
    f->m_BorrowFrom = g.m_BorrowFrom;
    f->m_BorrowSource = g.m_BorrowSource;
    f->m_BorrowFromFields = g.m_BorrowFromFields;
    f->m_BorrowFromMore = g.m_BorrowFromMore;
    f->m_BorrowSourcesMore = g.m_BorrowSourcesMore;
    f->m_BorrowField = g.m_BorrowField;
    f->m_BorrowCarried = g.m_BorrowCarried;
    f->m_StoreInto = g.m_StoreInto;
    f->m_StoreResult = g.m_StoreResult;
    f->m_ReceiverViewWritten = g.m_ReceiverViewWritten;
    f->m_ReceiverViewSpan = g.m_ReceiverViewSpan;
    f->m_ReceiverViewEntries = g.m_ReceiverViewEntries;
    f->m_ExportedReceiverView = g.m_ExportedReceiverView;
    f->m_InferredReceiverView = g.m_InferredReceiverView;
    f->m_Span = g.m_Span;
    f->m_Receiver = g.m_Receiver;
    f->m_WrittenReceiverMode = g.m_WrittenReceiverMode;
    f->m_AssociatedSyntax = g.m_AssociatedSyntax;
    f->m_AmbiguousColonQualifier = g.m_AmbiguousColonQualifier;
    f->m_UnsafeFunction = g.m_UnsafeFunction;
    f->m_UserAnnotations = g.m_UserAnnotations;
    f->m_TargetFeatures = g.m_TargetFeatures; // H7.4
    f->m_CAbi = g.m_CAbi;                     // H6.1: generic C fns are refused today; keep the convention
    f->m_Abi = g.m_Abi;
    f->m_NeverResult = g.m_NeverResult;
    // HX1.4 (L1437 / L1438): the borrow check reads these on the instance too
    // (recheck).
    f->m_FreshLoan = g.m_FreshLoan;
    f->m_CarriedView = g.m_CarriedView;
    f->m_LinearConsumer = g.m_LinearConsumer;
    f->m_ScopeBody = g.m_ScopeBody;
    f->m_Instance = true;
    // Fault injection (D466 test): the first instance keeps its generic result
    // type.
    f->m_Result = RecheckMode() == "fault" && k_Index == 0 ? g.m_Result : Substitute(g.m_Result);
    if (Bailed())
    {
        k_RollbackSlot();
        return 0;
    }
    for (const auto& p : g.m_Parameters)
    {
        auto copy = p;
        copy.m_Type = Substitute(p.m_Type);
        if (Bailed())
        {
            k_RollbackSlot();
            return 0;
        }
        f->m_Parameters.push_back(std::move(copy));
    }
    // A <linear T> argument can make its owner a linear root only after
    // substitution. A by-value method in the defining module consumes that
    // root. The borrow checker still tracks obligations inside its fields.
    if (!f->m_LinearConsumer && g.m_Receiver && g.m_OwnerGenerics && !f->m_Parameters.empty())
    {
        const auto& self = f->m_Parameters.front().m_Type;
        if (self.m_Form == Type::Form::Named && self.m_Traits && self.m_Traits->m_LinearRoot)
        {
            const auto k_Owner = m_Program.m_Structures->find(self.m_Name);
            if (k_Owner != m_Program.m_Structures->end() && k_Owner->second->m_InstanceOf)
            {
                const auto& decl = *k_Owner->second->m_InstanceOf;
                f->m_LinearConsumer = !decl.m_Linear && !decl.m_RefStruct &&
                                      decl.m_ModuleName == m_Program.m_Units[m_CurrentUnit]->m_Module.m_Name;
            }
        }
    }
    if (f->m_ReceiverViewWritten)
    {
        if (!k_WritableProgram)
        {
            RequestSerialBail("rcv");
            k_RollbackSlot();
            return 0;
        }
        ResolveReceiverView(*m_Program.m_Units[m_CurrentUnit]->m_Source, m_Program, *f);
    }
    f->m_ReplacesParameters = g.m_ReplacesParameters;
    f->m_ReplacementSpans = g.m_ReplacementSpans;
    f->m_ReplacementCalls = g.m_ReplacementCalls;
    f->m_PartialMoves = g.m_PartialMoves;
    m_NextSymbol = CachedMaxSymbol(g) + 1;
    m_ActivePartialMoves = &f->m_PartialMoves;
    m_InstantiationStack.push_back(g.m_Name);
    const struct StackPop
    {
        std::vector<std::string>& m_Stack;
        ~StackPop()
        {
            m_Stack.pop_back();
        }
    } k_StackPop{m_InstantiationStack};
    f->m_Body = Clone(*g.m_Body);
    m_ActivePartialMoves = nullptr;
    if (Bailed())
    {
        k_RollbackSlot();
        return 0;
    }
    auto asyncPoll = g.m_AsyncFunction && g.m_AsyncOp && g.m_AsyncPoll
                         ? MakeAsyncInstance(*f, *g.m_AsyncOp, *g.m_AsyncPoll, call.m_Args)
                         : nullptr;
    m_Result.m_Instances.push_back(std::move(f));
    m_Result.m_InstanceUnits.push_back(m_CurrentUnit);
    ++m_Result.m_SpecStats.m_UniqueIdentities;
    ++m_Result.m_SpecStats.m_BodiesCloned;
    ++m_Result.m_SpecStats.m_ReachableInstances;
    ++m_TemplateFanOut[call.m_Generic->m_LinkName];
    m_FanOutDirty = true;
    if (counts)
    {
        ++counts->m_InstancesCreated;
    }
    if (asyncPoll)
    {
        // The poll is an instance of its own (lowering emits `<f>$op<A..>.poll`
        // from the instance body); placing either places both.
        if (!m_MemoReplay)
        {
            const size_t k_PollIndex = m_Result.m_Instances.size();
            m_ByName.emplace(asyncPoll->m_LinkName, k_PollIndex);
            m_Callees.push_back({k_Index});
            m_Callees[k_Index].push_back(k_PollIndex);
            m_CalleeUnits.push_back(m_CalleeUnits[k_Index]);
            m_Owners.push_back(m_Owners[k_Index]);
            m_Templates.push_back(m_Templates[k_Index]);
            m_ArgsOf.push_back(call.m_Args);
        }
        m_Result.m_Instances.push_back(std::move(asyncPoll));
        m_Result.m_InstanceUnits.push_back(m_CurrentUnit);
        ++m_Result.m_SpecStats.m_AsyncPollHelpers;
        if (counts)
        {
            ++counts->m_InstancesCreated;
        }
    }
    return k_Index;
}

void Instantiator::NoteCallee(const std::string& link)
{
    if (m_ExpandingConcrete || m_MemoReplay)
    {
        return;
    }
    if (const auto k_Found = m_UnitOfLink.find(link); k_Found != m_UnitOfLink.end())
    {
        m_CalleeUnits[m_Current].insert(k_Found->second);
    }
}

void Instantiator::QueueCallee(const std::shared_ptr<const InstanceCall>& call, Span span)
{
    if (m_ExpandingConcrete || m_MemoReplay)
    {
        return;
    }
    m_Pending.emplace_back(m_Current,
                           InstantiationRequest{call, span, m_CurrentUnit, m_CurrentDepth + 1, m_RootRequest});
    m_CalleeUnits[m_Current].insert(m_UnitOf.at(call->m_Generic));
}

} // namespace Agni
