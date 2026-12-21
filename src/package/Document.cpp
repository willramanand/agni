#include "package/Document.hpp"

#include <cstddef>
#include <expected>
#include <filesystem>
#include <fstream>
#include <ios>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <tuple>
#include <utility>
#include <vector>

#include "package/Diagnostic.hpp"
#include "platform/Files.hpp"
#include "platform/InputLimits.hpp"
#include "support/ToolName.hpp"
#include "toml_include.hpp"

namespace Agni::project::internal {
namespace fs = std::filesystem;

std::string NormalizeLf(std::string_view value) {
  std::string out;
  out.reserve(value.size());
  for (size_t i = 0; i < value.size(); ++i) {
    if (value[i] == '\r') {
      if (i + 1 < value.size() && value[i + 1] == '\n') {
        continue;
      }
      out.push_back('\n');
    } else {
      out.push_back(value[i]);
    }
  }
  return out;
}

std::string FormatDocument(const toml::table& table) {
  std::ostringstream out;
  out << table;
  std::string rendered = NormalizeLf(out.str());
  if (rendered.empty() || rendered.back() != '\n') {
    rendered.push_back('\n');
  }
  return rendered;
}

std::expected<toml::table, Error> ReadDocument(const fs::path& path) {
  std::error_code ec;
  if (!fs::is_regular_file(path, ec) || ec) {
    return PackageError("PKG0002", "missing input: " + path.string() +
                                       "; prepare declared dependencies with " +
                                       std::string(k_ToolName) + " fetch");
  }
  // The limit is enforced on the bytes read, not the stat size, which can
  // understate a growing file or a /proc-style file that reports 0.
  auto input = ReadBounded(path, MetadataSizeLimit());
  if (input.m_Status == BoundedRead::Status::TooLarge) {
    return PackageError("PKG0001", "manifest/lock input exceeds " +
                                       MetadataSizeLimitText() + ": " +
                                       path.string());
  }
  if (input.m_Status != BoundedRead::Status::Ok) {
    return PackageError("PKG0002", "cannot read input: " + path.string());
  }
  auto parsed = TryParseToml(input.m_Text, path.string());
  if (!parsed) {
    return PackageError("PKG0001", "invalid TOML in " + path.string() + ": " +
                                       parsed.error().description);
  }
  return std::move(*parsed);
}

std::expected<std::string, Error> RequireString(const toml::table& table,
                                                const std::string& key) {
  auto value = table[key].value<std::string>();
  if (!value || value->empty()) {
    return PackageError("PKG0001", "required nonempty string: " + key);
  }
  return *value;
}

std::expected<void, Error> WritableMetadata(const fs::path& path) {
  std::error_code ec;
  const bool is_link = fs::is_symlink(path, ec);
  if (ec && ec != std::errc::no_such_file_or_directory) {
    return PackageError("PKG0003", "cannot inspect project metadata path: " +
                                       path.string());
  }
  ec.clear();
  const bool is_reg = fs::is_regular_file(path, ec);
  std::error_code count_ec;
  const auto links = is_reg && !ec ? fs::hard_link_count(path, count_ec) : 0;
  if (is_link || (is_reg && !count_ec && links > 1)) {
    return PackageError(
        "PKG0003",
        "linked project metadata requires an explicit manual update: " +
            path.string());
  }
  std::error_code exists_ec;
  if (fs::exists(path, exists_ec) && !exists_ec && !is_reg) {
    return PackageError("PKG0003",
                        "project metadata path is not a regular file: " +
                            path.string());
  }
  return {};
}

// Each changed file is written to `<name>.staged` beside its target and renamed
// over it, so an I/O failure never leaves a truncated file. Every file is
// staged before any is published: a failed write leaves all targets untouched
// and removes the staged copies. Files publish in the order given (callers put
// the lock before the manifest), each by an atomic rename.
std::expected<void, Error> WriteIfChanged(
    const std::vector<std::pair<fs::path, std::string>>& files) {
  // Only staging files this call created are listed, so cleanup never removes a
  // foreign entry.
  std::vector<std::pair<fs::path, fs::path>> staged;
  auto discard = [&](size_t from) {
    for (size_t i = from; i < staged.size(); ++i) {
      std::error_code ignored;
      fs::remove(staged[i].first, ignored);
    }
  };
  for (const auto& [path, value] : files) {
    if (auto ok = WritableMetadata(path); !ok) {
      discard(0);
      return ok;
    }
    // Reading one byte past the expected size is enough to tell whether the
    // file differs.
    const auto current = ReadBounded(path, value.size());
    if (current.m_Status == BoundedRead::Status::Ok && current.m_Text == value) {
      continue;
    }
    // A rename would replace a read-only file the in-place writer refused;
    // keep refusing.
    std::error_code exists_ec;
    if (fs::exists(path, exists_ec) && !exists_ec &&
        !std::ofstream(path, std::ios::binary | std::ios::app)) {
      discard(0);
      return PackageError("", "cannot write " + path.string());
    }
    auto temporary = path;
    temporary += ".staged";
    if (auto ok = TryStageFile(temporary, value, path); !ok) {
      discard(0);
      return PackageError("", ok.error());
    }
    staged.emplace_back(temporary, path);
  }
  for (size_t i = 0; i < staged.size(); ++i) {
    if (auto ok = TryPublishFile(staged[i].first, staged[i].second); !ok) {
      discard(i + 1);
      if (i == 0) {
        return PackageError("", ok.error());
      }
      // Earlier files are already replaced; say which, so the pair can be
      // repaired.
      std::string replaced;
      for (size_t j = 0; j < i; ++j) {
        replaced += (j ? ", " : "") + staged[j].second.string();
      }
      return PackageError("", ok.error() + "; already replaced: " + replaced +
                                  " (run `" + std::string(k_ToolName) +
                                  " fetch` to re-resolve the lock)");
    }
  }
  return {};
}

std::expected<void, Error> WriteIfChanged(const fs::path& path,
                                          const std::string& value) {
  return WriteIfChanged({{path, value}});
}

// Current manifest / lock: refuse to write what the next read would refuse.
std::expected<void, Error> CheckMetadataSize(const fs::path& path,
                                             const std::string& value) {
  if (value.size() > MetadataSizeLimit()) {
    return PackageError("PKG0001", "generated metadata (" +
                                       std::to_string(value.size()) +
                                       " bytes) exceeds " +
                                       MetadataSizeLimitText() +
                                       "; nothing was written: " +
                                       path.string());
  }
  return {};
}

std::expected<void, Error> WriteMetadata(const fs::path& path,
                                         const std::string& value) {
  if (auto ok = CheckMetadataSize(path, value); !ok) {
    return ok;
  }
  return WriteIfChanged(path, value);
}

}  // namespace Agni::project::internal
