#pragma once

// Doc links + JSON model (docs/history.md#crux-doc "Tags", "Model + JSON"):
// `{@link}` /
// `@see` resolution in module scope and `agni doc --format json` (schema 1.1).

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "doc/SourceTexts.hpp"
#include "model/Function.hpp"
#include "model/Program.hpp"
#include "model/Unit.hpp"
#include "source/PackagePlan.hpp"
#include "source/Span.hpp"

namespace Agni::Doc
{

// Derived behavioral contract dimensions for `pub fn` items (L5.4 / LD-040).
enum class ContractLevel : uint8_t
{
    No = 0,
    May = 1,
    Yes = 2
};
enum class ThreadContract : uint8_t
{
    Any = 0,
    Transfer = 1,
    Local = 2
};

struct ContractCard
{
    ContractLevel m_Alloc = ContractLevel::No;
    ContractLevel m_Panics = ContractLevel::No;
    ContractLevel m_Blocks = ContractLevel::No;
    ThreadContract m_Thread = ThreadContract::Any;
};

// NOLINTNEXTLINE(bugprone-exception-escape): std::unordered_map move allocates
// on MSVC
struct ContractIndex
{
    std::unordered_map<std::string_view, const Function*> m_ByLinkName;
    std::unordered_map<const Function*, ContractCard> m_Memo;
};

auto BuildContractIndex(const Program& program) -> ContractIndex;
auto DeriveContract(const Program& program, const Unit& unit, const Function& fn, ContractIndex* cache = nullptr)
    -> ContractCard;
auto DeriveSignatureContract(const Program& program, const Function& fn) -> ContractCard;
auto ContractLevelName(ContractLevel level) -> const char*;
auto ThreadContractName(ThreadContract thread) -> const char*;
auto ContractSummaryText(const ContractCard& card) -> std::string;

// One `{@link path}` / `{@link path label}` in a block's body or tag text, or
// one `@see path`. `span` covers `path` in the source. `@see` URLs
// (`scheme://...`) are not links.
struct DocLink
{
    std::string m_Path, m_Label;
    Span m_Span;
};
// Links of the `///` block at `doc` of `text`, in source order; none inside ```
// fences.
auto DocLinks(std::string_view text, Span doc) -> std::vector<DocLink>;

// Resolves `path` in the scope of `program.units[from]`: a local item, an
// imported symbol or module alias, a full `a::b::Item` / module path, each
// optionally followed by `.member` (field, variant or method). Returns the
// canonical id (`a::b::Item`, `a::b::Type.member`, `a::b`).
auto ResolveLink(const Program& program, size_t from, std::string_view path) -> std::optional<std::string>;

// `a.b` (internal module name) -> `a::b`, package identities spelled for users
// (display_name).
auto SpellModule(std::string_view dotted) -> std::string;

// The entry package's docs as JSON, schema_version "1.1". Run check_docs first
// (it attaches the
// `///` blocks); output is deterministic (items in source order, index sorted
// by id). `plan` (project builds): the entry package's manifest name + version
// (D319, D328); without one the name is the entry module path and the version
// `null`.
auto DocJson(const Program& program, const SourcePlan* plan = nullptr, SourceTexts* sources = nullptr) -> std::string;

} // namespace Agni::Doc
