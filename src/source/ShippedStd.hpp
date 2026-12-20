#pragma once

#include <array>
#include <filesystem>
#include <string>
#include <string_view>

namespace Agni
{

// Canonical stdlib directory of this executable. Empty if the distribution has
// no stdlib.
auto ShippedStdRoot() -> const std::filesystem::path&;

// The text of a shipped std file (`relative` under stdlib/, e.g.
// "std/string.agni"); empty when it is missing or unreadable. Diagnostics only
// (D779 hint): never a program input.
auto ShippedStdText(std::string_view relative) -> std::string;
// D779 / sv-std3: the std modules holding sealed methods of built-in owners
// (StringView text methods, Slice / SliceMut views, `T?` optionals). An unknown
// method on such an owner while its module is unloaded gets the import hint
// when the module's source declares it.
inline constexpr std::array<std::string_view, 4> k_SealedMethodModules{"std.string", "std.slice", "std.option",
                                                                       "std.result"};

} // namespace Agni
