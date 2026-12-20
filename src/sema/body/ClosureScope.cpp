#include "sema/body/ClosureScope.hpp"

#include <memory>
#include <utility>

#include "sema/body/FunctionContext.hpp"

namespace Agni
{

ClosureScope::ClosureScope(FunctionContext& context) : m_Active(context), m_Saved(std::make_unique<FunctionContext>())
{
    Exchange();
}

ClosureScope::~ClosureScope()
{
    Exchange();
}

void ClosureScope::Exchange() noexcept
{
    // Swap the pools first, then return the live module map to the current body.
    using std::swap;
    swap(m_Active.m_Scopes, m_Saved->m_Scopes);
    swap(m_Active.m_Scopes.ModuleScope(), m_Saved->m_Scopes.ModuleScope());
    swap(m_Active.m_CurrentFunction, m_Saved->m_CurrentFunction);
    swap(m_Active.m_Result, m_Saved->m_Result);
    swap(m_Active.m_InferredReturn, m_Saved->m_InferredReturn);
    swap(m_Active.m_ScopeFloor, m_Saved->m_ScopeFloor);
    swap(m_Active.m_UnsafeDepth, m_Saved->m_UnsafeDepth);
    swap(m_Active.m_DeferDepth, m_Saved->m_DeferDepth);
    swap(m_Active.m_DeferLoopFloor, m_Saved->m_DeferLoopFloor);
    swap(m_Active.m_LoopBreaks, m_Saved->m_LoopBreaks);
    swap(m_Active.m_FeatureGuards, m_Saved->m_FeatureGuards);
    swap(m_Active.m_ExitGuard, m_Saved->m_ExitGuard);
    swap(m_Active.m_ConstForParams, m_Saved->m_ConstForParams);
    swap(m_Active.m_AllowMetaReceiver, m_Saved->m_AllowMetaReceiver);
    swap(m_Active.m_AllowAsyncLetAwait, m_Saved->m_AllowAsyncLetAwait);
    swap(m_Active.m_CallableFieldProbe, m_Saved->m_CallableFieldProbe);
    swap(m_Active.m_IfStatementFormNeeded, m_Saved->m_IfStatementFormNeeded);
    swap(m_Active.m_StatementForms, m_Saved->m_StatementForms);
    swap(m_Active.m_ConstantInitializer, m_Saved->m_ConstantInitializer);
    swap(m_Active.m_RepeatInStaticOrConst, m_Saved->m_RepeatInStaticOrConst);
    swap(m_Active.m_InferHint, m_Saved->m_InferHint);
    swap(m_Active.m_AllowUnsized, m_Saved->m_AllowUnsized);
    swap(m_Active.m_GenericOperator, m_Saved->m_GenericOperator);
    swap(m_Active.m_AssertStatement, m_Saved->m_AssertStatement);
    swap(m_Active.m_CastSite, m_Saved->m_CastSite);
    swap(m_Active.m_HintCache, m_Saved->m_HintCache);
    swap(m_Active.m_OwningClosureContext, m_Saved->m_OwningClosureContext);
}

} // namespace Agni
