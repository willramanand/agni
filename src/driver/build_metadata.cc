#include "driver/build_metadata.h"

#include <algorithm>
#include <cstddef>
#include <exception>
#include <expected>
#include <filesystem>
#include <optional>
#include <string>
#include <system_error>
#include <string_view>
#include <utility>
#include <vector>

#include "base/concurrency/worker_limits.h"
#include "base/concurrency/worker_pool.h"
#include "base/hash.h"
#include "config.hpp"
#include "daemon/warm_program.h"
#include "driver/cache_state.h"
#include "driver/cgu_artifacts.h"
#include "driver/file_plan.h"
#include "driver/file_request.h"
#include "driver/warm_recheck.h"
#include "model/interface.h"
#include "model/module.h"
#include "model/program.h"
#include "model/unit.h"
#include "noop.hpp"
#include "partition/partition.h"
#include "platform/environment.h"
#include "platform/files.h"
#include "support/json_escape/JsonEscape.hpp"
#include "source/source_file.h"
#include "support/fingerprint.h"
#include "target.hpp"
#include "verify_incremental.hpp"

namespace crux {
namespace fs = std::filesystem;

std::vector<std::string> BuildMetadata::FingerprintSources(
    const WarmRecheck& warm) const {
  // P2 b1: the source fingerprints on the pool (-j); each interface fingerprint
  // taken from
  // the interface-surface memo when the cache keys computed it (else computed
  // on the pool).
  const size_t unit_count = program.units.size();
  std::vector<std::string> source_fingerprints(unit_count);
  if (warm.reused && warm.cached &&
      warm.cached->source_fingerprints.size() == unit_count) {
    source_fingerprints = warm.cached->source_fingerprints;
    for (const size_t u : warm.dirty_units) {
      if (u < unit_count) {
        source_fingerprints[u] = fingerprint(program.units[u]->source->text);
      }
    }
  } else {
    for (const auto& error :
         RunPool(file_request.jobs ? std::min(file_request.jobs, unit_count)
                                   : DefaultWorkers(unit_count),
                 unit_count, [&](size_t i) {
                   source_fingerprints[i] =
                       fingerprint(program.units[i]->source->text);
                   return true;
                 })) {
      if (error) {
        std::rethrow_exception(error);
      }
    }
  }

  return source_fingerprints;
}
void BuildMetadata::AppendUnits(
    std::string& metadata,
    const std::vector<std::string>& source_fingerprints) const {
  const size_t unit_count = program.units.size();
  const auto* surfaces = program.interface_surfaces.get();
  // Phase 5B: compute any missing interface fingerprints in parallel (now
  // stream-free).
  std::vector<std::pair<std::string, size_t>> missing_ifaces(unit_count);
  std::vector<size_t> need_iface;
  for (size_t i = 0; i < unit_count; ++i) {
    if (!surfaces || i >= surfaces->interface_fingerprints.size() ||
        surfaces->interface_fingerprints[i].first.empty()) {
      need_iface.push_back(i);
    }
  }
  if (need_iface.size() >= 4) {
    const size_t w = file_request.jobs
                         ? std::min(file_request.jobs, need_iface.size())
                         : DefaultWorkers(need_iface.size());
    for (const auto& error : RunPool(w, need_iface.size(), [&](size_t idx) {
           const size_t u = need_iface[idx];
           const std::string text = interface_text(program.units[u]->module);
           missing_ifaces[u] = {fingerprint(text), text.size()};
           return true;
         })) {
      if (error) {
        std::rethrow_exception(error);
      }
    }
  } else {
    for (const size_t u : need_iface) {
      const std::string text = interface_text(program.units[u]->module);
      missing_ifaces[u] = {fingerprint(text), text.size()};
    }
  }
  for (size_t i = 0; i < unit_count; ++i) {
    const auto& unit = *program.units[i];
    timings.counters.bytes_hashed += unit.source->text.size();
    std::string_view surface_fingerprint;
    if (surfaces && i < surfaces->interface_fingerprints.size() &&
        !surfaces->interface_fingerprints[i].first.empty()) {
      surface_fingerprint = surfaces->interface_fingerprints[i].first;
      timings.counters.bytes_hashed +=
          surfaces->interface_fingerprints[i].second;
    } else {
      surface_fingerprint = missing_ifaces[i].first;
      timings.counters.bytes_hashed += missing_ifaces[i].second;
    }
    if (i) {
      metadata.push_back(',');
    }
    metadata += "{\"name\":";
    metadata += Agni::Support::JsonString(unit.module.name);
    metadata += ",\"file\":";
    metadata += Agni::Support::JsonString(unit.source->path);
    metadata += ",\"source_fingerprint\":";
    metadata += Agni::Support::JsonString(source_fingerprints[i]);
    metadata += ",\"public_interface_fingerprint\":";
    metadata += Agni::Support::JsonString(std::string(surface_fingerprint));
    metadata += ",\"inactive_spans\":[";
    for (size_t j = 0; j < unit.inactive_spans.size(); ++j) {
      if (j) {
        metadata.push_back(',');
      }
      metadata += "{\"start_byte\":";
      metadata += std::to_string(unit.inactive_spans[j].start);
      metadata += ",\"end_byte\":";
      metadata += std::to_string(unit.inactive_spans[j].end);
      metadata.push_back('}');
    }
    metadata += "]}";
  }
}
void BuildMetadata::AppendObjects(
    std::string& metadata, std::optional<std::string>& build_record) const {
  const size_t cgu_count = cgus.cgus.size();
  // 0.2 (P1c 14b): per CGU, in CGU order: name (module, `#<bucket>` when split,
  // D36;
  // `<program>` for the whole-program CGU), store key, object digest, whether
  // reused.
  metadata += "],\"cgus\":[";
  for (size_t i = 0; i < cgu_count; ++i) {
    const auto& cgu = cgus.cgus[i];
    std::string name =
        cgu.whole_program   ? std::string("<program>")
        : cgu.std_instances ? std::string("<std-instances>")  // Phase 7B
        : cgu.instances     ? std::string("<instances>")      // P2 b7 shard
                            : program.units[cgu.unit]->module.name;
    if (cgu.buckets > 1) {
      name += '#' + std::to_string(cgu.bucket);
    }
    const std::string key_hex = ToHex(artifacts.keys[i]);
    const std::string digest_hex = ToHex(artifacts.digests[i]);
    if (i) {
      metadata.push_back(',');
    }
    metadata += "{\"name\":";
    metadata += Agni::Support::JsonString(name);
    metadata += ",\"key\":\"";
    metadata += key_hex;
    metadata += "\",\"digest\":\"";
    metadata += digest_hex;
    metadata += "\",\"reused\":";
    metadata += artifacts.reused[i] ? "true" : "false";
    metadata.push_back('}');
    if (build_record) {
      // Where the linked object is kept: the store (a built one that could not
      // be stored stays in staging, removed below; the verifier then copies
      // nothing).
      *build_record += build_record_cgu(
          i, name, key_hex, digest_hex, artifacts.reused[i],
          artifacts.reused[i]
              ? artifacts.objects[i]
              : cache_state.store.ObjectPath(artifacts.keys[i]));
    }
  }
}
std::expected<std::vector<std::string>, std::string> BuildMetadata::Write(
    const Source& source, const FilePlan& file_plan, const WarmRecheck& warm,
    const fs::path& cache) const {
  const size_t cgu_count = cgus.cgus.size();
  // P2 b8: the build record --verify-incremental compares
  // (verify_incremental.hpp).
  const auto build_record_env =
      TryEnvironmentValue("AGNI_INTERNAL_BUILD_RECORD");
  const std::optional<std::string> build_record_file =
      build_record_env ? *build_record_env : std::optional<std::string>{};
  std::optional<std::string> build_record;
  if (build_record_file && !build_record_file->empty()) {
    std::error_code rec_ec;
    const auto abs = fs::absolute(file_request.output, rec_ec);
    build_record =
        build_record_header(rec_ec ? file_request.output : abs, false);
  }
  // Content hashes (sources, interfaces) count toward the bytes_hashed counter.
  auto content_fingerprint = [&](const std::string& text) {
    timings.counters.bytes_hashed += text.size();
    return fingerprint(text);
  };
  std::string metadata;
  metadata.reserve(4096 + program.units.size() * 256 + cgu_count * 256);
  metadata += "{\"schema_version\":\"0.2\",\"source_fingerprint\":";
  metadata += Agni::Support::JsonString(content_fingerprint(source.text));
  metadata += ",\"public_interface_fingerprint\":";
  metadata +=
      Agni::Support::JsonString(content_fingerprint(interface_text(program.units[0]->module)));
  metadata += ",\"target\":";
  metadata += Agni::Support::JsonString(file_plan.triple);
  metadata += ",\"target_model\":";
  metadata += target_description_json(*file_plan.selected);
  metadata += ",\"optimization\":";
  metadata += Agni::Support::JsonString(file_plan.option);
  metadata += ",\"llvm_version\":\"" CRUX_LLVM_VERSION "\",\"output\":";
  metadata += Agni::Support::JsonString(file_request.output.string());
  metadata += ",\"modules\":[";
  auto source_fingerprints = FingerprintSources(warm);
  AppendUnits(metadata, source_fingerprints);
  AppendObjects(metadata, build_record);
  metadata += "]}\n";
  if (auto wr = TryReplaceFileContents(cache / "metadata.json", metadata);
      !wr) {
    return std::unexpected(wr.error());
  }
  if (build_record) {
    if (auto wr = TryWriteWholeFile(*build_record_file, *build_record); !wr) {
      return std::unexpected(wr.error());
    }
  }

  return source_fingerprints;
}
}  // namespace crux
