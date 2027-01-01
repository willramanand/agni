#include "daemon/WarmProgram.hpp"

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <optional>
#include <utility>
#include <vector>

#include "base/concurrency/WorkerPool.hpp"
#include "base/Digest.hpp"
#include "base/FileMetadata.hpp"
#include "base/Hash.hpp"
#include "daemon/FileClock.hpp"
#include "model/Program.hpp"
#include "model/Unit.hpp"
#include "platform/FileStat.hpp"
#include "platform/Files.hpp"
#include "source/FilesystemProbe.hpp"
#include "source/InputProbe.hpp"
#include "source/SourceFile.hpp"
#include "source/SourceLimits.hpp"

namespace Agni
{

namespace Fs = std::filesystem;

using DaemonInternal::StatOutsideRacyWindow;
using DaemonInternal::WallNowNs;
auto DaemonCaptureSingleWarmStamp(const Unit& u, size_t sourceLimit, WarmUnitStamp& stamp) -> bool
{
    stamp = WarmUnitStamp{};
    if (!u.m_Source)
    {
        return false;
    }
    const int64_t k_NowNs = WallNowNs();
    const Fs::path k_Upath(u.m_Source->m_Path);
    const auto k_St = QueryFileStat(k_Upath);
    if (!k_St || k_St->m_Size != u.m_Source->m_Text.size())
    {
        return false;
    }
    const Digest k_CompiledDigest = HashBytes(u.m_Source->m_Text);
    // Reject mid-build edits (B1): unless we captured `read_stat` before reading
    // AND it still matches `st` AND `st` is safely outside the 2s mtime/ctime
    // racy window, re-read disk bytes right now and confirm both content digest
    // and post-read stat match!
    const bool k_FastVerified =
        u.m_Origin.m_ReadStat && *u.m_Origin.m_ReadStat == *k_St && StatOutsideRacyWindow(*k_St, k_NowNs);
    if (!k_FastVerified)
    {
        const auto k_Disk = ReadBounded(k_Upath, sourceLimit);
        const auto k_StAfter = QueryFileStat(k_Upath);
        if (k_Disk.m_Status != BoundedRead::Status::Ok || !k_StAfter || *k_StAfter != *k_St ||
            HashBytes(k_Disk.m_Text) != k_CompiledDigest)
        {
            return false;
        }
    }
    stamp.m_CanonicalPath = u.m_Source->m_Path;
    stamp.m_Stat = *k_St;
    stamp.m_StoredAtNs = k_NowNs;
    stamp.m_CompiledRawDigest = k_CompiledDigest;
    for (const auto& emb : u.m_Embedded)
    {
        const Fs::path k_Epath(emb.m_Path);
        const auto k_Est = QueryFileStat(k_Epath);
        if (!k_Est || k_Est->m_Size != emb.m_Bytes.size())
        {
            return false;
        }
        const Digest k_EmbDigest = HashBytes(emb.m_Bytes);
        const auto k_Disk = ReadBounded(k_Epath, EmbedSizeLimit());
        const auto k_EstAfter = QueryFileStat(k_Epath);
        if (k_Disk.m_Status != BoundedRead::Status::Ok || !k_EstAfter || *k_EstAfter != *k_Est ||
            HashBytes(k_Disk.m_Text) != k_EmbDigest)
        {
            return false;
        }
        stamp.m_EmbeddedStats.emplace_back(emb.m_Path, *k_Est, k_EmbDigest);
    }
    return true;
}

auto DaemonCaptureWarmNonRootStamps(const Program& program, size_t sourceLimit, std::vector<WarmUnitStamp>& out) -> bool
{
    out.clear();
    if (program.m_Units.size() < 2)
    {
        return false;
    }
    out.reserve(program.m_Units.size() - 1);
    for (size_t i = 1; i < program.m_Units.size(); ++i)
    {
        WarmUnitStamp stamp;
        if (!DaemonCaptureSingleWarmStamp(*program.m_Units[i], sourceLimit, stamp))
        {
            out.clear();
            return false;
        }
        out.push_back(std::move(stamp));
    }
    return true;
}

auto DaemonDiffWarmProgram(const WarmProgramEntry& entry, const Source& rootSource, size_t sourceLimit, size_t workers,
                           WarmProgramDiff& diff) -> bool
{
    diff = WarmProgramDiff{};
    if (!entry.m_Program || entry.m_Program->m_Units.size() < 2 ||
        entry.m_NonRootStamps.size() + 1 != entry.m_Program->m_Units.size())
    {
        return false;
    }
    const auto& root = *entry.m_Program->m_Units[0];
    if (!root.m_Module.m_Embeds.empty())
    {
        return false;
    }
    // The loader also records bypassed re-export modules as embedded inputs.
    // A root with explicit embeds is ineligible, but unchanged re-exports are
    // safe to reuse. Validate their actual bytes on every edit (no root stamp).
    for (const auto& hop : root.m_Embedded)
    {
        const Fs::path k_Path(hop.m_Path);
        const auto k_Before = QueryFileStat(k_Path);
        if (!k_Before || k_Before->m_Size != hop.m_Bytes.size())
        {
            return false;
        }
        const auto k_Disk = ReadBounded(k_Path, sourceLimit);
        if (k_Disk.m_Status != BoundedRead::Status::Ok || k_Disk.m_Text != hop.m_Bytes ||
            QueryFileStat(k_Path) != k_Before)
        {
            return false;
        }
    }
    diff.m_RootDirty = entry.m_RootStubbed || !entry.m_RootSource || entry.m_RootSource->m_Path != rootSource.m_Path ||
                       entry.m_RootSource->m_Text != rootSource.m_Text;

    const int64_t k_NowNs = WallNowNs();
    const size_t k_UnitCount = entry.m_NonRootStamps.size();
    std::atomic<bool> ok{true};
    std::vector<std::optional<DirtyNonRootUnit>> dirtySlots(k_UnitCount);
    std::vector<std::optional<std::pair<FileStatMeta, int64_t>>> refreshedSlots(k_UnitCount);

    // Validate all non-root source files and embedded files (stat + 2s
    // racily-clean content check). Embedded file drift or shipped_std drift or
    // deleted/too-large file => full miss (`ok = false`). User non-root source
    // content change => classified as dirty in `dirty_slots[idx]`.
    const auto k_CheckUnit = [&](size_t idx)
    {
        if (!ok.load(std::memory_order_relaxed))
        {
            return false;
        }
        const auto& stamp = entry.m_NonRootStamps[idx];
        const auto& unit = *entry.m_Program->m_Units[idx + 1];
        if (!unit.m_Source)
        {
            ok.store(false, std::memory_order_relaxed);
            return false;
        }
        // Embedded files must all remain identical; any change forces a full miss.
        if (stamp.m_EmbeddedStats.size() != unit.m_Embedded.size())
        {
            ok.store(false, std::memory_order_relaxed);
            return false;
        }
        int64_t safeStoredAtNs = std::numeric_limits<int64_t>::max();
        bool embUnchecked = false;
        for (size_t e = 0; e < stamp.m_EmbeddedStats.size(); ++e)
        {
            const auto& [k_Epath, k_Estat, k_Edigest] = stamp.m_EmbeddedStats[e];
            const auto k_CurEstat = QueryFileStat(Fs::path(k_Epath));
            if (!k_CurEstat || *k_CurEstat != k_Estat)
            {
                ok.store(false, std::memory_order_relaxed);
                return false;
            }
            if (!StatOutsideRacyWindow(*k_CurEstat, stamp.m_StoredAtNs) || !StatOutsideRacyWindow(*k_CurEstat, k_NowNs))
            {
                const int64_t k_EmbReadStartNs = WallNowNs();
                const auto k_Read = ReadBounded(Fs::path(k_Epath), EmbedSizeLimit());
                const auto k_PostEstat = QueryFileStat(Fs::path(k_Epath));
                if (k_Read.m_Status != BoundedRead::Status::Ok || !k_PostEstat || *k_PostEstat != *k_CurEstat ||
                    HashBytes(k_Read.m_Text) != k_Edigest || k_Read.m_Text != unit.m_Embedded[e].m_Bytes)
                {
                    ok.store(false, std::memory_order_relaxed);
                    return false;
                }
                safeStoredAtNs = std::min(safeStoredAtNs, k_EmbReadStartNs);
            }
            else
            {
                embUnchecked = true;
            }
        }

        const Fs::path k_Upath(stamp.m_CanonicalPath);
        const auto k_CurStat = QueryFileStat(k_Upath);
        if (!k_CurStat || k_CurStat->m_Size > sourceLimit)
        {
            ok.store(false, std::memory_order_relaxed);
            return false;
        }
        if (*k_CurStat == stamp.m_Stat && StatOutsideRacyWindow(*k_CurStat, stamp.m_StoredAtNs) &&
            StatOutsideRacyWindow(*k_CurStat, k_NowNs))
        {
            return true; // clean with zero file reads!
        }

        // Either stat drifted (edit or touch) or inside 2s racily-clean window:
        // read once.
        const int64_t k_ReadStartNs = WallNowNs();
        auto read = ReadBounded(k_Upath, sourceLimit);
        const auto k_PostStat = QueryFileStat(k_Upath);
        if (read.m_Status != BoundedRead::Status::Ok)
        {
            ok.store(false, std::memory_order_relaxed);
            return false;
        }
        const Digest k_RawDigest = HashBytes(read.m_Text);
        if (k_RawDigest == stamp.m_CompiledRawDigest && read.m_Text == unit.m_Source->m_Text)
        {
            // Bytes unchanged (touch or racily-clean match): refresh stat +
            // stored_at_ns so this clean file can re-enter the zero-read stat fast
            // path once outside the 2s window. Never advance stored_at_ns past an
            // embedded input's verified observation timestamp.
            if (k_PostStat && *k_PostStat == *k_CurStat &&
                (*k_CurStat != stamp.m_Stat || !StatOutsideRacyWindow(*k_CurStat, stamp.m_StoredAtNs)))
            {
                const int64_t k_RefNs = embUnchecked ? std::min(stamp.m_StoredAtNs, k_ReadStartNs)
                                                     : std::min(k_ReadStartNs, safeStoredAtNs);
                if (*k_CurStat != stamp.m_Stat || k_RefNs > stamp.m_StoredAtNs)
                {
                    refreshedSlots[idx] = std::pair<FileStatMeta, int64_t>{*k_CurStat, k_RefNs};
                }
            }
            return true;
        }
        // Content changed! Shipped stdlib edits always force a full miss.
        if (unit.m_ShippedStd)
        {
            ok.store(false, std::memory_order_relaxed);
            return false;
        }
        DirtyNonRootUnit dirty;
        dirty.m_UnitIndex = idx + 1;
        dirty.m_Stat = (k_PostStat && *k_PostStat == *k_CurStat) ? *k_CurStat : FileStatMeta{};
        dirty.m_SourceText = std::move(read.m_Text);
        dirty.m_RawDigest = k_RawDigest;
        dirtySlots[idx] = std::move(dirty);
        return true;
    };

    if (k_UnitCount >= 16 && workers > 1)
    {
        RunPool(std::min(workers, k_UnitCount), k_UnitCount, k_CheckUnit);
    }
    else
    {
        for (size_t i = 0; i < k_UnitCount; ++i)
        {
            if (!k_CheckUnit(i))
            {
                return false;
            }
        }
    }
    if (!ok.load(std::memory_order_relaxed))
    {
        return false;
    }

    // Validate all deduplicated filesystem probes (imports, negative lookups, dir
    // listings).
    const size_t k_ProbeCount = entry.m_UniqueProbes.size();
    const auto k_CheckProbe = [&](size_t idx)
    {
        if (!ok.load(std::memory_order_relaxed))
        {
            return false;
        }
        const auto& probe = entry.m_UniqueProbes[idx];
        if (EvaluateProbe(probe) != probe.m_Result)
        {
            ok.store(false, std::memory_order_relaxed);
            return false;
        }
        return true;
    };
    if (k_ProbeCount >= 32 && workers > 1)
    {
        RunPool(std::min(workers, k_ProbeCount), k_ProbeCount, k_CheckProbe);
    }
    else
    {
        for (size_t i = 0; i < k_ProbeCount; ++i)
        {
            if (!k_CheckProbe(i))
            {
                return false;
            }
        }
    }
    if (!ok.load(std::memory_order_relaxed))
    {
        return false;
    }

    for (size_t idx = 0; idx < k_UnitCount; ++idx)
    {
        if (auto& dirty = dirtySlots[idx])
        {
            diff.m_DirtyNonRoot.push_back(std::move(*dirty));
        }
        else if (const auto& refreshed = refreshedSlots[idx])
        {
            diff.m_RefreshedStamps.emplace_back(idx + 1, refreshed->first, refreshed->second);
        }
    }
    diff.m_Usable = true;
    return true;
}

auto DaemonValidateWarmProgram(const WarmProgramEntry& entry, size_t sourceLimit, size_t workers) -> bool
{
    Source dummyRoot;
    if (entry.m_RootSource)
    {
        dummyRoot.m_Path = entry.m_RootSource->m_Path;
        dummyRoot.m_Text = entry.m_RootSource->m_Text;
    }
    WarmProgramDiff diff;
    return DaemonDiffWarmProgram(entry, dummyRoot, sourceLimit, workers, diff) && diff.m_DirtyNonRoot.empty();
}

} // namespace Agni
