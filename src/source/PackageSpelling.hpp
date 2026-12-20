#pragma once

#include <functional>
#include <map>
#include <memory>
#include <string>
#include <string_view>

namespace Agni
{

struct SourcePlan;
// Project builds prefix module and type names with a package identity
// (`p_<hash>.lib.Point`). Users never read identities (D237). PackageSpellings
// say what each identity of one plan reads as - nothing for the entry package
// (`main.Point`, as in a single-file build), its label for a dependency
// (`dep::lib.Point`). A label that is the identity itself becomes
// `name@version#n` / `package#n`. Which package is the entry differs per plan
// (the editor makes the open file's package the entry), so spellings belong to
// a plan, never to the process.
struct PackageSpelling
{
    std::string m_Label;
    bool m_Entry = false;
};
using PackageSpellings = std::map<std::string, PackageSpelling, std::less<>>;
auto BuildPackageSpellings(const SourcePlan& plan) -> std::shared_ptr<const PackageSpellings>;
// Process default for the CLI, which holds one plan; thread-safe. Used only
// while no scope below is bound on the calling thread.
void RegisterPackageNames(const SourcePlan& plan);
void ClearPackageNames();
void SetDefaultPackageSpellings(std::shared_ptr<const PackageSpellings> spellings);
// Bound on this thread even when the map is empty.
auto PackageSpellingsBound() -> bool;
// Binds `spellings` for user_text / display_name on this thread until destroyed
// (the editor binds the analysis's own plan around an analysis, a request and a
// publish).
class PackageSpellingScope
{
public:
    explicit PackageSpellingScope(std::shared_ptr<const PackageSpellings> spellings);
    ~PackageSpellingScope();
    PackageSpellingScope(const PackageSpellingScope&) = delete;
    auto operator=(const PackageSpellingScope&) -> PackageSpellingScope& = delete;

private:
    std::shared_ptr<const PackageSpellings> m_Previous;
};
// Switches the binding inside a scope (a request that re-analyzes its
// document).
void SetPackageSpellings(std::shared_ptr<const PackageSpellings> spellings);
// `text` with every registered identity spelled for users: `<id>.` -> ``
// (entry) or `label::`, a bare identity -> its label. Diagnostics pass through
// it on the way out (CLI text + JSON, LSP).
auto UserText(std::string_view text) -> std::string;
// Internal dotted name -> user spelling with `::` (hover, completion,
// signatures, symbols).
auto DisplayName(std::string_view internal) -> std::string;

} // namespace Agni
