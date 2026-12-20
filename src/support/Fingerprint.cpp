#include "support/Fingerprint.hpp"

#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <fstream>
#include <ios>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "base/Hash.hpp"

namespace Agni
{

namespace
{
constexpr uint64_t k_FnvSeedA = 14695981039346656037ull, k_FnvSeedB = 7809847782465536322ull;
void FnvUpdate(uint64_t& a, uint64_t& b, const char* data, size_t size)
{
    for (size_t i = 0; i < size; ++i)
    {
        const auto k_C = static_cast<unsigned char>(data[i]);
        a = (a ^ k_C) * 1099511628211ull;
        b = (b ^ k_C) * 14029467366897019727ull;
    }
}
} // namespace
auto FnvPair(std::string_view text) -> std::pair<uint64_t, uint64_t>
{
    uint64_t a = k_FnvSeedA;
    uint64_t b = k_FnvSeedB;
    FnvUpdate(a, b, text.data(), text.size());
    return {a, b};
}
auto Fingerprint(std::string_view text) -> std::string
{
    // BLAKE3 content fingerprint (D39): 64 lower-case hex digits, fixed width, so
    // concatenated fingerprints stay unambiguous.
    return HashHex(text);
}
auto TryFileFingerprint(const std::filesystem::path& path) -> std::expected<std::string, std::string>
{
    // Streams the file, so artifacts of any size (large executables) can be
    // fingerprinted without a read limit; equals fingerprint() of the file's
    // bytes.
    std::ifstream in(path, std::ios::binary);
    if (!in)
    {
        return std::unexpected("cannot read " + path.string());
    }
    Hasher hasher;
    std::vector<char> buffer(size_t{1} << 16u);
    while (in)
    {
        in.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
        hasher.Update(buffer.data(), static_cast<size_t>(in.gcount()));
    }
    if (in.bad())
    {
        return std::unexpected("cannot read " + path.string());
    }
    return hasher.GetHexDigest();
}
auto LockFingerprint(const std::string& text) -> std::string
{
    // Unpadded legacy spelling, frozen by agni.lock format_version 1 package
    // ids/declarations.
    const auto [k_A, k_B] = FnvPair(text);
    std::ostringstream s;
    s << std::hex << k_A << k_B;
    return s.str();
}

} // namespace Agni
