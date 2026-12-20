#include "support/fingerprint.h"

#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <fstream>
#include <ios>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "base/hash.h"

namespace crux {

namespace {
constexpr uint64_t fnv_seed_a = 14695981039346656037ull,
                   fnv_seed_b = 7809847782465536322ull;
void fnv_update(uint64_t& a, uint64_t& b, const char* data, size_t size) {
  for (size_t i = 0; i < size; ++i) {
    auto c = static_cast<unsigned char>(data[i]);
    a = (a ^ c) * 1099511628211ull;
    b = (b ^ c) * 14029467366897019727ull;
  }
}
}  // namespace
std::pair<uint64_t, uint64_t> fnv_pair(std::string_view text) {
  uint64_t a = fnv_seed_a, b = fnv_seed_b;
  fnv_update(a, b, text.data(), text.size());
  return {a, b};
}
std::string fingerprint(std::string_view text) {
  // BLAKE3 content fingerprint (D39): 64 lower-case hex digits, fixed width, so
  // concatenated fingerprints stay unambiguous.
  return HashHex(text);
}
std::expected<std::string, std::string> try_file_fingerprint(
    const std::filesystem::path& path) {
  // Streams the file, so artifacts of any size (large executables) can be
  // fingerprinted without a read limit; equals fingerprint() of the file's
  // bytes.
  std::ifstream in(path, std::ios::binary);
  if (!in) {
    return std::unexpected("cannot read " + path.string());
  }
  Hasher hasher;
  std::vector<char> buffer(size_t{1} << 16);
  while (in) {
    in.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
    hasher.Update(buffer.data(), static_cast<size_t>(in.gcount()));
  }
  if (in.bad()) {
    return std::unexpected("cannot read " + path.string());
  }
  return hasher.GetHexDigest();
}
std::string file_fingerprint(const std::filesystem::path& path) {
  auto result = try_file_fingerprint(path);
  if (!result) {
    throw std::runtime_error(result.error());
  }
  return std::move(*result);
}
std::string lock_fingerprint(const std::string& text) {
  // Unpadded legacy spelling, frozen by agni.lock format_version 1 package
  // ids/declarations.
  const auto [a, b] = fnv_pair(text);
  std::ostringstream s;
  s << std::hex << a << b;
  return s.str();
}

}  // namespace crux
