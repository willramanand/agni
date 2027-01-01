#include "daemon/WarmProgram.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <optional>
#include <string>
#include <tuple>
#include <utility>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <process.h>
#else
#include <unistd.h>
#endif

#include "base/Hash.hpp"
#include "Daemon.hpp"
#include "daemon/DaemonBudget.hpp"
#include "daemon/DaemonCache.hpp"
#include "daemon/FileClock.hpp"
#include "diagnostics/Diagnostic.hpp"
#include "model/Program.hpp"
#include "model/Unit.hpp"
#include "platform/Environment.hpp"
#include "platform/FileStat.hpp"
#include "source/SourceFile.hpp"

namespace
{

class EnvOverrideGuard
{
public:
    explicit EnvOverrideGuard(std::string key) : m_Key(std::move(key))
    {
        auto prev = Agni::TryEnvironmentValue(m_Key.c_str());
        if (prev.has_value())
        {
            m_Previous = std::move(*prev);
        }
        (void)Agni::ProcessVariable(m_Key).Apply();
    }

    ~EnvOverrideGuard()
    {
        if (m_Previous.has_value())
        {
            (void)Agni::ProcessVariable(m_Key, *m_Previous).Apply();
        }
        else
        {
            (void)Agni::ProcessVariable(m_Key).Apply();
        }
    }

    EnvOverrideGuard(const EnvOverrideGuard&) = delete;
    auto operator=(const EnvOverrideGuard&) -> EnvOverrideGuard& = delete;

private:
    std::string m_Key;
    std::optional<std::string> m_Previous;
};

auto MakeDeterministicBudget() -> Agni::DaemonBudgetConfig
{
    constexpr uint64_t k_TargetBytes = uint64_t{16} << 20U;
    Agni::DaemonBudgetConfig cfg;
    cfg.m_Profile = Agni::DaemonBudgetProfile::Explicit;
    cfg.m_Mode = Agni::DaemonBudgetMode::Enforce;
    cfg.m_ProfileName = "explicit";
    cfg.m_Source = "test";
    cfg.m_MaxWorkers = 1U;
    cfg.m_CombinedTargetBytes = k_TargetBytes;
    cfg.m_WorkerTargetBytes = k_TargetBytes;
    cfg.m_HighWatermarkBytes = (k_TargetBytes / 100ULL) * 90ULL;
    cfg.m_LowWatermarkBytes = (k_TargetBytes / 100ULL) * 75ULL;
    cfg.m_DisabledOwnersMask = 0U;
    return cfg;
}

auto Entry(std::string key, const std::string& warning = {}) -> std::unique_ptr<Agni::WarmProgramEntry>
{
    auto entry = std::make_unique<Agni::WarmProgramEntry>();
    entry->m_ContextKey = std::move(key);
    entry->m_Program = std::make_unique<Agni::Program>();
    entry->m_UnitWarnings.resize(2);
    if (!warning.empty())
    {
        Agni::Diagnostic first{};
        first.m_Message = warning + " first";
        first.m_Sequence = 8;
        entry->m_UnitWarnings[1].push_back(first);
        first.m_Message = warning + " second";
        first.m_Sequence = 11;
        entry->m_UnitWarnings[1].push_back(first);
        entry->m_ExtraNonRootWarnings.push_back(first);
    }
    return entry;
}

auto MatchesWarnings(const Agni::WarmProgramEntry& entry, const std::string& name) -> bool
{
    if (entry.m_UnitWarnings.size() != 2 || !entry.m_UnitWarnings[0].empty())
    {
        return false;
    }
    const auto& warnings = entry.m_UnitWarnings[1];
    return warnings.size() == 2 && warnings[0].m_Message == name + " first" && warnings[0].m_Sequence == 8 &&
           warnings[1].m_Message == name + " second" && warnings[1].m_Sequence == 11 &&
           entry.m_ExtraNonRootWarnings.size() == 1 &&
           entry.m_ExtraNonRootWarnings[0].m_Message == warnings[1].m_Message;
}

auto CheckRequests() -> bool
{
    using Agni::DaemonCacheTotalEntries;
    using Agni::DaemonConsumeCacheHit;
    using Agni::DaemonStoreWarmProgram;
    using Agni::DaemonTakeWarmProgram;
    DaemonStoreWarmProgram(Entry("disabled"));
    if (DaemonCacheTotalEntries() != 0 || DaemonConsumeCacheHit())
    {
        return false;
    }
    const EnvOverrideGuard k_ClearProfile("AGNI_DAEMON_PROFILE");
    const EnvOverrideGuard k_ClearBudget("AGNI_DAEMON_CACHE_BUDGET");
    const EnvOverrideGuard k_ClearMode("AGNI_DAEMON_BUDGET_MODE");
    const EnvOverrideGuard k_ClearDisable("AGNI_DAEMON_CACHE_DISABLE");
    Agni::DaemonSetServerProcess(true);
    Agni::DaemonConfigureBudget(MakeDeterministicBudget());
    if (!Agni::DaemonIsOwnerRetentionEnabled(Agni::DaemonCacheOwner::Programs))
    {
        return false;
    }
    DaemonStoreWarmProgram(Entry("first", "a"));
    if (DaemonCacheTotalEntries() != 1)
    {
        return false;
    }
    DaemonStoreWarmProgram(Entry("second", "b"));
    auto program = DaemonTakeWarmProgram("first");
    if (!program || !MatchesWarnings(*program, "a") || DaemonTakeWarmProgram("first") || DaemonCacheTotalEntries() != 1)
    {
        return false;
    }
    Agni::DaemonNoteCacheHit();
    Agni::DaemonNoteCacheHit();
    if (!DaemonConsumeCacheHit() || DaemonConsumeCacheHit())
    {
        return false;
    }
    DaemonStoreWarmProgram(std::move(program));
    DaemonStoreWarmProgram(Entry("first"));
    if (DaemonCacheTotalEntries() != 2)
    {
        return false;
    }
    program = DaemonTakeWarmProgram("first");
    if (!program || program->m_UnitWarnings.size() != 2 || !program->m_UnitWarnings[0].empty() ||
        !program->m_UnitWarnings[1].empty() || !program->m_ExtraNonRootWarnings.empty() || DaemonConsumeCacheHit())
    {
        return false;
    }
    auto other = DaemonTakeWarmProgram("second");
    if (!other || !MatchesWarnings(*other, "b") || DaemonCacheTotalEntries() != 0)
    {
        return false;
    }
    DaemonStoreWarmProgram(std::move(other));
    Agni::DaemonCacheEvictAll();
    return DaemonCacheTotalEntries() == 0 && !DaemonTakeWarmProgram("second");
}
auto MakeTempDir() -> std::filesystem::path
{
    namespace Fs = std::filesystem;
    static std::atomic<uint64_t> counter{0};
    std::error_code ec;
    const Fs::path k_Base = Fs::temp_directory_path(ec);
    if (ec)
    {
        return {};
    }
#ifdef _WIN32
    const uint64_t k_Pid = static_cast<uint64_t>(_getpid());
#else
    const uint64_t k_Pid = static_cast<uint64_t>(getpid());
#endif
    for (int attempt = 0; attempt < 64; ++attempt)
    {
        const uint64_t k_Seq = counter.fetch_add(1, std::memory_order_relaxed);
        const auto k_Stamp = static_cast<uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count());
        const Fs::path k_Candidate = k_Base / ("agni_warm_prog_tests-" + std::to_string(k_Pid) + "-" +
                                               std::to_string(k_Stamp) + "-" + std::to_string(k_Seq));
        ec.clear();
        if (Fs::create_directory(k_Candidate, ec) && !ec)
        {
            return k_Candidate;
        }
    }
    return {};
}

void WriteBytes(const std::filesystem::path& path, const std::string& bytes)
{
    std::ofstream out(path, std::ios::binary);
    out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    out.flush();
}

auto CheckEmbeddedRefreshClamping() -> bool
{
    namespace Fs = std::filesystem;
    const Fs::path k_Dir = MakeTempDir();
    if (k_Dir.empty())
    {
        return false;
    }
    struct DirGuard
    {
        Fs::path m_Dir;
        ~DirGuard()
        {
            std::error_code ec;
            Fs::remove_all(m_Dir, ec);
        }
    } const k_Guard{k_Dir};

    const Fs::path k_RootPath = k_Dir / "root.agni";
    const Fs::path k_ModPath = k_Dir / "mod.agni";
    const Fs::path k_EmbPath = k_Dir / "data.bin";
    const std::string k_RootText = "fn main() -> i32 { 0 }\n";
    const std::string k_ModText = "fn helper() -> i32 { 1 }\n";
    const std::string k_EmbText = "AAAA";
    WriteBytes(k_RootPath, k_RootText);
    WriteBytes(k_ModPath, k_ModText);
    WriteBytes(k_EmbPath, k_EmbText);

    const auto k_ModStat = Agni::QueryFileStat(k_ModPath);
    const auto k_EmbStat = Agni::QueryFileStat(k_EmbPath);
    if (!k_ModStat.has_value() || !k_EmbStat.has_value())
    {
        return false;
    }

    const auto k_MakeEntry = [&](bool withEmbed, int64_t storedAtNs, const Agni::FileStatMeta& unitStat)
    {
        auto entry = std::make_unique<Agni::WarmProgramEntry>();
        entry->m_ContextKey = "cr233";
        entry->m_RootSource = std::make_unique<Agni::Source>();
        entry->m_RootSource->m_Path = k_RootPath.string();
        entry->m_RootSource->m_Text = k_RootText;
        entry->m_Program = std::make_unique<Agni::Program>();

        auto rootUnit = std::make_unique<Agni::Unit>();
        rootUnit->m_Storage = std::make_unique<Agni::Source>();
        rootUnit->m_Storage->m_Path = k_RootPath.string();
        rootUnit->m_Storage->m_Text = k_RootText;
        rootUnit->m_Source = rootUnit->m_Storage.get();
        entry->m_Program->m_Units.push_back(std::move(rootUnit));

        auto modUnit = std::make_unique<Agni::Unit>();
        modUnit->m_Storage = std::make_unique<Agni::Source>();
        modUnit->m_Storage->m_Path = k_ModPath.string();
        modUnit->m_Storage->m_Text = k_ModText;
        modUnit->m_Source = modUnit->m_Storage.get();
        if (withEmbed)
        {
            modUnit->m_Embedded.push_back(Agni::Unit::EmbeddedFile{k_EmbPath.string(), k_EmbText});
        }
        entry->m_Program->m_Units.push_back(std::move(modUnit));

        Agni::WarmUnitStamp stamp;
        stamp.m_CanonicalPath = k_ModPath.string();
        stamp.m_Stat = unitStat;
        stamp.m_StoredAtNs = storedAtNs;
        stamp.m_CompiledRawDigest = Agni::HashBytes(k_ModText);
        if (withEmbed)
        {
            stamp.m_EmbeddedStats.emplace_back(k_EmbPath.string(), *k_EmbStat, Agni::HashBytes(k_EmbText));
        }
        entry->m_NonRootStamps.push_back(std::move(stamp));
        return entry;
    };

    Agni::Source rootSrc;
    rootSrc.m_Path = k_RootPath.string();
    rootSrc.m_Text = k_RootText;

    // 1. Unit with an embedded file that is outside the racy window relative to a synthetic future storedAtNs
    // (so the embedded file is NOT re-read) + drifted unit m_Stat: m_StoredAtNs must NOT advance.
    const int64_t k_OldStoredNs = std::max(k_EmbStat->m_MtimeNs, k_EmbStat->m_CtimeNs) + 10'000'000'000LL;
    Agni::FileStatMeta driftedStat = *k_ModStat;
    driftedStat.m_MtimeNs -= 1'000'000'000LL;
    {
        const auto k_Entry = k_MakeEntry(true, k_OldStoredNs, driftedStat);
        Agni::WarmProgramDiff diff;
        if (!Agni::DaemonDiffWarmProgram(*k_Entry, rootSrc, 1U << 20U, 1, diff) || !diff.m_Usable ||
            !diff.m_DirtyNonRoot.empty())
        {
            return false;
        }
        if (diff.m_RefreshedStamps.size() != 1 || std::get<2>(diff.m_RefreshedStamps[0]) > k_OldStoredNs)
        {
            return false;
        }
    }

    // 2. Unit with an embedded file inside the racy window: same-size edit MUST force full miss.
    WriteBytes(k_EmbPath, "BBBB");
    {
        const auto k_Entry = k_MakeEntry(true, Agni::DaemonInternal::WallNowNs(), driftedStat);
        Agni::WarmProgramDiff diff;
        if (Agni::DaemonDiffWarmProgram(*k_Entry, rootSrc, 1U << 20U, 1, diff) || diff.m_Usable)
        {
            return false;
        }
    }
    WriteBytes(k_EmbPath, k_EmbText);

    // 3. Unit with NO embedded files still refreshes stored_at_ns normally.
    const int64_t k_NowBefore = Agni::DaemonInternal::WallNowNs();
    {
        const auto k_Entry = k_MakeEntry(false, k_NowBefore - 10'000'000'000LL, driftedStat);
        Agni::WarmProgramDiff diff;
        if (!Agni::DaemonDiffWarmProgram(*k_Entry, rootSrc, 1U << 20U, 1, diff) || !diff.m_Usable ||
            diff.m_RefreshedStamps.size() != 1 || std::get<2>(diff.m_RefreshedStamps[0]) < k_NowBefore)
        {
            return false;
        }
    }
    return true;
}

} // namespace

auto main() -> int
{
    const bool k_Ok = CheckRequests() && CheckEmbeddedRefreshClamping();
    Agni::DaemonCacheEvictAll();
    Agni::DaemonSetServerProcess(false);
    if (!k_Ok)
    {
        std::cerr << "warm program ownership, warning order, embedded refresh clamping or request hit "
                     "accounting changed\n";
    }
    return k_Ok ? 0 : 1;
}
