#include "source/filesystem_probe.h"

#include <algorithm>
#include <exception>
#include <filesystem>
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

std::string ProbePathBytes(const fs::path& path) {
  const auto text = path.u8string();
  return {reinterpret_cast<const char*>(text.data()), text.size()};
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
    std::string key = ProbePathBytes(it->path().filename());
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
  try {
    const fs::path path(
        std::u8string(reinterpret_cast<const char8_t*>(probe.path.data()),
                      probe.path.size()));
    std::error_code error;
    const auto flag = [&](bool value) {
      return error ? std::string("!") : value ? "1" : "0";
    };
    switch (probe.kind) {
      case InputProbe::Exists: {
        const bool value = fs::exists(path, error);
        if (error) {
          return "!";
        }
        return flag(value && PathExactCase(path));
      }
      case InputProbe::Regular: {
        const bool value = fs::is_regular_file(path, error);
        return flag(value);
      }
      case InputProbe::Directory: {
        const bool value = fs::is_directory(path, error);
        return flag(value);
      }
      case InputProbe::Canonical: {
        const auto value = fs::canonical(path, error);
        return error ? "!" : ProbePathBytes(value);
      }
      case InputProbe::WeaklyCanonical: {
        const auto value = fs::weakly_canonical(path, error);
        return error ? "!" : ProbePathBytes(value);
      }
      case InputProbe::Equivalent: {
        const fs::path other(
            std::u8string(reinterpret_cast<const char8_t*>(probe.other.data()),
                          probe.other.size()));
        const bool value = fs::equivalent(path, other, error);
        return flag(value);
      }
      case InputProbe::DirListing: {
        return DirectoryListingProbe(path);
      }
    }
  } catch (const std::exception&) {
    // A path the host cannot represent: never equal to a recorded result ("0",
    // "1", "!" or an absolute path).
    return "#";
  }
  return "!";
}

}  // namespace crux
