#include <expected>
#include <filesystem>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include "base/Hash.hpp"
#include "integrations/veyl/ProjectBuild.hpp"
#include "package/Diagnostic.hpp"
#include "package/Error.hpp"
#include "platform/FileLock.hpp"
#include "platform/Files.hpp"

namespace Agni::Project
{
namespace Fs = std::filesystem;
namespace
{
auto ReadFileText(const Fs::path& path, size_t limit = size_t{256} * 1024 * 1024) -> std::expected<std::string, Error>
{
    auto read = ReadBounded(path, limit);
    if (read.m_Status != BoundedRead::Status::Ok)
    {
        return Internal::PackageError("", "cannot read file: " + path.string());
    }
    return std::move(read.m_Text);
}

auto WriteAtomic(const Fs::path& path, const std::string& text) -> std::expected<void, Error>
{
    if (auto ok = TryReplaceFileContents(path, text); !ok)
    {
        return Internal::PackageError("", ok.error());
    }
    return {};
}

struct Payload
{
    Fs::path m_Source;
    std::string m_Bytes, m_Digest;

    explicit Payload(Fs::path path) : m_Source(std::move(path))
    {
    }

    auto Hash() -> std::expected<const std::string*, Error>
    {
        if (m_Digest.empty() && !m_Source.empty())
        {
            auto read = ReadFileText(m_Source);
            if (!read)
            {
                return std::unexpected(read.error());
            }
            m_Bytes = std::move(*read);
            m_Digest = HashHex(m_Bytes);
        }
        return &m_Digest;
    }
};

// Existing stamps contain one digest. While a replacement is in flight either
// the old or the new file can be on disk. Recover from either point, never from
// unrelated bytes.
auto Owns(const std::string& stamp, const std::string& digest) -> bool
{
    return !digest.empty() &&
           (stamp == digest ||
            (stamp.size() == 129 && stamp[64] == '\n' && (stamp.starts_with(digest) || stamp.ends_with(digest))) ||
            stamp == "\n" + digest);
}

struct Change
{
    Fs::path m_Destination, m_Stamp;
    std::string m_Before;
    const Payload* m_Payload;

    [[nodiscard]]
    auto Publish() const -> std::expected<void, Error>
    {
        if (m_Payload->m_Source.empty())
        {
            std::error_code ec;
            if (!m_Before.empty())
            {
                Fs::remove(m_Destination, ec);
                if (ec)
                {
                    return Internal::PackageError("", ec.message());
                }
            }
            Fs::remove(m_Stamp, ec);
            if (ec)
            {
                return Internal::PackageError("", ec.message());
            }
            return {};
        }
        if (m_Before != m_Payload->m_Digest)
        {
            if (auto ok = WriteAtomic(m_Stamp, m_Before + "\n" + m_Payload->m_Digest); !ok)
            {
                return ok;
            }
            if (auto ok = WriteAtomic(m_Destination, m_Payload->m_Bytes); !ok)
            {
                return ok;
            }
        }
        return WriteAtomic(m_Stamp, m_Payload->m_Digest);
    }
};

// No deploy lock is held across a compiler invocation. Repeat the checks as a
// group immediately before publishing, even on a no-op build or if the driver
// selected a different cached executable. Only load a source once per pass
// across both locations.
auto Deployment(const ProjectArtifacts& build, const Fs::path& binary, const Fs::path& copyTo,
                std::vector<std::string>* copied) -> std::expected<void, Error>
{
    auto lock = FileLock::TryAcquire(build.m_Cache / "deploy.lock");
    if (!lock)
    {
        return Internal::PackageError("", lock.error());
    }
    Payload runtime(build.m_Runtime);
    Payload bundle(build.m_Bundle);
    std::vector<Change> changes;
    auto inspect = [&](Payload& payload, const Fs::path& output, bool copy) -> std::expected<void, Error>
    {
        std::error_code ec;
        const auto k_AbsOut = Fs::absolute(output, ec);
        if (ec)
        {
            return Internal::PackageError("", ec.message());
        }
        const auto k_Stamp = build.m_Cache / ("deploy-" + HashHex(k_AbsOut.generic_string()));
        if (auto ok = TryRequireNoLinks(build.m_Cache, k_Stamp.filename(), "Veyl deployment stamp"); !ok)
        {
            return Internal::PackageError("", ok.error());
        }
        const bool k_Stamped = Fs::exists(k_Stamp, ec);
        if (ec)
        {
            return Internal::PackageError("", ec.message());
        }
        if (payload.m_Source.empty() && !k_Stamped)
        {
            return {}; // Embedded mode has no claim on a user's adjacent file.
        }
        if (auto ok = TryRequireNoLinks(output.parent_path(), output.filename(), "Veyl output"); !ok)
        {
            return Internal::PackageError("", ok.error());
        }
        std::string record;
        if (k_Stamped)
        {
            auto rec = ReadFileText(k_Stamp, 129);
            if (!rec)
            {
                return std::unexpected(rec.error());
            }
            record = std::move(*rec);
        }
        std::string before;
        const bool k_OutExists = Fs::exists(output, ec);
        if (ec)
        {
            return Internal::PackageError("", ec.message());
        }
        if (k_OutExists)
        {
            auto existing = ReadFileText(output);
            if (!existing)
            {
                return std::unexpected(existing.error());
            }
            before = HashHex(*existing);
        }
        const bool k_Owned = Owns(record, before);
        if (payload.m_Source.empty())
        {
            // Retire stale ownership even if the user has removed or edited the old
            // bundle.
            changes.push_back({output, k_Stamp, k_Owned ? before : std::string{}, &payload});
            return {};
        }
        if (!copied && (k_Owned || before.empty()))
        {
            return {};
        }
        const auto k_ExpectedHash = payload.Hash();
        if (!k_ExpectedHash)
        {
            return std::unexpected(k_ExpectedHash.error());
        }
        if (!before.empty() && !k_Owned && before != **k_ExpectedHash)
        {
            return Internal::PackageError("PKG0003", "refusing to replace unrelated Veyl output " + output.string());
        }
        if (copied && copy)
        {
            copied->push_back(output.string());
        }
        if (before != **k_ExpectedHash || (k_Owned && record != before))
        {
            changes.push_back({output, k_Stamp, before, &payload});
        }
        return {};
    };
    const auto k_Beside = [&](const Fs::path& app, bool copy) -> std::expected<void, Error>
    {
        if (!build.m_SingleGraph && build.m_LinkMode == VeylLinkMode::Shared)
        {
            const auto k_Library = app.parent_path() / build.m_Runtime.filename();
            if (SamePath(app, k_Library))
            {
                return Internal::PackageError("PKG0003", "output conflicts with Veyl runtime " + k_Library.string());
            }
            if (auto ok = inspect(runtime, k_Library, copy); !ok)
            {
                return ok;
            }
        }
        return inspect(bundle, app.string() + ".uib", copy);
    };
    if (auto ok = k_Beside(binary, false); !ok)
    {
        return ok;
    }
    if (!copyTo.empty() && !SamePath(copyTo, binary.parent_path()))
    {
        if (auto ok = k_Beside(copyTo / binary.filename(), true); !ok)
        {
            return ok;
        }
    }
    if (copied)
    {
        for (const auto& change : changes)
        {
            if (auto ok = change.Publish(); !ok)
            {
                return ok;
            }
        }
    }
    return {};
}
} // namespace

auto ProjectArtifacts::TryPreflight(const Fs::path& binary, const Fs::path& copyTo) const -> std::expected<void, Error>
{
    return Deployment(*this, binary, copyTo, nullptr);
}

auto ProjectArtifacts::TryDeploy(const Fs::path& binary, const Fs::path& copyTo, std::vector<std::string>& copied) const
    -> std::expected<void, Error>
{
    return Deployment(*this, binary, copyTo, &copied);
}
} // namespace Agni::Project
