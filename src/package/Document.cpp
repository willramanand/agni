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
#include "TomlInclude.hpp"

namespace Agni::Project::Internal
{
namespace Fs = std::filesystem;

auto NormalizeLf(std::string_view value) -> std::string
{
    std::string out;
    out.reserve(value.size());
    for (size_t i = 0; i < value.size(); ++i)
    {
        if (value[i] == '\r')
        {
            if (i + 1 < value.size() && value[i + 1] == '\n')
            {
                continue;
            }
            out.push_back('\n');
        }
        else
        {
            out.push_back(value[i]);
        }
    }
    return out;
}

auto FormatDocument(const toml::table& table) -> std::string
{
    std::ostringstream out;
    out << table;
    std::string rendered = NormalizeLf(out.str());
    if (rendered.empty() || rendered.back() != '\n')
    {
        rendered.push_back('\n');
    }
    return rendered;
}

auto ReadDocument(const Fs::path& path) -> std::expected<toml::table, Error>
{
    std::error_code ec;
    if (!Fs::is_regular_file(path, ec) || ec)
    {
        return PackageError("PKG0002", "missing input: " + path.string() + "; prepare declared dependencies with " +
                                           std::string(k_ToolName) + " fetch");
    }
    // The limit is enforced on the bytes read, not the stat size, which can
    // understate a growing file or a /proc-style file that reports 0.
    const auto k_Input = ReadBounded(path, MetadataSizeLimit());
    if (k_Input.m_Status == BoundedRead::Status::TooLarge)
    {
        return PackageError("PKG0001", "manifest/lock input exceeds " + MetadataSizeLimitText() + ": " + path.string());
    }
    if (k_Input.m_Status != BoundedRead::Status::Ok)
    {
        return PackageError("PKG0002", "cannot read input: " + path.string());
    }
    auto parsed = TryParseToml(k_Input.m_Text, path.string());
    if (!parsed)
    {
        return PackageError("PKG0001", "invalid TOML in " + path.string() + ": " + parsed.error().m_Description);
    }
    return std::move(*parsed);
}

auto RequireString(const toml::table& table, const std::string& key) -> std::expected<std::string, Error>
{
    auto value = table[key].value<std::string>();
    if (!value || value->empty())
    {
        return PackageError("PKG0001", "required nonempty string: " + key);
    }
    return *value;
}

auto WritableMetadata(const Fs::path& path) -> std::expected<void, Error>
{
    std::error_code ec;
    const bool k_IsLink = Fs::is_symlink(path, ec);
    if (ec && ec != std::errc::no_such_file_or_directory)
    {
        return PackageError("PKG0003", "cannot inspect project metadata path: " + path.string());
    }
    ec.clear();
    const bool k_IsReg = Fs::is_regular_file(path, ec);
    std::error_code countEc;
    const auto k_Links = k_IsReg && !ec ? Fs::hard_link_count(path, countEc) : 0;
    if (k_IsLink || (k_IsReg && !countEc && k_Links > 1))
    {
        return PackageError("PKG0003", "linked project metadata requires an explicit manual update: " + path.string());
    }
    std::error_code existsEc;
    if (Fs::exists(path, existsEc) && !existsEc && !k_IsReg)
    {
        return PackageError("PKG0003", "project metadata path is not a regular file: " + path.string());
    }
    return {};
}

// Each changed file is written to `<name>.staged` beside its target and renamed
// over it, so an I/O failure never leaves a truncated file. Every file is
// staged before any is published: a failed write leaves all targets untouched
// and removes the staged copies. Files publish in the order given (callers put
// the lock before the manifest), each by an atomic rename.
auto WriteIfChanged(const std::vector<std::pair<Fs::path, std::string>>& files) -> std::expected<void, Error>
{
    // Only staging files this call created are listed, so cleanup never removes a
    // foreign entry.
    std::vector<std::pair<Fs::path, Fs::path>> staged;
    const auto k_Discard = [&](size_t from)
    {
        for (size_t i = from; i < staged.size(); ++i)
        {
            std::error_code ignored;
            Fs::remove(staged[i].first, ignored);
        }
    };
    for (const auto& [k_Path, k_Value] : files)
    {
        if (auto ok = WritableMetadata(k_Path); !ok)
        {
            k_Discard(0);
            return ok;
        }
        // Reading one byte past the expected size is enough to tell whether the
        // file differs.
        const auto k_Current = ReadBounded(k_Path, k_Value.size());
        if (k_Current.m_Status == BoundedRead::Status::Ok && k_Current.m_Text == k_Value)
        {
            continue;
        }
        // A rename would replace a read-only file the in-place writer refused;
        // keep refusing.
        std::error_code existsEc;
        if (Fs::exists(k_Path, existsEc) && !existsEc &&
            !std::ofstream(k_Path, static_cast<std::ios::openmode>(static_cast<unsigned>(std::ios::binary) |
                                                                   static_cast<unsigned>(std::ios::app))))
        {
            k_Discard(0);
            return PackageError("", "cannot write " + k_Path.string());
        }
        auto temporary = k_Path;
        temporary += ".staged";
        if (auto ok = TryStageFile(temporary, k_Value, k_Path); !ok)
        {
            k_Discard(0);
            return PackageError("", ok.error());
        }
        staged.emplace_back(temporary, k_Path);
    }
    for (size_t i = 0; i < staged.size(); ++i)
    {
        if (auto ok = TryPublishFile(staged[i].first, staged[i].second); !ok)
        {
            k_Discard(i + 1);
            if (i == 0)
            {
                return PackageError("", ok.error());
            }
            // Earlier files are already replaced; say which, so the pair can be
            // repaired.
            std::string replaced;
            for (size_t j = 0; j < i; ++j)
            {
                replaced += (j ? ", " : "") + staged[j].second.string();
            }
            return PackageError("", ok.error() + "; already replaced: " + replaced + " (run `" +
                                        std::string(k_ToolName) + " fetch` to re-resolve the lock)");
        }
    }
    return {};
}

auto WriteIfChanged(const Fs::path& path, const std::string& value) -> std::expected<void, Error>
{
    return WriteIfChanged({{path, value}});
}

// Current manifest / lock: refuse to write what the next read would refuse.
auto CheckMetadataSize(const Fs::path& path, const std::string& value) -> std::expected<void, Error>
{
    if (value.size() > MetadataSizeLimit())
    {
        return PackageError("PKG0001", "generated metadata (" + std::to_string(value.size()) + " bytes) exceeds " +
                                           MetadataSizeLimitText() + "; nothing was written: " + path.string());
    }
    return {};
}

auto WriteMetadata(const Fs::path& path, const std::string& value) -> std::expected<void, Error>
{
    if (auto ok = CheckMetadataSize(path, value); !ok)
    {
        return ok;
    }
    return WriteIfChanged(path, value);
}

} // namespace Agni::Project::Internal
