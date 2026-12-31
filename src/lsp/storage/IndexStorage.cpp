#include "lsp/storage/IndexStorage.hpp"

#include "base/Hash.hpp"
#include "cache/Files.hpp"
#include "cache/KeyFile.hpp"
#include "platform/CacheLocation.hpp"
#include "platform/Environment.hpp"

namespace Agni::Lsp
{
namespace
{
constexpr std::string_view k_Label = "LSP workspace index";
}
auto IndexStorage::Ready() -> bool
{
    if (m_Initialized)
    {
        return m_Secret.has_value();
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
    const auto k_Secret = LoadOrCreateCacheSecret();
    if (!k_Secret)
    {
        return false;
    }
    m_Secret = *k_Secret;
    return true;
}
auto IndexStorage::Tag(std::string_view slot, std::string_view bytes) const -> std::string
{
    Hasher hash(*m_Secret);
    hash.UpdateField("agni-lsp-workspace-v1");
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
    auto file = ReadRegularCacheFile(m_Directory / (slot + ".index"), k_Label, k_MaxRecord + k_TagSize);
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
    return WriteRegularCacheFile(m_Directory, slot + ".index", k_Label, record);
}
} // namespace Agni::Lsp
