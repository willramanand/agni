#include "source/package_spelling.h"

#include <cstddef>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace crux {

namespace {
// D237: identity -> spelling. A request or analysis binds the spellings of its own plan
// (PackageSpellingScope): which package is the entry depends on the open document, so one
// process-wide last-writer map spelled a document's types by another document's plan. The
// process default (register_package_names) serves the CLI, which holds exactly one plan.
struct DefaultSpellings {
    std::mutex lock;
    std::shared_ptr<const PackageSpellings> spellings;
};
DefaultSpellings& default_spellings() {
    static DefaultSpellings names;
    return names;
}
std::shared_ptr<const PackageSpellings>& bound_spellings() {
    thread_local std::shared_ptr<const PackageSpellings> bound;
    return bound;
}
std::shared_ptr<const PackageSpellings> active_spellings() {
    if (auto& bound = bound_spellings()) {
        return bound;
    }
    auto& names = default_spellings();
    std::lock_guard guard(names.lock);
    return names.spellings;
}
bool name_char(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
}
// The package spelling for the identity that `text` starts with at `at` (a whole identifier),
// and its end; nullopt when none.
std::optional<std::pair<PackageSpelling, size_t>>
registered_identity(const PackageSpellings* spellings, std::string_view text, size_t at) {
    if (!spellings || text.compare(at, 2, "p_") != 0 || (at > 0 && name_char(text[at - 1]))) {
        return std::nullopt;
    }
    auto end = at + 2;
    while (end < text.size() && name_char(text[end])) {
        ++end;
    }
    const auto found = spellings->find(text.substr(at, end - at));
    if (found == spellings->end()) {
        return std::nullopt;
    }
    return std::pair{found->second, end};
}
} // namespace
bool PackageSpellingsBound() {
    return bound_spellings() != nullptr;
}

void SetDefaultPackageSpellings(std::shared_ptr<const PackageSpellings> spellings) {
    auto& names = default_spellings();
    std::lock_guard guard(names.lock);
    names.spellings = std::move(spellings);
}
void clear_package_names() {
    auto& names = default_spellings();
    std::lock_guard guard(names.lock);
    names.spellings.reset();
    bound_spellings().reset();
}
void set_package_spellings(std::shared_ptr<const PackageSpellings> spellings) {
    bound_spellings() = std::move(spellings);
}
PackageSpellingScope::PackageSpellingScope(std::shared_ptr<const PackageSpellings> spellings)
    : previous(bound_spellings()) {
    bound_spellings() = std::move(spellings);
}
PackageSpellingScope::~PackageSpellingScope() {
    bound_spellings() = std::move(previous);
}
std::string user_text(std::string_view text) {
    const auto spellings = active_spellings();
    std::string result;
    size_t copied = 0;
    for (auto at = text.find("p_"); at != std::string_view::npos; at = text.find("p_", at + 1)) {
        const auto found = registered_identity(spellings.get(), text, at);
        if (!found) {
            continue;
        }
        const auto& [spelling, end] = *found;
        result.append(text.substr(copied, at - copied));
        const bool colons = text.compare(end, 2, "::") == 0;
        const bool dotted = colons || (end < text.size() && text[end] == '.');
        if (!(spelling.entry && dotted)) {
            result += spelling.label;
            result += dotted ? "::" : "";
        }
        copied = dotted ? end + (colons ? 2 : 1) : end;
        at = copied - 1;
    }
    if (copied == 0) {
        return std::string(text);
    }
    result.append(text.substr(copied));
    return result;
}
std::string display_name(std::string_view internal) {
    const auto spellings = active_spellings();
    std::string result;
    size_t at = 0;
    if (const auto found = registered_identity(spellings.get(), internal, 0)) {
        const auto& [spelling, end] = *found;
        const bool dotted = end < internal.size() && internal[end] == '.';
        if (!(spelling.entry && dotted)) {
            result = spelling.label;
            result += dotted ? "::" : "";
        }
        at = dotted ? end + 1 : end;
    }
    for (; at < internal.size(); ++at) {
        // Parametric instance keys contain declaration identities (see append_parameter_key).
        if (internal[at] == '@' && internal.substr(at, 2) == "@{") {
            if (const auto end = internal.find('}', at + 2); end != std::string_view::npos) {
                at = end;
                continue;
            }
        }
        if (internal[at] == '.') {
            result += "::";
        } else {
            result += internal[at];
        }
    }
    return result;
}

} // namespace crux
