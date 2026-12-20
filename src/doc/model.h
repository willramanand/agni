#ifndef AGNI_SRC_DOC_MODEL_H_
#define AGNI_SRC_DOC_MODEL_H_

// Doc links + JSON model (docs/history.md#crux-doc "Tags", "Model + JSON"):
// `{@link}` /
// `@see` resolution in module scope and `agni doc --format json` (schema 1.1).

#include "doc/source_texts.h"
#include "model/function.h"
#include "model/program.h"
#include "model/unit.h"
#include "source/package_plan.h"
#include "source/span.h"

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace crux::doc {

// Derived behavioral contract dimensions for `pub fn` items (L5.4 / LD-040).
enum class ContractLevel : uint8_t { No = 0, May = 1, Yes = 2 };
enum class ThreadContract : uint8_t { Any = 0, Transfer = 1, Local = 2 };

struct ContractCard {
  ContractLevel alloc = ContractLevel::No;
  ContractLevel panics = ContractLevel::No;
  ContractLevel blocks = ContractLevel::No;
  ThreadContract thread = ThreadContract::Any;
};

// NOLINTNEXTLINE(bugprone-exception-escape): std::unordered_map move allocates
// on MSVC
struct ContractIndex {
  std::unordered_map<std::string_view, const Function*> by_link_name;
  std::unordered_map<const Function*, ContractCard> memo;
};

ContractIndex build_contract_index(const Program& program);
ContractCard derive_contract(const Program& program, const Unit& unit,
                             const Function& fn,
                             ContractIndex* cache = nullptr);
ContractCard derive_signature_contract(const Program& program,
                                       const Function& fn);
const char* contract_level_name(ContractLevel level);
const char* thread_contract_name(ThreadContract thread);
std::string contract_summary_text(const ContractCard& card);

// One `{@link path}` / `{@link path label}` in a block's body or tag text, or
// one `@see path`. `span` covers `path` in the source. `@see` URLs
// (`scheme://...`) are not links.
struct DocLink {
  std::string path, label;
  Span span;
};
// Links of the `///` block at `doc` of `text`, in source order; none inside ```
// fences.
std::vector<DocLink> doc_links(std::string_view text, Span doc);

// Resolves `path` in the scope of `program.units[from]`: a local item, an
// imported symbol or module alias, a full `a::b::Item` / module path, each
// optionally followed by `.member` (field, variant or method). Returns the
// canonical id (`a::b::Item`, `a::b::Type.member`, `a::b`).
std::optional<std::string> resolve_link(const Program& program, size_t from,
                                        std::string_view path);

// `a.b` (internal module name) -> `a::b`, package identities spelled for users
// (display_name).
std::string spell_module(std::string_view dotted);

// The entry package's docs as JSON, schema_version "1.1". Run check_docs first
// (it attaches the
// `///` blocks); output is deterministic (items in source order, index sorted
// by id). `plan` (project builds): the entry package's manifest name + version
// (D319, D328); without one the name is the entry module path and the version
// `null`.
std::string doc_json(const Program& program, const SourcePlan* plan = nullptr,
                     SourceTexts* sources = nullptr);

}  // namespace crux::doc

#endif  // AGNI_SRC_DOC_MODEL_H_
