#ifndef AGNI_SRC_SOURCE_PACKAGE_SPELLING_H_
#define AGNI_SRC_SOURCE_PACKAGE_SPELLING_H_

#include <functional>
#include <map>
#include <memory>
#include <string>
#include <string_view>

namespace crux {

struct SourcePlan;
// Project builds prefix module and type names with a package identity
// (`p_<hash>.lib.Point`). Users never read identities (D237). PackageSpellings
// say what each identity of one plan reads as - nothing for the entry package
// (`main.Point`, as in a single-file build), its label for a dependency
// (`dep::lib.Point`). A label that is the identity itself becomes
// `name@version#n` / `package#n`. Which package is the entry differs per plan
// (the editor makes the open file's package the entry), so spellings belong to
// a plan, never to the process.
struct PackageSpelling {
  std::string label;
  bool entry = false;
};
using PackageSpellings = std::map<std::string, PackageSpelling, std::less<>>;
std::shared_ptr<const PackageSpellings> BuildPackageSpellings(
    const SourcePlan& plan);
// Process default for the CLI, which holds one plan; thread-safe. Used only
// while no scope below is bound on the calling thread.
void RegisterPackageNames(const SourcePlan& plan);
void clear_package_names();
void SetDefaultPackageSpellings(
    std::shared_ptr<const PackageSpellings> spellings);
// Bound on this thread even when the map is empty.
bool PackageSpellingsBound();
// Binds `spellings` for user_text / display_name on this thread until destroyed
// (the editor binds the analysis's own plan around an analysis, a request and a
// publish).
class PackageSpellingScope {
 public:
  explicit PackageSpellingScope(
      std::shared_ptr<const PackageSpellings> spellings);
  ~PackageSpellingScope();
  PackageSpellingScope(const PackageSpellingScope&) = delete;
  PackageSpellingScope& operator=(const PackageSpellingScope&) = delete;

 private:
  std::shared_ptr<const PackageSpellings> previous;
};
// Switches the binding inside a scope (a request that re-analyzes its
// document).
void set_BuildPackageSpellings(
    std::shared_ptr<const PackageSpellings> spellings);
// `text` with every registered identity spelled for users: `<id>.` -> ``
// (entry) or `label::`, a bare identity -> its label. Diagnostics pass through
// it on the way out (CLI text + JSON, LSP).
std::string user_text(std::string_view text);
// Internal dotted name -> user spelling with `::` (hover, completion,
// signatures, symbols).
std::string display_name(std::string_view internal);

}  // namespace crux

#endif  // AGNI_SRC_SOURCE_PACKAGE_SPELLING_H_
