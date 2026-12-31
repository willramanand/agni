#include "lsp/storage/IndexStorage.hpp"

#include <algorithm>
#include <cstdint>
#include <system_error>
#include <vector>

#include "base/Cancellation.hpp"
#include "base/Hash.hpp"
#include "cache/Files.hpp"
#include "cache/KeyFile.hpp"
#include "platform/CacheLocation.hpp"
#include "platform/Environment.hpp"
#include "platform/Files.hpp"

namespace Agni::Lsp
{
namespace
{
namespace Fs = std::filesystem;
constexpr std::string_view k_Label = "LSP workspace index";
} // namespace
auto IndexStorage::Ready() -> bool
{
    if (m_Initialized)
    {
        return m_Enabled;
    }
    m_Initialized = true;
    const auto k_Custom = TryEnvironmentValue("AGNI_LSP_INDEX_DIR");
    if (!k_Custom)
    {
        return false;
    }
    if (*k_Custom && !(**k_Custom).empty())
    {
        m_Directory = **k_Custom;
        if (!m_Directory.is_absolute())
        {
            return false;
        }
    }
    else
    {
        const auto k_Key = TryCacheSecretPath();
        if (!k_Key)
        {
            return false;
        }
        m_Directory = k_Key->parent_path() / "lsp-index";
    }
    if (m_Checked)
    {
        m_Directory /= "checked";
    }
    const auto k_Secret = LoadOrCreateCacheSecret();
    if (!k_Secret)
    {
        return false;
    }
    m_Secret = *k_Secret;
    m_Enabled = true;
    return true;
}
auto IndexStorage::Tag(std::string_view slot, std::string_view bytes) const -> std::string
{
    Hasher hash(m_Secret);
    hash.UpdateField(m_Checked ? "agni-lsp-checked-v1" : "agni-lsp-workspace-v1");
    hash.UpdateField(slot);
    hash.UpdateField(bytes);
    return hash.GetHexDigest();
}
auto IndexStorage::Read(const std::string& slot) -> std::optional<std::string>
{
    if (!Ready())
    {
        return std::nullopt;
    }
    constexpr size_t k_TagSize = 2 * k_HashSize;
    auto file = ReadRegularCacheFile(m_Directory / ("agni-ws-" + slot + ".index"), k_Label, k_MaxRecord + k_TagSize);
    if (!file || file->size() < k_TagSize)
    {
        return std::nullopt;
    }
    const std::string_view k_View(*file);
    if (k_View.substr(0, k_TagSize) != Tag(slot, k_View.substr(k_TagSize)))
    {
        return std::nullopt;
    }
    file->erase(0, k_TagSize);
    return file;
}
auto IndexStorage::Write(const std::string& slot, std::string_view bytes) -> bool
{
    if (!Ready() || bytes.size() > k_MaxRecord)
    {
        return false;
    }
    auto record = Tag(slot, bytes);
    record.append(bytes);
    const bool k_Ok = WriteRegularCacheFile(m_Directory, "agni-ws-" + slot + ".index", k_Label, record);
    m_Wrote = m_Wrote || k_Ok;
    return k_Ok;
}

// Best-effort, oldest first. Only our regular cache files are candidates.
// Races with another server can at worst evict a reusable result.
void IndexStorage::Trim()
{
    if (!m_Wrote || PollCancellationNonThrowing())
    {
        return;
    }
    m_Wrote = false;
    constexpr uintmax_t k_Budget = uintmax_t{512} << 20U;
    struct Record
    {
        Fs::file_time_type m_Time;
        Fs::path m_Path;
        uintmax_t m_Size;
    };
    std::vector<Record> files;
    uintmax_t total = 0;
    std::error_code error;
    Fs::directory_iterator at(m_Directory, error);
    for (const Fs::directory_iterator k_End; !error && at != k_End; at.increment(error))
    {
        if (PollCancellationNonThrowing())
        {
            return;
        }
        const auto k_Name = at->path().filename().generic_u8string();
        if (k_Name.size() != 8 + 64 + 6 || !k_Name.starts_with(u8"agni-ws-") || !k_Name.ends_with(u8".index") ||
            k_Name.substr(8, 64).find_first_not_of(u8"0123456789abcdef") != std::u8string::npos)
        {
            continue;
        }
        std::error_code ec;
        if (!Fs::is_regular_file(at->symlink_status(ec)) || ec)
        {
            continue;
        }
        const auto k_Size = at->file_size(ec);
        if (ec)
        {
            continue;
        }
        const auto k_Time = at->last_write_time(ec);
        if (!ec)
        {
            total += k_Size;
            files.push_back({k_Time, at->path(), k_Size});
        }
    }
    if (total <= k_Budget)
    {
        return;
    }
    std::sort(files.begin(), files.end(),
              [](const Record& a, const Record& b)
              {
                  return a.m_Time < b.m_Time;
              });
    for (const auto& file : files)
    {
        if (total <= k_Budget || PollCancellationNonThrowing())
        {
            break;
        }
        if (TryRequireNoLinks(m_Directory.parent_path(), m_Directory.filename() / file.m_Path.filename(), k_Label) &&
            Fs::remove(file.m_Path, error))
        {
            total -= file.m_Size;
        }
    }
}
} // namespace Agni::Lsp
