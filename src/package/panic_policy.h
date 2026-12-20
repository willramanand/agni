#ifndef AGNI_SRC_PACKAGE_PANIC_POLICY_H_
#define AGNI_SRC_PACKAGE_PANIC_POLICY_H_

#include <string_view>
#include <cstddef>


namespace crux::project {

// RF2.d.5 (F-040): `[lib] deny-panic-from` / `agni check --deny-panic-from` entries (untrusted
// manifest / command line): at most this many, each a C identifier of at most 255 bytes.
inline constexpr size_t max_panic_entries = 4096;
inline bool valid_c_symbol(std::string_view name) {
    if (name.empty() || name.size() > 255 || (name[0] >= '0' && name[0] <= '9')) {
        return false;
    }
    for (const char c : name) {
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
              c == '_')) {
            return false;
        }
    }
    return true;
}

}  // namespace crux::project

#endif  // AGNI_SRC_PACKAGE_PANIC_POLICY_H_
