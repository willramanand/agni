#include "daemon/warm_program.h"

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <utility>
#include <vector>

#include "base/concurrency/worker_pool.h"
#include "base/digest.h"
#include "daemon/file_clock.h"
#include "hash.hpp"
#include "model/program.h"
#include "model/unit.h"
#include "platform/file_stat.h"
#include "platform/files.h"
#include "source/filesystem_probe.h"
#include "source/input_probe.h"
#include "source/source_file.h"
#include "source/source_limits.h"

namespace crux {

namespace fs = std::filesystem;

using daemon_internal::stat_outside_racy_window;
using daemon_internal::wall_now_ns;
bool daemon_capture_single_warm_stamp(const Unit& u, size_t source_limit,
                                      WarmUnitStamp& stamp) {
  stamp = WarmUnitStamp{};
  if (!u.source) {
    return false;
  }
  const int64_t now_ns = wall_now_ns();
  const fs::path upath(u.source->path);
  const auto st = QueryFileStat(upath);
  if (!st || st->size != u.source->text.size()) {
    return false;
  }
  const Digest compiled_digest = hash_bytes(u.source->text);
  // Reject mid-build edits (B1): unless we captured `read_stat` before reading
  // AND it still matches `st` AND `st` is safely outside the 2s mtime/ctime
  // racy window, re-read disk bytes right now and confirm both content digest
  // and post-read stat match!
  const bool fast_verified = u.origin.read_stat && *u.origin.read_stat == *st &&
                             stat_outside_racy_window(*st, now_ns);
  if (!fast_verified) {
    const auto disk = ReadBounded(upath, source_limit);
    const auto st_after = QueryFileStat(upath);
    if (disk.status != BoundedRead::kOk || !st_after || *st_after != *st ||
        hash_bytes(disk.text) != compiled_digest) {
      return false;
    }
  }
  stamp.canonical_path = u.source->path;
  stamp.stat = *st;
  stamp.stored_at_ns = now_ns;
  stamp.compiled_raw_digest = compiled_digest;
  for (const auto& emb : u.embedded) {
    const fs::path epath(emb.path);
    const auto est = QueryFileStat(epath);
    if (!est || est->size != emb.bytes.size()) {
      return false;
    }
    const Digest emb_digest = hash_bytes(emb.bytes);
    const auto disk = ReadBounded(epath, embed_size_limit());
    const auto est_after = QueryFileStat(epath);
    if (disk.status != BoundedRead::kOk || !est_after || *est_after != *est ||
        hash_bytes(disk.text) != emb_digest) {
      return false;
    }
    stamp.embedded_stats.emplace_back(emb.path, *est, emb_digest);
  }
  return true;
}

bool daemon_capture_warm_non_root_stamps(const Program& program,
                                         size_t source_limit,
                                         std::vector<WarmUnitStamp>& out) {
  out.clear();
  if (program.units.size() < 2) {
    return false;
  }
  out.reserve(program.units.size() - 1);
  for (size_t i = 1; i < program.units.size(); ++i) {
    WarmUnitStamp stamp;
    if (!daemon_capture_single_warm_stamp(*program.units[i], source_limit,
                                          stamp)) {
      out.clear();
      return false;
    }
    out.push_back(std::move(stamp));
  }
  return true;
}

bool daemon_diff_warm_program(const WarmProgramEntry& entry,
                              const Source& root_source, size_t source_limit,
                              size_t workers, WarmProgramDiff& diff) {
  diff = WarmProgramDiff{};
  if (!entry.program || entry.program->units.size() < 2 ||
      entry.non_root_stamps.size() + 1 != entry.program->units.size()) {
    return false;
  }
  const auto& root = *entry.program->units[0];
  if (!root.module.embeds.empty()) {
    return false;
  }
  // The loader also records bypassed re-export modules as embedded inputs.
  // A root with explicit embeds is ineligible, but unchanged re-exports are
  // safe to reuse. Validate their actual bytes on every edit (no root stamp).
  for (const auto& hop : root.embedded) {
    const fs::path path(hop.path);
    const auto before = QueryFileStat(path);
    if (!before || before->size != hop.bytes.size()) {
      return false;
    }
    const auto disk = ReadBounded(path, source_limit);
    if (disk.status != BoundedRead::kOk || disk.text != hop.bytes ||
        QueryFileStat(path) != before) {
      return false;
    }
  }
  diff.root_dirty = entry.root_stubbed || !entry.root_source ||
                    entry.root_source->path != root_source.path ||
                    entry.root_source->text != root_source.text;

  const int64_t now_ns = wall_now_ns();
  const size_t unit_count = entry.non_root_stamps.size();
  std::atomic<bool> ok{true};
  std::vector<std::optional<DirtyNonRootUnit>> dirty_slots(unit_count);
  std::vector<std::optional<std::pair<FileStatMeta, int64_t>>> refreshed_slots(
      unit_count);

  // Validate all non-root source files and embedded files (stat + 2s
  // racily-clean content check). Embedded file drift or shipped_std drift or
  // deleted/too-large file => full miss (`ok = false`). User non-root source
  // content change => classified as dirty in `dirty_slots[idx]`.
  const auto check_unit = [&](size_t idx) {
    if (!ok.load(std::memory_order_relaxed)) {
      return false;
    }
    const auto& stamp = entry.non_root_stamps[idx];
    const auto& unit = *entry.program->units[idx + 1];
    if (!unit.source) {
      ok.store(false, std::memory_order_relaxed);
      return false;
    }
    // Embedded files must all remain identical; any change forces a full miss.
    if (stamp.embedded_stats.size() != unit.embedded.size()) {
      ok.store(false, std::memory_order_relaxed);
      return false;
    }
    for (size_t e = 0; e < stamp.embedded_stats.size(); ++e) {
      const auto& [epath, estat, edigest] = stamp.embedded_stats[e];
      const auto cur_estat = QueryFileStat(fs::path(epath));
      if (!cur_estat || *cur_estat != estat) {
        ok.store(false, std::memory_order_relaxed);
        return false;
      }
      if (!stat_outside_racy_window(*cur_estat, stamp.stored_at_ns) ||
          !stat_outside_racy_window(*cur_estat, now_ns)) {
        const auto read = ReadBounded(fs::path(epath), embed_size_limit());
        if (read.status != BoundedRead::kOk ||
            hash_bytes(read.text) != edigest ||
            read.text != unit.embedded[e].bytes) {
          ok.store(false, std::memory_order_relaxed);
          return false;
        }
      }
    }

    const fs::path upath(stamp.canonical_path);
    const auto cur_stat = QueryFileStat(upath);
    if (!cur_stat || cur_stat->size > source_limit) {
      ok.store(false, std::memory_order_relaxed);
      return false;
    }
    if (*cur_stat == stamp.stat &&
        stat_outside_racy_window(*cur_stat, stamp.stored_at_ns) &&
        stat_outside_racy_window(*cur_stat, now_ns)) {
      return true;  // clean with zero file reads!
    }

    // Either stat drifted (edit or touch) or inside 2s racily-clean window:
    // read once.
    const int64_t read_start_ns = wall_now_ns();
    auto read = ReadBounded(upath, source_limit);
    const auto post_stat = QueryFileStat(upath);
    if (read.status != BoundedRead::kOk) {
      ok.store(false, std::memory_order_relaxed);
      return false;
    }
    const Digest raw_digest = hash_bytes(read.text);
    if (raw_digest == stamp.compiled_raw_digest &&
        read.text == unit.source->text) {
      // Bytes unchanged (touch or racily-clean match): refresh stat +
      // stored_at_ns so this clean file can re-enter the zero-read stat fast
      // path once outside the 2s window.
      if (post_stat && *post_stat == *cur_stat &&
          (*cur_stat != stamp.stat ||
           !stat_outside_racy_window(*cur_stat, stamp.stored_at_ns))) {
        refreshed_slots[idx] =
            std::pair<FileStatMeta, int64_t>{*cur_stat, read_start_ns};
      }
      return true;
    }
    // Content changed! Shipped stdlib edits always force a full miss.
    if (unit.shipped_std) {
      ok.store(false, std::memory_order_relaxed);
      return false;
    }
    DirtyNonRootUnit dirty;
    dirty.unit_index = idx + 1;
    dirty.stat =
        (post_stat && *post_stat == *cur_stat) ? *cur_stat : FileStatMeta{};
    dirty.source_text = std::move(read.text);
    dirty.raw_digest = raw_digest;
    dirty_slots[idx] = std::move(dirty);
    return true;
  };

  if (unit_count >= 16 && workers > 1) {
    const auto escaped =
        RunPool(std::min(workers, unit_count), unit_count, check_unit);
    for (const auto& e : escaped) {
      if (e) {
        return false;
      }
    }
  } else {
    for (size_t i = 0; i < unit_count; ++i) {
      if (!check_unit(i)) {
        return false;
      }
    }
  }
  if (!ok.load(std::memory_order_relaxed)) {
    return false;
  }

  // Validate all deduplicated filesystem probes (imports, negative lookups, dir
  // listings).
  const size_t probe_count = entry.unique_probes.size();
  const auto check_probe = [&](size_t idx) {
    if (!ok.load(std::memory_order_relaxed)) {
      return false;
    }
    const auto& probe = entry.unique_probes[idx];
    if (EvaluateProbe(probe) != probe.result) {
      ok.store(false, std::memory_order_relaxed);
      return false;
    }
    return true;
  };
  if (probe_count >= 32 && workers > 1) {
    const auto escaped =
        RunPool(std::min(workers, probe_count), probe_count, check_probe);
    for (const auto& e : escaped) {
      if (e) {
        return false;
      }
    }
  } else {
    for (size_t i = 0; i < probe_count; ++i) {
      if (!check_probe(i)) {
        return false;
      }
    }
  }
  if (!ok.load(std::memory_order_relaxed)) {
    return false;
  }

  for (size_t idx = 0; idx < unit_count; ++idx) {
    if (dirty_slots[idx]) {
      diff.dirty_non_root.push_back(std::move(*dirty_slots[idx]));
    } else if (refreshed_slots[idx]) {
      diff.refreshed_stamps.emplace_back(idx + 1, refreshed_slots[idx]->first,
                                         refreshed_slots[idx]->second);
    }
  }
  diff.usable = true;
  return true;
}

bool daemon_validate_warm_program(const WarmProgramEntry& entry,
                                  size_t source_limit, size_t workers) {
  Source dummy_root;
  if (entry.root_source) {
    dummy_root.path = entry.root_source->path;
    dummy_root.text = entry.root_source->text;
  }
  WarmProgramDiff diff;
  return daemon_diff_warm_program(entry, dummy_root, source_limit, workers,
                                  diff) &&
         diff.dirty_non_root.empty();
}

}  // namespace crux
