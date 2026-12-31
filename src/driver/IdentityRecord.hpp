#pragma once

#include <cstdint>
#include <string_view>

namespace Agni
{
// One immutable identity across the file driver, project builds and daemon
// protocol. Only the defining translation unit needs the generated header.
extern const char k_CompilerBuildId[];
// Version tag for canonical length-delimited cache/noop/daemon identity records.
inline constexpr std::uint32_t k_IdentityRecordSchemaVersion = 2;
auto BuildIdentityRecordTag() noexcept -> std::string_view;
} // namespace Agni
