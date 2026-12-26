#include <cstddef>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "ir/DataLayout.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Display.hpp"
#include "model/Function.hpp"
#include "model/GenericParam.hpp"
#include "model/Program.hpp"
#include "model/StorageLayout.hpp"
#include "model/StorePlan.hpp"
#include "model/Type.hpp"
#include "model/TypeEncoding.hpp"
#include "model/TypeName.hpp"
#include "model/Unit.hpp"
#include "model/WideConstant.hpp"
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

void Instantiator::PrewarmMemoTypes(const Function& g, const std::vector<Type>& args, size_t ownerUnit,
                                    const std::vector<ParamWarmSpec>& specs,
                                    const std::vector<std::string>& encodedArgs,
                                    std::unordered_map<const void*, std::unordered_set<std::string_view>>& warmedSingle)
{
    if (specs.empty())
    {
        return;
    }
    bool ctxSet = false;
    for (const auto& sw : specs)
    {
        if (!sw.m_Type)
        {
            continue;
        }
        if (sw.m_OwnerDecl && sw.m_SingleArgIdx >= 0)
        {
            const size_t k_ArgIdx = static_cast<size_t>(sw.m_SingleArgIdx);
            if (k_ArgIdx < encodedArgs.size() && !warmedSingle[sw.m_OwnerDecl].emplace(encodedArgs[k_ArgIdx]).second)
            {
                continue;
            }
        }
        if (!ctxSet)
        {
            m_Generic = &g;
            m_Arguments = &args;
            m_InstanceSubCache.clear();
            m_SubCacheGeneric = m_Generic;
            m_SubCacheArgs = m_Arguments;
            m_Current = 0;
            m_RequestSpan = g.m_Span;
            m_RequestUnit = ownerUnit;
            m_RootRequest = {g.m_Span, ownerUnit};
            m_CurrentDepth = 1;
            m_CurrentUnit = ownerUnit;
            ctxSet = true;
        }
        (void)Substitute(*sw.m_Type);
    }
}

auto Instantiator::FindStructure(const TypeName& name) const -> const Structure*
{
    if (!m_Program.m_Structures)
    {
        return nullptr;
    }
    const auto k_It = m_Program.m_Structures->find(name);
    return k_It != m_Program.m_Structures->end() ? k_It->second : nullptr;
}

auto Instantiator::FindStructureSv(std::string_view name) const -> const Structure*
{
    if (!m_Program.m_Structures)
    {
        return nullptr;
    }
    const auto k_It = m_Program.m_Structures->find(name);
    return k_It != m_Program.m_Structures->end() ? k_It->second : nullptr;
}

auto Instantiator::FindEnumeration(const TypeName& name) const -> const Enumeration*
{
    if (!m_Program.m_Enumerations)
    {
        return nullptr;
    }
    const auto k_It = m_Program.m_Enumerations->find(name);
    return k_It != m_Program.m_Enumerations->end() ? k_It->second : nullptr;
}

auto Instantiator::FindEnumerationSv(std::string_view name) const -> const Enumeration*
{
    if (!m_Program.m_Enumerations)
    {
        return nullptr;
    }
    const auto k_It = m_Program.m_Enumerations->find(name);
    return k_It != m_Program.m_Enumerations->end() ? k_It->second : nullptr;
}

auto Instantiator::CreateMemoized(const Function* tmpl, std::vector<Type> args, size_t ownerUnit,
                                  std::string_view expectedLink) -> std::optional<size_t>
{
    const auto k_Call = std::make_shared<InstanceCall>();
    k_Call->m_Generic = tmpl;
    k_Call->m_Args = std::move(args);
    m_UnitOf[tmpl] = ownerUnit;
    const size_t k_Idx = Create({k_Call, tmpl->m_Span, ownerUnit, 1});
    if (Bailed() || k_Idx >= m_Result.m_Instances.size() || !m_Result.m_Instances[k_Idx] ||
        m_Result.m_Instances[k_Idx]->m_LinkName != expectedLink)
    {
        return std::nullopt;
    }
    return k_Idx;
}

auto Instantiator::CreateMemoShell(const Function& g, const std::vector<Type>& args, size_t ownerUnit,
                                   std::string_view linkName) -> std::unique_ptr<Function>
{
    m_Generic = &g;
    m_Arguments = &args;
    m_InstanceSubCache.clear();
    m_SubCacheGeneric = m_Generic;
    m_SubCacheArgs = m_Arguments;
    m_Current = 0;
    m_RequestSpan = g.m_Span;
    m_RequestUnit = ownerUnit;
    m_RootRequest = {g.m_Span, ownerUnit};
    m_CurrentDepth = 1;
    m_CurrentUnit = ownerUnit;
    auto f = std::make_unique<Function>();
    f->m_Name = g.m_Name;
    f->m_LinkName = std::string(linkName);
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
    f->m_TargetFeatures = g.m_TargetFeatures;
    f->m_CAbi = g.m_CAbi;
    f->m_Abi = g.m_Abi;
    f->m_NeverResult = g.m_NeverResult;
    f->m_FreshLoan = g.m_FreshLoan;
    f->m_CarriedView = g.m_CarriedView;
    f->m_LinearConsumer = g.m_LinearConsumer;
    f->m_ScopeBody = g.m_ScopeBody;
    f->m_Instance = true;
    f->m_Result = Substitute(g.m_Result);
    f->m_Parameters.reserve(g.m_Parameters.size());
    for (const auto& p : g.m_Parameters)
    {
        auto copy = p;
        copy.m_Type = Substitute(p.m_Type);
        f->m_Parameters.push_back(std::move(copy));
    }
    if (!f->m_LinearConsumer && g.m_Receiver && g.m_OwnerGenerics && !f->m_Parameters.empty())
    {
        const auto& self = f->m_Parameters.front().m_Type;
        if (self.m_Form == Type::Form::Named && self.m_Traits && self.m_Traits->m_LinearRoot)
        {
            if (const Structure* owner = FindStructure(self.m_Name); owner && owner->m_InstanceOf)
            {
                const auto& decl = *owner->m_InstanceOf;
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
            return f;
        }
        ResolveReceiverView(*m_Program.m_Units[m_CurrentUnit]->m_Source, m_Program, *f);
    }
    f->m_ReplacesParameters = g.m_ReplacesParameters;
    f->m_ReplacementSpans = g.m_ReplacementSpans;
    f->m_ReplacementCalls = g.m_ReplacementCalls;
    f->m_PartialMoves = g.m_PartialMoves;
    return f;
}

void Instantiator::CloneMemoBody(Function& f, const Function& g, const std::vector<Type>& args, size_t ownerUnit,
                                 int nextSymVal)
{
    m_Generic = &g;
    m_Arguments = &args;
    m_InstanceSubCache.clear();
    m_SubCacheGeneric = m_Generic;
    m_SubCacheArgs = m_Arguments;
    m_Current = 0;
    m_RequestSpan = g.m_Span;
    m_RequestUnit = ownerUnit;
    m_RootRequest = {g.m_Span, ownerUnit};
    m_CurrentDepth = 1;
    m_CurrentUnit = ownerUnit;
    m_NextSymbol = nextSymVal;
    if (Bailed() || !g.m_Body)
    {
        return;
    }
    m_ActivePartialMoves = &f.m_PartialMoves;
    f.m_Body = Clone(*g.m_Body);
    m_ActivePartialMoves = nullptr;
}

void Instantiator::MergeStorage(const Instantiator& other)
{
    for (const auto& [k_K, k_V] : other.m_StructuralStorage)
    {
        m_StructuralStorage.try_emplace(k_K, k_V);
    }
}

} // namespace Agni
