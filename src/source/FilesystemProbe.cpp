#include "source/FilesystemProbe.hpp"

#include <algorithm>
#include <climits>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "base/Hash.hpp"
#include "source/InputProbe.hpp"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>  // IWYU pragma: keep
#endif

namespace Agni {
namespace fs = std::filesystem;

namespace {
#ifdef _WIN32
// Losslessly encodes Windows UTF-16 code units (including unpaired surrogates)
// as WTF-8: identical to UTF-8 for valid Unicode and distinct for lone
// surrogates, so hashing/diagnostics never collide or abort.
std::string EncodeWtf8(std::wstring_view native) {
  std::string out;
  out.reserve(native.size());
  for (size_t i = 0; i < native.size(); ++i) {
    const uint32_t unit = static_cast<uint16_t>(native[i]);
    if (unit < 0x80) {
      out.push_back(static_cast<char>(unit));
    } else if (unit < 0x800) {
      out.push_back(static_cast<char>(0xC0u | (unit >> 6)));
      out.push_back(static_cast<char>(0x80u | (unit & 0x3Fu)));
    } else if (unit >= 0xD800 && unit <= 0xDBFF && i + 1 < native.size()) {
      const uint32_t low = static_cast<uint16_t>(native[i + 1]);
      if (low >= 0xDC00 && low <= 0xDFFF) {
        const uint32_t cp =
            0x10000u + (((unit - 0xD800u) << 10) | (low - 0xDC00u));
        out.push_back(static_cast<char>(0xF0u | (cp >> 18)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 12) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
        ++i;
      } else {
        out.push_back(static_cast<char>(0xE0u | (unit >> 12)));
        out.push_back(static_cast<char>(0x80u | ((unit >> 6) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (unit & 0x3Fu)));
      }
    } else {
      out.push_back(static_cast<char>(0xE0u | (unit >> 12)));
      out.push_back(static_cast<char>(0x80u | ((unit >> 6) & 0x3Fu)));
      out.push_back(static_cast<char>(0x80u | (unit & 0x3Fu)));
    }
  }
  return out;
}
#endif

std::string NativePathBytes(const fs::path& path) {
#ifdef _WIN32
  return EncodeWtf8(path.native());
#else
  return path.native();
#endif
}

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
  return std::string(path.native());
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
  return fs::path(std::string(bytes));
#endif
}
}  // namespace

std::string ProbePathBytes(const fs::path& path) {
  return NativePathBytes(path);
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
    std::string key = NativePathBytes(it->path().filename());
    key.push_back('\0');
    key.push_back(tag);
    items.push_back(std::move(key));
  }
  if (ec) {
    return "!";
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

}  // namespace Agni
