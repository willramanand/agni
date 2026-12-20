#include "driver/input_publication.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <expected>
#include <filesystem>
#include <optional>
#include <string>
#include <system_error>
#include <vector>

#include "base/concurrency/worker_limits.h"
#include "base/concurrency/worker_pool.h"
#include "base/digest.h"
#include "cache/input_manifest.h"
#include "cache/manifest.h"
#include "cache/products.h"
#include "daemon/warm_program.h"
#include "driver/build_identity.h"
#include "driver/cache_state.h"
#include "driver/dependencies.h"
#include "driver/file_request.h"
#include "driver/warm_recheck.h"
#include "link/vendor_notices.h"
#include "model/program.h"
#include "model/unit.h"
#include "noop.hpp"
#include "platform/files.h"
#include "platform/vendor_catalog.h"
#include "source/source_file.h"
#include "source/source_limits.h"

namespace crux {
namespace fs = std::filesystem;
std::expected<bool, std::string> InputPublication::RecordVendorFiles(
    const std::vector<std::string>& vendor_needed,
    std::vector<InputFile>& vendor_files) const {
  // H1.3a: debug / remap builds record one too (their level is a context
  // field).
  // D-C38 (D-C36 follow-up): a vendored build records the vendored install
  // files, the archives it linked and its notices file as inputs, so an
  // unchanged vendored build takes the no-op too; any of them unreadable -> no
  // manifest (CGU-hit path).
  bool vendor_recorded = true;
  if (cache_state.use_store && !vendor_needed.empty()) {
    const auto vendor_dir_res = TryVendorRoot();
    if (!vendor_dir_res) {
      return std::unexpected(vendor_dir_res.error());
    }
    const auto& vendor_dir = *vendor_dir_res;
    const auto link = VendorLinkInputs(vendor_needed, vendor_dir);
    vendor_recorded = link.error.empty();
    const auto is_vendor_archive = [&](const fs::path& file) {
      return std::find(link.archives.begin(), link.archives.end(), file) !=
             link.archives.end();
    };
    for (const auto& file :
         VendorNoopInputs(link, vendor_dir, file_request.output)) {
      const auto limit = is_vendor_archive(file)
                             ? kObjectSizeLimit
                             : static_cast<uint64_t>(source_size_limit());
      const auto digest = cache_state.stat_index.ProductDigestOf(file, limit);
      if (!digest || !vendor_recorded) {
        vendor_recorded = false;
        break;
      }
      timings.counters.bytes_hashed += digest->size;
      vendor_files.push_back({file.string(), digest->size, digest->digest});
    }
  }

  return vendor_recorded;
}
std::vector<Digest> InputPublication::RecordSources(
    InputManifest& record, const WarmRecheck& warm) const {
  const size_t unit_count = program.units.size();
  std::vector<Digest> source_digests(unit_count);
  if (warm.reused && warm.cached && warm.cached->secret == cache_state.secret &&
      warm.cached->source_digests.size() == unit_count) {
    source_digests = warm.cached->source_digests;
    for (const size_t u : warm.dirty_units) {
      if (u < unit_count) {
        source_digests[u] =
            ProductDigest(cache_state.secret, program.units[u]->source->text);
      }
    }
  } else {
    for (const auto& error :
         RunPool(file_request.jobs ? std::min(file_request.jobs, unit_count)
                                   : DefaultWorkers(unit_count),
                 unit_count, [&](size_t i) {
                   source_digests[i] = ProductDigest(
                       cache_state.secret, program.units[i]->source->text);
                   return true;
                 })) {
      if (error) {
        std::rethrow_exception(error);
      }
    }
  }
  for (size_t i = 0; i < unit_count; ++i) {
    const auto& unit = program.units[i];
    const auto& text_now = unit->source->text;
    timings.counters.bytes_hashed += text_now.size();
    record.files.push_back(
        {unit->source->path, text_now.size(), source_digests[i]});
    // L4 (D642): the bytes this build embedded (not a re-read), so an edit to
    // an embedded file is never a no-op hit.
    for (const auto& file : unit->embedded) {
      timings.counters.bytes_hashed += file.bytes.size();
      record.files.push_back({file.path, file.bytes.size(),
                              ProductDigest(cache_state.secret, file.bytes)});
    }
  }

  return source_digests;
}
std::expected<RecordedInputs, std::string> InputPublication::Write(
    const fs::path& input_manifest_file, const fs::path& request_slot,
    const fs::path& slot, const std::vector<std::string>& vendor_needed,
    const WarmRecheck& warm, const std::optional<FileDigest>& linked_product,
    size_t cgu_count) const {
  RecordedInputs result;
  if (request_slot != slot) {
    if (const auto links_ok =
            try_check_cache_links(file_request.cache_root, request_slot);
        !links_ok) {
      return std::unexpected(links_ok.error());
    }
  }
  std::optional<std::string> text;
  const auto cgu_manifest =
      ReadBounded(cache_state.manifest_file,
                  ManifestSizeBound(ManifestReadEntries(cgu_count)));
  const auto executable =
      linked_product ? linked_product
                     : FileProductDigest(cache_state.secret,
                                         file_request.output, UINT64_MAX);
  const auto vendor_recorded_res =
      RecordVendorFiles(vendor_needed, result.vendor_files);
  if (!vendor_recorded_res) {
    return std::unexpected(vendor_recorded_res.error());
  }
  const bool vendor_recorded = *vendor_recorded_res;
  if (cache_state.use_store && vendor_recorded &&
      cgu_manifest.status == BoundedRead::kOk && executable) {
    InputManifest record;
    record.context = InputContext(cache_state.secret,
                                  noop_context_fields(build_identity.request));
    record.output = file_request.output.string();
    record.cgu_manifest = ProductDigest(cache_state.secret, cgu_manifest.text);
    record.cgu_count = cgu_count;
    record.executable = executable->digest;
    record.files.reserve(program.units.size());
    // P2 b1: the source digests on the pool (-j), recorded in unit order.
    result.saved_source_digests = RecordSources(record, warm);
    record.files.insert(record.files.end(), result.vendor_files.begin(),
                        result.vendor_files.end());
    if (!cache_state.placed_dev_deps_runtime.empty() &&
        cache_state.placed_dev_deps_digest) {
      timings.counters.bytes_hashed += cache_state.placed_dev_deps_digest->size;
      record.files.push_back({cache_state.placed_dev_deps_runtime.string(),
                              cache_state.placed_dev_deps_digest->size,
                              cache_state.placed_dev_deps_digest->digest});
    }
    record.probes = UniqueInputProbes(program);
    text = FormatInputManifest(cache_state.secret, record,
                               InputManifestSizeBound());
  }
  if (text) {
    std::error_code ec;
    fs::create_directories(input_manifest_file.parent_path(), ec);
    if (auto wr = TryReplaceFileContents(input_manifest_file, *text); !wr) {
      return std::unexpected(wr.error());
    }
  } else {
    std::error_code ignored;
    fs::remove(input_manifest_file, ignored);
  }

  return result;
}
}  // namespace crux
