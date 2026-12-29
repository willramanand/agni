#pragma once

#include <cstddef>
#include <cstdint>
#include <limits>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "borrow/Cfg.hpp"
#include "borrow/LoanSet.hpp"
#include "borrow/PlaceIndex.hpp"
#include "borrow/Places.hpp"
#include "model/Ast.hpp"
#include "model/Function.hpp"
#include "model/Type.hpp"

namespace Agni::BorrowInternal
{

struct PermitEntry
{
    uint64_t m_Generation = 0;
    IdSet m_Permits;
};
struct EscapeSummary
{
    int m_MaxScope = std::numeric_limits<int>::min();
    bool m_TempResource = false;
    bool m_TempRoot = false;
    bool m_Foreign = false; // a root other than the `from` input (verify_return)
    auto operator==(const EscapeSummary&) const -> bool = default;
};
struct EscapeEntry
{
    uint64_t m_Generation = 0;
    uint64_t m_Scopes = 0;
    EscapeSummary m_Summary;
};
// Phase 5B: reusable per-thread scratch tables for BorrowChecker. On MSVC STL,
// each empty std::unordered_map / std::unordered_set / std::map / std::set
// allocates 1-2 heap blocks on construction and frees them on destruction (~57
// alloc/free pairs per function x 4,555 fns contending on the heap lock across
// 10 worker threads). Pooling tables per thread eliminates that churn while
// keeping nested/reentrant BorrowChecker runs completely isolated.
struct BorrowTables
{
    std::vector<Loan> m_Loans;
    std::map<const Expr*, std::map<std::pair<Path, bool>, int>> m_Identities;
    std::unordered_map<const MatchArm*, std::vector<Path>> m_GuardFrozen;
    std::map<const Expr*, size_t> m_ReturnedOrigins;
    std::unordered_map<Root, int, RootHash> m_RootScopes;
    std::unordered_set<Root, RootHash> m_TemporaryResources;
    std::unordered_set<Root, RootHash> m_TemporaryRoots;
    std::unordered_map<Root, uint64_t, RootHash> m_TemporaryFullExpr;
    std::unordered_map<Root, size_t, RootHash> m_ParameterRoots;
    std::unordered_map<int, std::vector<Reference>> m_CarriedParameters;
    std::unordered_map<int, size_t> m_ValueLoanParameter;
    std::unordered_map<int, std::vector<std::pair<Projection, Reference>>> m_CarriedNested;
    std::unordered_map<int, std::vector<Reference>> m_BorrowedCarried;
    std::unordered_map<int, int> m_ReturnedInputOf;
    std::set<ReplacementCall> m_ReplacementEdges;
    std::unordered_map<const Expr*, S> m_SpawnSites;
    std::unordered_map<uint64_t, IdSet> m_ExitMemo;
    std::unordered_map<RefRegions::Handle, PermitEntry> m_PermitMemo;
    std::unordered_map<Root, std::vector<int>, RootHash> m_LoansByRoot;
    std::unordered_map<int, std::vector<int>> m_LoanChildren;
    std::unordered_set<uint64_t> m_ChildEdges;
    std::unordered_map<int, std::vector<RefRegions::Handle>> m_LoanBases;
    std::unordered_map<RefRegions::Handle, EscapeEntry> m_EscapeMemo;
    std::vector<const Type*> m_SummaryTypes;
    std::unordered_map<const Type*, size_t> m_SummaryIndex;
    std::unordered_map<std::string, int> m_GlobalRoots;
    std::vector<const std::string*> m_GlobalNames;
    std::unordered_set<int> m_Destructured;
    BorrowCfg::Graph m_Cfg;
    BorrowCfg::Forward m_ForwardCfg;
    bool m_ForwardCfgInUse = false;

    template <typename C>
    static void ResetHash(C& c)
    {
        if (!c.empty())
        {
            c.clear();
        }
        if (c.bucket_count() > 256)
        {
            C{}.swap(c);
        }
    }
    void Reset()
    {
        m_Loans.clear();
        if (m_Loans.capacity() > 512)
        {
            m_Loans.shrink_to_fit();
        }
        if (!m_Identities.empty())
        {
            m_Identities.clear();
        }
        ResetHash(m_GuardFrozen);
        if (!m_ReturnedOrigins.empty())
        {
            m_ReturnedOrigins.clear();
        }
        ResetHash(m_RootScopes);
        ResetHash(m_TemporaryResources);
        ResetHash(m_TemporaryRoots);
        ResetHash(m_TemporaryFullExpr);
        ResetHash(m_ParameterRoots);
        ResetHash(m_CarriedParameters);
        ResetHash(m_ValueLoanParameter);
        ResetHash(m_CarriedNested);
        ResetHash(m_BorrowedCarried);
        ResetHash(m_ReturnedInputOf);
        if (!m_ReplacementEdges.empty())
        {
            m_ReplacementEdges.clear();
        }
        ResetHash(m_SpawnSites);
        ResetHash(m_ExitMemo);
        ResetHash(m_PermitMemo);
        ResetHash(m_LoansByRoot);
        ResetHash(m_LoanChildren);
        ResetHash(m_ChildEdges);
        ResetHash(m_LoanBases);
        ResetHash(m_EscapeMemo);
        m_SummaryTypes.clear();
        if (m_SummaryTypes.capacity() > 256)
        {
            m_SummaryTypes.shrink_to_fit();
        }
        ResetHash(m_SummaryIndex);
        ResetHash(m_GlobalRoots);
        m_GlobalNames.clear();
        if (m_GlobalNames.capacity() > 256)
        {
            m_GlobalNames.shrink_to_fit();
        }
        ResetHash(m_Destructured);
        m_Cfg.Clear();
        m_ForwardCfg.Clear();
        m_ForwardCfgInUse = false;
    }
};
struct BorrowTablesSlot
{
    static auto Pool() -> std::vector<std::unique_ptr<BorrowTables>>&
    {
        thread_local std::vector<std::unique_ptr<BorrowTables>> freeList = []
        {
            std::vector<std::unique_ptr<BorrowTables>> v;
            v.reserve(4);
            return v;
        }();
        return freeList;
    }
    std::unique_ptr<BorrowTables> m_Owned;
    BorrowTablesSlot()
    {
        auto& fl = Pool();
        if (!fl.empty())
        {
            m_Owned = std::move(fl.back());
            fl.pop_back();
        }
        else
        {
            m_Owned = std::make_unique<BorrowTables>();
        }
    }
    BorrowTablesSlot(const BorrowTablesSlot&) = delete;
    auto operator=(const BorrowTablesSlot&) -> BorrowTablesSlot& = delete;
    ~BorrowTablesSlot()
    {
        if (m_Owned)
        {
            m_Owned->Reset();
            auto& fl = Pool();
            if (fl.size() < 4)
            {
                fl.push_back(std::move(m_Owned));
            }
        }
    }
    [[nodiscard]]
    auto Get() const noexcept -> BorrowTables&
    {
        return *m_Owned;
    }
};

} // namespace Agni::BorrowInternal
