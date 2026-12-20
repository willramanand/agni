#include "cache/products.h"

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string_view>

#include "base/digest.h"
#include "cache/product_stream.h"
#include "hash.hpp"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>  // IWYU pragma: keep

#include <memory>
#else
#include <array>
#include <cstddef>
#include <fstream>
#include <ios>
#include <system_error>
#endif

namespace crux {

namespace fs = std::filesystem;

namespace cache_internal {

std::optional<Streamed> stream_file(Hasher& hasher, const fs::path& file,
                                    uint64_t limit, Hasher* also,
                                    uint64_t* bytes_streamed) {
#ifdef _WIN32
  // P2 b1: one handle per file (open without following a link, attribute-tag
  // query, reads in up to 1 MiB blocks) instead of a status call plus an
  // ifstream: Windows file-system calls serialize across threads, and the 1M
  // store check opens ~2000 objects. Same share mode as the ifstream (no
  // FILE_SHARE_DELETE: a concurrent replace waits, as before).
  const HANDLE handle = CreateFileW(
      file.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
      OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_SEQUENTIAL_SCAN,
      nullptr);
  if (handle == INVALID_HANDLE_VALUE) {
    return std::nullopt;
  }
  struct Closer {
    HANDLE handle;
    explicit Closer(HANDLE h) : handle(h) {}
    Closer(const Closer&) = delete;
    Closer& operator=(const Closer&) = delete;
    ~Closer() { CloseHandle(handle); }
  } closer{handle};
  // symlink_status's "regular file": not a directory, not a name-surrogate
  // reparse point.
  FILE_ATTRIBUTE_TAG_INFO tag{};
  if (!GetFileInformationByHandleEx(handle, FileAttributeTagInfo, &tag,
                                    sizeof tag) ||
      (tag.FileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0 ||
      ((tag.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0 &&
       IsReparseTagNameSurrogate(tag.ReparseTag))) {
    return std::nullopt;
  }
  // One block per thread, reused: a fresh 1 MiB allocation per file is a fresh
  // mapping (page faults + zeroing) on Windows' heap.
  constexpr DWORD block = DWORD{1} << 20;
  thread_local const std::unique_ptr<char[]> buffer(new char[block]);
  Streamed streamed;
  while (streamed.size < limit) {
    const auto want =
        static_cast<DWORD>(std::min<uint64_t>(block, limit - streamed.size));
    DWORD got = 0;
    if (!ReadFile(handle, buffer.get(), want, &got, nullptr)) {
      return std::nullopt;
    }
    if (got == 0) {
      break;
    }
    streamed.size += got;
    if (bytes_streamed) {
      *bytes_streamed += got;
    }
    hasher.update(buffer.get(), got);
    if (also) {
      also->update(buffer.get(), got);
    }
  }
  if (streamed.size == limit) {
    char extra = 0;
    DWORD got = 0;
    if (!ReadFile(handle, &extra, 1, &got, nullptr)) {
      return std::nullopt;
    }
    streamed.more = got == 1;
  }
  return streamed;
#else
  std::error_code error;
  if (!fs::is_regular_file(fs::symlink_status(file, error)) || error) {
    return std::nullopt;
  }
  std::ifstream in(file, std::ios::binary);
  if (!in) {
    return std::nullopt;
  }
  std::array<char, 65536> buffer{};
  Streamed streamed;
  while (in && streamed.size < limit) {
    const auto want = std::min<uint64_t>(buffer.size(), limit - streamed.size);
    in.read(buffer.data(), static_cast<std::streamsize>(want));
    const auto got = static_cast<uint64_t>(in.gcount());
    if (got == 0) {
      break;
    }
    streamed.size += got;
    if (bytes_streamed) {
      *bytes_streamed += got;
    }
    hasher.update(buffer.data(), static_cast<size_t>(got));
    if (also) {
      also->update(buffer.data(), static_cast<size_t>(got));
    }
  }
  if (in.bad()) {
    return std::nullopt;
  }
  if (in && streamed.size == limit) {
    char extra = 0;
    streamed.more = static_cast<bool>(in.read(&extra, 1)) && in.gcount() == 1;
  }
  return streamed;
#endif
}

}  // namespace cache_internal

using cache_internal::stream_file;

Digest product_digest(const Digest& secret, std::string_view bytes) {
  Hasher hasher(secret);
  hasher.update("crux-file-1\n").update(bytes);
  return hasher.digest();
}
std::optional<FileDigest> file_product_digest(const Digest& secret,
                                              const fs::path& file,
                                              uint64_t limit) {
  Hasher hasher(secret);
  hasher.update("crux-file-1\n");
  const auto streamed = stream_file(hasher, file, limit);
  if (!streamed || streamed->more) {
    return std::nullopt;
  }
  return FileDigest{hasher.digest(), streamed->size};
}

}  // namespace crux
