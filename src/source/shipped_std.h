#ifndef AGNI_SRC_SOURCE_SHIPPED_STD_H_
#define AGNI_SRC_SOURCE_SHIPPED_STD_H_

#include <array>
#include <filesystem>
#include <string>
#include <string_view>

namespace Agni {

// Canonical stdlib directory of this executable. Empty if the distribution has
// no stdlib.
const std::filesystem::path& shipped_std_root();

// The text of a shipped std file (`relative` under stdlib/, e.g.
// "std/string.agni"); empty when it is missing or unreadable. Diagnostics only
// (D779 hint): never a program input.
std::string shipped_std_text(std::string_view relative);
// D779 / sv-std3: the std modules holding sealed methods of built-in owners
// (StringView text methods, Slice / SliceMut views, `T?` optionals). An unknown
// method on such an owner while its module is unloaded gets the import hint
// when the module's source declares it.
inline constexpr std::array<std::string_view, 4> sealed_method_modules{
    "std.string", "std.slice", "std.option", "std.result"};

}  // namespace Agni

#endif  // AGNI_SRC_SOURCE_SHIPPED_STD_H_
