#include <cstddef>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "ir/DataLayout.hpp"
#include "model/Ast.hpp"
#include "model/Display.hpp"
#include "model/Function.hpp"
#include "model/GenericParam.hpp"
#include "model/StorageLayout.hpp"
#include "model/StorePlan.hpp"
#include "model/Type.hpp"
#include "model/TypeEncoding.hpp"
#include "model/WideConstant.hpp"
#include "partition/InstanceQueries.hpp"
#include "partition/Instantiator.hpp"
#include "partition/Partition.hpp"
#include "sema/ReceiverView.hpp"
#include "sema/Reflection.hpp"
#include "sema/Substitution.hpp"
#include "source/Span.hpp"

namespace Agni
{

auto Instantiator::ExpandConcrete(const Function& g, size_t unit) -> const Function*
{
    if (Bailed())
    {
        return &g;
    }
    m_Generic = nullptr;
    m_Arguments = nullptr;
    m_Current = 0;
    m_CurrentDepth = 1;
    m_CurrentUnit = unit;
    m_RequestSpan = g.m_Span;
    m_RequestUnit = unit;
    const struct ConcreteGuard
    {
        bool& m_Flag;
        bool m_Prev;
        ~ConcreteGuard()
        {
            m_Flag = m_Prev;
        }
    } k_ConcreteGuard{m_ExpandingConcrete, m_ExpandingConcrete};
    m_ExpandingConcrete = true;
    auto f = std::make_unique<Function>();
    f->m_Name = g.m_Name;
    f->m_LinkName = g.m_LinkName;
    f->m_Annotations = g.m_Annotations;
    f->m_InlineHint = g.m_InlineHint;
    f->m_DestructorTarget = g.m_DestructorTarget;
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
    f->m_PublicSymbol = g.m_PublicSymbol;
    f->m_PackageOnly = g.m_PackageOnly;
    f->m_PanicHook = g.m_PanicHook;
    f->m_Closure = g.m_Closure;
    f->m_Receiver = g.m_Receiver;
    f->m_WrittenReceiverMode = g.m_WrittenReceiverMode;
    f->m_AssociatedSyntax = g.m_AssociatedSyntax;
    f->m_AmbiguousColonQualifier = g.m_AmbiguousColonQualifier;
    f->m_UnsafeFunction = g.m_UnsafeFunction;
    f->m_UserAnnotations = g.m_UserAnnotations;
    f->m_TargetFeatures = g.m_TargetFeatures;
    f->m_InheritedTargetFeatures = g.m_InheritedTargetFeatures;
    f->m_TargetConditions = g.m_TargetConditions;
    f->m_CVariadic = g.m_CVariadic;
    f->m_CAbi = g.m_CAbi;
    f->m_Abi = g.m_Abi;
    f->m_NeverResult = g.m_NeverResult;
    f->m_FreshLoan = g.m_FreshLoan;
    f->m_CarriedView = g.m_CarriedView;
    f->m_LinearConsumer = g.m_LinearConsumer;
    f->m_ScopeBody = g.m_ScopeBody;
    f->m_Test = g.m_Test;
    f->m_TestSerial = g.m_TestSerial;
    f->m_TestName = g.m_TestName;
    f->m_TestPanics = g.m_TestPanics;
    f->m_TestTags = g.m_TestTags;
    f->m_Bench = g.m_Bench;
    f->m_Result = g.m_Result;
    f->m_Parameters = g.m_Parameters;
    f->m_ReplacesParameters = g.m_ReplacesParameters;
    f->m_ReplacementSpans = g.m_ReplacementSpans;
    f->m_ReplacementCalls = g.m_ReplacementCalls;
    f->m_PartialMoves = g.m_PartialMoves;
    m_NextSymbol = CachedMaxSymbol(g) + 1;
    m_ActivePartialMoves = &f->m_PartialMoves;
    f->m_Body = Clone(*g.m_Body);
    m_ActivePartialMoves = nullptr;
    if (Bailed())
    {
        return &g;
    }
    const Function* ptr = f.get();
    m_Result.m_ExpandedFunctions.push_back(std::move(f));
    m_Result.m_ExpandedUnits.push_back(unit);
    return ptr;
}

auto Instantiator::CachedMaxSymbol(const Function& g) -> int
{
    if (const auto k_It = m_MaxSymCache.find(&g); k_It != m_MaxSymCache.end())
    {
        return k_It->second;
    }
    const int k_Val = MaxSymbolInFn(g);
    m_MaxSymCache.emplace(&g, k_Val);
    return k_Val;
}

auto Instantiator::RemapSymbol(int sym) const -> int
{
    if (sym < 0)
    {
        return sym;
    }
    for (auto it = m_SymbolRemaps.rbegin(); it != m_SymbolRemaps.rend(); ++it)
    {
        if (const auto k_Found = it->find(sym); k_Found != it->end())
        {
            return k_Found->second;
        }
    }
    return sym;
}

auto Instantiator::DeclareRemappedSymbol(int sym) -> int
{
    if (m_SymbolRemaps.empty() || sym < 0)
    {
        return sym;
    }
    const int k_Fresh = m_NextSymbol++;
    m_SymbolRemaps.back()[sym] = k_Fresh;
    if (m_ActivePartialMoves)
    {
        const size_t k_N = m_ActivePartialMoves->size();
        for (size_t i = 0; i < k_N; ++i)
        {
            if ((*m_ActivePartialMoves)[i].first == sym)
            {
                m_ActivePartialMoves->emplace_back(k_Fresh, (*m_ActivePartialMoves)[i].second);
            }
        }
    }
    return k_Fresh;
}

} // namespace Agni
