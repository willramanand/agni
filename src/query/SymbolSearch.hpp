#pragma once

#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "Target.hpp"
#include "model/LanguageMode.hpp"
#include "query/QueryTypes.hpp"
#include "query/SymbolModel.hpp"

namespace Agni::Query
{

struct LookupFilter
{
    std::optional<std::string> m_Module;
    std::optional<std::string> m_Kind;
    std::optional<std::string> m_Package;
};

struct ExactLookupResult
{
    enum class Status
    {
        Found,
        NotFound,
        Ambiguous,
    };
    Status m_Status = Status::NotFound;
    const SymbolRecord* m_Match = nullptr;
    std::vector<const SymbolRecord*> m_Candidates;
    std::vector<std::string> m_Suggestions;
};

struct SearchHit
{
    int m_Score = 0; // lower is better
    std::string
        m_MatchReason; // "exact_path"|"exact_name"|"token_prefix"|"owner_and_member"|"all_terms"|"summary"|"synonym"|"fuzzy"
    const SymbolRecord* m_Record = nullptr;
};

[[nodiscard]]
auto ResolveExactApi(const SymbolIndex& index, std::string_view query, const LookupFilter& filter = {})
    -> ExactLookupResult;

[[nodiscard]]
auto SearchSymbols(const SymbolIndex& index, std::string_view query, const LookupFilter& filter = {})
    -> std::vector<SearchHit>;

[[nodiscard]]
auto LoadOrBuildStdIndex(const TargetDescription& target, LanguageMode mode, SymbolIndex& outIndex,
                         std::optional<QueryError>& outError) -> bool;

} // namespace Agni::Query
