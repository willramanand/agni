#include "source/filesystem_probe.h"

#include <algorithm>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "base/hash.h"
#include "source/input_probe.h"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>  // IWYU pragma: keep
#endif

namespace crux {
namespace fs = std::filesystem;

namespace {
#ifndef _WIN32
bool IsValidUtf8(std::string_view bytes) noexcept {
  size_t i = 0;
  while (i < bytes.size()) {
    const unsigned char b0 = static_cast<unsigned char>(bytes[i]);
    if (b0 < 0x80) {
      ++i;
      continue;
    }
    const auto is_cont = [&](size_t idx) noexcept {
      return idx < bytes.size() &&
             (static_cast<unsigned char>(bytes[idx]) & 0xC0) == 0x80;
    };
    if (b0 >= 0xC2 && b0 <= 0xDF) {
      if (!is_cont(i + 1)) {
        return false;
      }
      i += 2;
    } else if (b0 == 0xE0) {
      if (i + 2 >= bytes.size()) {
        return false;
      }
      const unsigned char b1 = static_cast<unsigned char>(bytes[i + 1]);
      if (b1 < 0xA0 || b1 > 0xBF || !is_cont(i + 2)) {
        return false;
      }
      i += 3;
    } else if ((b0 >= 0xE1 && b0 <= 0xEC) || (b0 >= 0xEE && b0 <= 0xEF)) {
      if (!is_cont(i + 1) || !is_cont(i + 2)) {
        return false;
      }
      i += 3;
    } else if (b0 == 0xED) {
      if (i + 2 >= bytes.size()) {
        return false;
      }
      const unsigned char b1 = static_cast<unsigned char>(bytes[i + 1]);
      if (b1 < 0x80 || b1 > 0x9F || !is_cont(i + 2)) {
        return false;
      }
      i += 3;
    } else if (b0 == 0xF0) {
      if (i + 3 >= bytes.size()) {
        return false;
      }
      const unsigned char b1 = static_cast<unsigned char>(bytes[i + 1]);
      if (b1 < 0x90 || b1 > 0xBF || !is_cont(i + 2) || !is_cont(i + 3)) {
        return false;
      }
      i += 4;
    } else if (b0 >= 0xF1 && b0 <= 0xF3) {
      if (!is_cont(i + 1) || !is_cont(i + 2) || !is_cont(i + 3)) {
        return false;
      }
      i += 4;
    } else if (b0 == 0xF4) {
      if (i + 3 >= bytes.size()) {
        return false;
      }
      const unsigned char b1 = static_cast<unsigned char>(bytes[i + 1]);
      if (b1 < 0x80 || b1 > 0x8F || !is_cont(i + 2) || !is_cont(i + 3)) {
        return false;
      }
      i += 4;
    } else {
      return false;
    }
  }
  return true;
}
#endif

std::optional<std::string> TryProbePathBytes(const fs::path& path) {
#ifdef _WIN32
  const auto& native = path.native();
  if (native.empty()) {
    return std::string{};
  }
  if (native.size() > static_cast<size_t>(INT_MAX)) {
    return std::nullopt;
  }
  const int src_len = static_cast<int>(native.size());
  const int needed = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS,
                                         native.data(), src_len, nullptr, 0,
                                         nullptr, nullptr);
  if (needed <= 0) {
    return std::nullopt;
  }
  std::string out(static_cast<size_t>(needed), '\0');
  const int written = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS,
                                          native.data(), src_len, out.data(),
                                          needed, nullptr, nullptr);
  if (written != needed) {
    return std::nullopt;
  }
  return out;
#else
  const auto& native = path.native();
  if (!IsValidUtf8(native)) {
    return std::nullopt;
  }
  return std::string(native);
#endif
}

std::optional<fs::path> TryDecodeProbePath(std::string_view bytes) {
  if (bytes.empty()) {
    return fs::path{};
  }
#ifdef _WIN32
  if (bytes.size() > static_cast<size_t>(INT_MAX)) {
    return std::nullopt;
  }
  const int src_len = static_cast<int>(bytes.size());
  const int needed = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS,
                                         bytes.data(), src_len, nullptr, 0);
  if (needed <= 0) {
    return std::nullopt;
  }
  std::wstring wide(static_cast<size_t>(needed), L'\0');
  const int written = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS,
                                          bytes.data(), src_len, wide.data(),
                                          needed);
  if (written != needed) {
    return std::nullopt;
  }
  return fs::path(std::move(wide));
#else
  if (!IsValidUtf8(bytes)) {
    return std::nullopt;
  }
  return fs::path(std::string(bytes));
#endif
}
}  // namespace

std::string ProbePathBytes(const fs::path& path) {
  auto bytes = TryProbePathBytes(path);
  if (!bytes) {
    std::fputs("fatal error: path cannot be represented as valid UTF-8\n",
               stderr);
    std::fflush(stderr);
    std::abort();
  }
  return *std::move(bytes);
}
std::string DirectoryListingProbe(const fs::path& dir) {
  std::error_code ec;
  fs::directory_iterator it(dir, ec);
  if (ec) {
    return "!";
  }
  std::vector<std::string> items;
  for (; it != fs::directory_iterator(); it.increment(ec)) {
    if (ec) {
      return "!";
    }
    std::error_code st_ec;
    const auto st = it->symlink_status(st_ec);
    char tag = 'o';
    if (!st_ec) {
      if (fs::is_symlink(st)) {
        tag = 's';
      } else if (fs::is_directory(st)) {
        tag = 'd';
      } else if (fs::is_regular_file(st)) {
        tag = 'f';
      }
    }
    auto name = TryProbePathBytes(it->path().filename());
    if (!name) {
      return "#";
    }
    std::string key = std::move(*name);
    key.push_back('\0');
    key.push_back(tag);
    items.push_back(std::move(key));
  }
  if (items.empty()) {
    return "!empty";
  }
  std::sort(items.begin(), items.end());
  Hasher hasher;
  for (const auto& item : items) {
    hasher.UpdateField(item);
  }
  return hasher.GetHexDigest();
}
namespace {
bool PathExactCase(const fs::path& path) {
  const auto fname = path.filename();
  if (fname.empty() || fname == "." || fname == "..") {
    return true;
  }
#ifdef _WIN32
  const auto& native = fname.native();
  if (native.find_first_of(L"*?") == std::wstring::npos) {
    WIN32_FIND_DATAW data{};
    const HANDLE handle = FindFirstFileW(path.c_str(), &data);
    if (handle != INVALID_HANDLE_VALUE) {
      FindClose(handle);
      return std::wstring_view(data.cFileName) == native;
    }
    const DWORD err = GetLastError();
    if (err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND) {
      return false;
    }
    return true;
  }
#endif
  const auto parent = path.parent_path();
  if (parent.empty()) {
    return true;
  }
  std::error_code dir_err;
  fs::directory_iterator it(parent, dir_err);
  for (const fs::directory_iterator end; !dir_err && it != end;
       it.increment(dir_err)) {
    if (it->path().filename() == fname) {
      return true;
    }
  }
  return static_cast<bool>(dir_err);
}
}  // namespace

std::string EvaluateProbe(const InputProbe& probe) {
  // A path the host cannot represent returns "#" (never equal to a recorded
  // result: "0", "1", "!" or an absolute path).
  const auto path = TryDecodeProbePath(probe.path);
  if (!path) {
    return "#";
  }
  std::error_code error;
  const auto flag = [&](bool value) {
    return error ? std::string("!") : value ? "1" : "0";
  };
  switch (probe.kind) {
    case InputProbe::Exists: {
      const bool value = fs::exists(*path, error);
      if (error) {
        return "!";
      }
      return flag(value && PathExactCase(*path));
    }
    case InputProbe::Regular: {
      const bool value = fs::is_regular_file(*path, error);
      return flag(value);
    }
    case InputProbe::Directory: {
      const bool value = fs::is_directory(*path, error);
      return flag(value);
    }
    case InputProbe::Canonical: {
      const auto value = fs::canonical(*path, error);
      if (error) {
        return "!";
      }
      auto bytes = TryProbePathBytes(value);
      return bytes ? std::move(*bytes) : "#";
    }
    case InputProbe::WeaklyCanonical: {
      const auto value = fs::weakly_canonical(*path, error);
      if (error) {
        return "!";
      }
      auto bytes = TryProbePathBytes(value);
      return bytes ? std::move(*bytes) : "#";
    }
    case InputProbe::Equivalent: {
      const auto other = TryDecodeProbePath(probe.other);
      if (!other) {
        return "#";
      }
      const bool value = fs::equivalent(*path, *other, error);
      return flag(value);
    }
    case InputProbe::DirListing: {
      return DirectoryListingProbe(*path);
    }
  }
  return "!";
}

}  // namespace crux
