#include "integrations/veyl/Cache.hpp"

#include <expected>
#include <filesystem>
#include <functional>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "base/Hash.hpp"
#include "git_source.hpp"
#include "integrations/veyl/Manifest.hpp"
#include "package/Diagnostic.hpp"
#include "package/Error.hpp"
#include "package/PackageGraph.hpp"
#include "platform/Files.hpp"
#include "protocol/Json.hpp"

namespace Agni::Project
{
namespace Fs = std::filesystem;
using Agni::Protocol::Json;
using Agni::Protocol::TryParseJson;
namespace
{
auto ReadFileText(const Fs::path& path, size_t limit = size_t{256} * 1024 * 1024) -> std::expected<std::string, Error>
{
    auto read = ReadBounded(path, limit);
    if (read.m_Status != BoundedRead::Status::Ok)
    {
        return Internal::PackageError("PKG0002", "cannot read file: " + path.string());
    }
    return std::move(read.m_Text);
}
} // namespace
namespace VeylCache
{
auto CompatibleVersion(const std::string& version) -> bool
{
    const auto k_Parsed = parse_semver(version);
    return k_Parsed && k_Parsed->pre.empty() && version.find('+') == std::string::npos &&
           (k_Parsed->major > 0 || k_Parsed->minor >= 3);
}

void Part(Hasher& key, std::string_view field)
{
    key.Update(std::to_string(field.size())).Update(":").Update(field);
}

auto TreeHash(const Fs::path& root) -> std::expected<std::string, Error>
{
    Hasher key;
    std::set<Fs::path> files;
    std::error_code ec;
    Fs::recursive_directory_iterator it(root, ec);
    const Fs::recursive_directory_iterator end;
    if (ec)
    {
        return Internal::PackageError("PKG0002", "cannot scan Veyl artifacts: " + root.string());
    }
    for (; it != end; it.increment(ec))
    {
        std::error_code entryEc;
        if (it->is_symlink(entryEc) || entryEc)
        {
            return Internal::PackageError("PKG0003", "unexpected link in Veyl artifacts: " + it->path().string());
        }
        if (it->is_regular_file(entryEc) && !entryEc && it->path() != root / "symbols.json")
        {
            files.insert(it->path());
        }
    }
    if (ec)
    {
        return Internal::PackageError("PKG0002", "cannot scan Veyl artifacts: " + root.string());
    }
    for (const auto& path : files)
    {
        auto bytes = ReadFileText(path);
        if (!bytes)
        {
            return std::unexpected(bytes.error());
        }
        Part(key, path.lexically_relative(root).generic_string());
        Part(key, *bytes);
    }
    return key.GetHexDigest();
}

auto Attach(Graph& graph, const std::string& sdkVersion, const Fs::path& src) -> std::expected<std::string, Error>
{
    const auto& options = *graph.m_ProjectInputs.at(graph.m_Entry);
    auto& owner = graph.m_Packages.at(graph.m_Entry);
    Package generated;
    generated.m_Name = options.m_Module;
    generated.m_Id = "veyl_generated_" + generated.m_Name;
    generated.m_Version = sdkVersion;
    std::error_code ec;
    const auto k_CanonSrc = Fs::canonical(src, ec);
    if (ec)
    {
        return Internal::PackageError("PKG0002", "cannot resolve directory: " + src.string());
    }
    generated.m_Root = generated.m_LogicalRoot = generated.m_SourceRoot = k_CanonSrc;
    generated.m_Entry = generated.m_Root / "lib.agni";
    if (!options.m_Models.empty())
    {
        generated.m_Dependencies.emplace("veyl_host", graph.m_Entry);
    }
    const auto k_Id = generated.m_Id;
    if (!owner.m_Dependencies.emplace(generated.m_Name, k_Id).second ||
        !graph.m_Packages.emplace(k_Id, std::move(generated)).second)
    {
        return Internal::PackageError("PKG0001", "[veyl].module conflicts with a project dependency");
    }
    return k_Id;
}
auto Generation(const Fs::path& cache, const Json& current, const char* key)
    -> std::expected<std::optional<Fs::path>, Error>
{
    const auto k_N = current.IntegerAt(key);
    if (!k_N || *k_N < 1)
    {
        return std::optional<Fs::path>{std::nullopt};
    }
    auto path = cache / std::to_string(*k_N);
    if (auto ok = TryRequireNoLinks(cache, path.filename(), "Veyl generation"); !ok)
    {
        return Internal::PackageError("", ok.error());
    }
    std::error_code ec;
    if (!Fs::is_directory(path, ec) || ec)
    {
        return std::optional<Fs::path>{std::nullopt};
    }
    return std::optional<Fs::path>{std::move(path)};
}

auto Matches(const Json& current, const char* field, const std::string& value) -> bool
{
    auto previous = current.StringAt(field);
    return previous && *previous == value;
}

} // namespace VeylCache

auto TryAttachProjectCache(Graph& graph, const std::function<void(const std::filesystem::path&)>& watch)
    -> std::expected<std::filesystem::path, Error>
{
    if (!graph.m_ProjectInputs.contains(graph.m_Entry))
    {
        return Fs::path{};
    }
    const auto& owner = graph.m_Packages.at(graph.m_Entry);
    std::vector<Fs::path> watched;
    for (const auto* profile : {"dev", "release"})
    {
        watched.push_back(owner.m_Root / ".agni/veyl" / profile / "current.json");
        watch(watched.back());
    }
    for (const auto& pointer : watched)
    {
        const auto k_Cache = pointer.parent_path();
        std::error_code ec;
        if (!Fs::is_regular_file(pointer, ec) || ec)
        {
            continue;
        }
        if (auto ok = TryRequireNoLinks(owner.m_Root, pointer.lexically_relative(owner.m_Root), "Veyl build cache");
            !ok)
        {
            return Internal::PackageError("", ok.error());
        }
        auto pointerText = ReadFileText(pointer, 16384);
        if (!pointerText)
        {
            return std::unexpected(pointerText.error());
        }
        const auto k_PublishedOutcome = TryParseJson(*pointerText);
        if (!k_PublishedOutcome.m_Value)
        {
            return Internal::PackageError("", k_PublishedOutcome.m_Error);
        }
        const auto& published = *k_PublishedOutcome.m_Value;
        const auto k_Revision = VeylCache::Generation(k_Cache, published, "revision");
        if (!k_Revision)
        {
            return std::unexpected(k_Revision.error());
        }
        const auto k_Sources = VeylCache::Generation(k_Cache, published, "sources");
        if (!k_Sources)
        {
            return std::unexpected(k_Sources.error());
        }
        const auto k_SdkVersion = published.StringAt("sdk_version");
        if (*k_Revision && *k_Sources && k_SdkVersion && VeylCache::CompatibleVersion(*k_SdkVersion))
        {
            const auto k_Hash = VeylCache::TreeHash(**k_Sources / "src");
            if (!k_Hash)
            {
                return std::unexpected(k_Hash.error());
            }
            if (VeylCache::Matches(published, "bindings", *k_Hash))
            {
                if (auto attached = VeylCache::Attach(graph, *k_SdkVersion, **k_Sources / "src"); !attached)
                {
                    return std::unexpected(attached.error());
                }
                return **k_Revision / "symbols.json";
            }
        }
    }
    return Internal::PackageError("PKG0002", "run agni check to prepare the Veyl interface");
}

} // namespace Agni::Project
