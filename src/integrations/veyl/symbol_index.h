#ifndef AGNI_SRC_INTEGRATIONS_VEYL_SYMBOL_INDEX_H_
#define AGNI_SRC_INTEGRATIONS_VEYL_SYMBOL_INDEX_H_

#include <filesystem>
#include <string>
#include <string_view>

namespace crux::project {
struct Package;
// A style-only edit can reuse an earlier source revision. Always refresh
// the derived locations against the newly published UI and current consumer.
bool IndexSymbols(const Package& owner, std::string_view module,
                  const std::filesystem::path& revision,
                  const std::filesystem::path& src);
std::string BindingNotes(const std::filesystem::path& revision,
                         const std::filesystem::path& src,
                         std::string_view diagnostics);
}  // namespace crux::project

#endif  // AGNI_SRC_INTEGRATIONS_VEYL_SYMBOL_INDEX_H_
