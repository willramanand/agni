#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "base/Digest.hpp"
#include "cache/InputManifest.hpp"
#include "source/InputProbe.hpp"

namespace Agni
{

struct CheckManifest
{
    Digest m_Context{};               // keyed BLAKE3 of check context fields ("agni-check-context-1")
    Digest m_Policy{};                // keyed BLAKE3 of semantic/warning/lint policy fields
    bool m_CompleteSuccess = false;   // must be true on valid exact-success record
    std::vector<InputFile> m_Files;   // sorted by m_Path, distinct, entry included
    std::vector<InputProbe> m_Probes; // lookup probes in deterministic order
    auto operator==(const CheckManifest&) const -> bool = default;
};

inline constexpr uint32_t k_CheckManifestVersion = 1;

auto CheckManifestSizeBound() -> size_t;
auto CheckContextDigest(const Digest& secret, const std::vector<std::string>& fields) -> Digest;
auto CheckPolicyDigest(const Digest& secret, const std::vector<std::string>& fields) -> Digest;
auto FormatCheckManifest(const Digest& secret, const CheckManifest& manifest, size_t maxBytes)
    -> std::optional<std::string>;
auto ParseCheckManifest(const Digest& secret, std::string_view bytes, size_t maxBytes) -> std::optional<CheckManifest>;
auto ReadCheckManifest(const Digest& secret, const std::filesystem::path& file, size_t maxBytes)
    -> std::optional<CheckManifest>;

} // namespace Agni
