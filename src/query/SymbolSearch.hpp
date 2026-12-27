#pragma once

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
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

struct StdIndexLookupSession
{
    SymbolIndex m_Index;
    std::string m_RawJsonText;
    std::vector<std::pair<size_t, size_t>> m_RecordSpans;
    bool m_HasRawSlices = false;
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

[[nodiscard]]
auto LoadOrBuildStdIndexForSearch(const TargetDescription& target, LanguageMode mode, SymbolIndex& outIndex,
                                  std::optional<QueryError>& outError) -> bool;

[[nodiscard]]
auto LoadOrBuildStdIndexForApi(const TargetDescription& target, LanguageMode mode, StdIndexLookupSession& outSession,
                               std::optional<QueryError>& outError) -> bool;

enum class HydrateStdStatus
{
    NotStdRecord,
    Hydrated,
    Error,
};

[[nodiscard]]
auto HydrateStdRecord(const StdIndexLookupSession& session, const SymbolRecord& headerRec, SymbolRecord& outFullRec)
    -> HydrateStdStatus;

} // namespace Agni::Query
