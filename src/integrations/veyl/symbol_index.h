#ifndef AGNI_SRC_INTEGRATIONS_VEYL_SYMBOL_INDEX_H_
#define AGNI_SRC_INTEGRATIONS_VEYL_SYMBOL_INDEX_H_

#include <expected>
#include <filesystem>
#include <string>
#include <string_view>

namespace Agni::project {
struct Package;
// A style-only edit can reuse an earlier source revision. Always refresh
// the derived locations against the newly published UI and current consumer.
[[nodiscard]] std::expected<bool, std::string> TryIndexSymbols(
    const Package& owner, std::string_view module,
    const std::filesystem::path& revision, const std::filesystem::path& src);
[[nodiscard]] std::expected<std::string, std::string> TryBindingNotes(
    const std::filesystem::path& revision, const std::filesystem::path& src,
    std::string_view diagnostics);
}  // namespace Agni::project

#endif  // AGNI_SRC_INTEGRATIONS_VEYL_SYMBOL_INDEX_H_
