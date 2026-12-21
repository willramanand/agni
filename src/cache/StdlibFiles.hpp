#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>

#include "base/Digest.hpp"

namespace Agni::StdlibInternal
{

auto UniqueTempSuffix() -> std::string;
// Streams a regular file (without following links) up to `limit` bytes,
// computing unkeyed BLAKE3, optionally a keyed `product_digest`, and optionally
// writing the exact streamed bytes to `copy_to` (an exclusively created staged
// file) in a single pass — eliminating any verify-then-copy TOCTOU. Returns
// nullopt if non-regular, unreadable, larger than `limit`, or write fails.
struct DualHash
{
    uint64_t m_Size = 0;
    Digest m_Raw{};
    Digest m_Product{};
};

auto StreamRegularFile(const std::filesystem::path& file, uint64_t limit, const Digest* productSecret,
                       const std::filesystem::path* copyTo = nullptr, uint64_t* bytesStreamed = nullptr)
    -> std::optional<DualHash>;
auto HashRegularFile(const std::filesystem::path& file, uint64_t limit, const Digest* productSecret)
    -> std::optional<DualHash>;
auto AtomicPublishBestEffort(const std::filesystem::path& staged, const std::filesystem::path& destination) -> bool;
auto WriteAndPublishBestEffort(const std::filesystem::path& destination, const std::string& content) -> bool;
void TouchMtimeBestEffort(const std::filesystem::path& file);
auto ReadRegularFileBounded(const std::filesystem::path& file, size_t limit) -> std::optional<std::string>;

} // namespace Agni::StdlibInternal
