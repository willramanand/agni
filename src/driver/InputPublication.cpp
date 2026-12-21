#include "driver/InputPublication.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <optional>
#include <string>
#include <system_error>
#include <vector>

#include "base/concurrency/WorkerLimits.hpp"
#include "base/concurrency/WorkerPool.hpp"
#include "base/Digest.hpp"
#include "cache/InputManifest.hpp"
#include "cache/Manifest.hpp"
#include "cache/Products.hpp"
#include "daemon/WarmProgram.hpp"
#include "driver/BuildIdentity.hpp"
#include "driver/CacheState.hpp"
#include "driver/Dependencies.hpp"
#include "driver/FileRequest.hpp"
#include "driver/WarmRecheck.hpp"
#include "link/VendorNotices.hpp"
#include "model/Program.hpp"
#include "model/Unit.hpp"
#include "noop.hpp"
#include "platform/Files.hpp"
#include "platform/VendorCatalog.hpp"
#include "source/SourceFile.hpp"
#include "source/SourceLimits.hpp"

namespace Agni {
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
    vendor_recorded = link.m_Error.empty();
    const auto is_vendor_archive = [&](const fs::path& file) {
      return std::find(link.m_Archives.begin(), link.m_Archives.end(), file) !=
             link.m_Archives.end();
    };
    for (const auto& file :
         VendorNoopInputs(link, vendor_dir, file_request.output)) {
      const auto limit = is_vendor_archive(file)
                             ? k_ObjectSizeLimit
                             : static_cast<uint64_t>(SourceSizeLimit());
      const auto digest = cache_state.stat_index.ProductDigestOf(file, limit);
      if (!digest || !vendor_recorded) {
        vendor_recorded = false;
        break;
      }
      timings.counters.bytes_hashed += digest->m_Size;
      vendor_files.push_back({file.string(), digest->m_Size, digest->m_Digest});
    }
  }

  return vendor_recorded;
}
std::vector<Digest> InputPublication::RecordSources(
    InputManifest& record, const WarmRecheck& warm) const {
  const size_t unit_count = program.m_Units.size();
  std::vector<Digest> source_digests(unit_count);
  if (warm.reused && warm.cached && warm.cached->m_Secret == cache_state.secret &&
      warm.cached->m_SourceDigests.size() == unit_count) {
    source_digests = warm.cached->m_SourceDigests;
    for (const size_t u : warm.dirty_units) {
      if (u < unit_count) {
        source_digests[u] =
            ProductDigest(cache_state.secret, program.m_Units[u]->m_Source->m_Text);
      }
    }
  } else {
    RunPool(file_request.jobs ? std::min(file_request.jobs, unit_count)
                              : DefaultWorkers(unit_count),
            unit_count, [&](size_t i) {
              source_digests[i] = ProductDigest(
                  cache_state.secret, program.m_Units[i]->m_Source->m_Text);
              return true;
            });
  }
  for (size_t i = 0; i < unit_count; ++i) {
    const auto& unit = program.m_Units[i];
    const auto& text_now = unit->m_Source->m_Text;
    timings.counters.bytes_hashed += text_now.size();
    record.m_Files.push_back(
        {unit->m_Source->m_Path, text_now.size(), source_digests[i]});
    // L4 (D642): the bytes this build embedded (not a re-read), so an edit to
    // an embedded file is never a no-op hit.
    for (const auto& file : unit->m_Embedded) {
      timings.counters.bytes_hashed += file.m_Bytes.size();
      record.m_Files.push_back({file.m_Path, file.m_Bytes.size(),
                              ProductDigest(cache_state.secret, file.m_Bytes)});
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
      cgu_manifest.m_Status == BoundedRead::Status::Ok && executable) {
    InputManifest record;
    record.m_Context = InputContext(cache_state.secret,
                                  noop_context_fields(build_identity.request));
    record.m_Output = file_request.output.string();
    record.m_CguManifest = ProductDigest(cache_state.secret, cgu_manifest.m_Text);
    record.m_CguCount = cgu_count;
    record.m_Executable = executable->m_Digest;
    record.m_Files.reserve(program.m_Units.size());
    // P2 b1: the source digests on the pool (-j), recorded in unit order.
    result.saved_source_digests = RecordSources(record, warm);
    record.m_Files.insert(record.m_Files.end(), result.vendor_files.begin(),
                        result.vendor_files.end());
    if (!cache_state.placed_dev_deps_runtime.empty() &&
        cache_state.placed_dev_deps_digest) {
      timings.counters.bytes_hashed += cache_state.placed_dev_deps_digest->m_Size;
      record.m_Files.push_back({cache_state.placed_dev_deps_runtime.string(),
                              cache_state.placed_dev_deps_digest->m_Size,
                              cache_state.placed_dev_deps_digest->m_Digest});
    }
    record.m_Probes = UniqueInputProbes(program);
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
}  // namespace Agni
