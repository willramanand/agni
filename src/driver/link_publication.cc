#include "driver/link_publication.h"

#include <algorithm>
#include <cstddef>
#include <filesystem>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include "backend/ir_failure.h"
#include "base/digest.h"
#include "cache/object_store.h"
#include "cache/products.h"
#include "driver/build_identity.h"
#include "driver/cache_state.h"
#include "driver/cgu_artifacts.h"
#include "driver/emit_unit.h"
#include "driver/file_plan.h"
#include "driver/file_request.h"
#include "driver/link_runtime.h"
#include "driver/link_staging.h"
#include "driver/shared_dependencies.h"
#include "link/dev_deps.h"
#include "link/link_options.h"
#include "link/vendor_notices.h"
#include "noop.hpp"
#include "platform/file_stat.h"
#include "platform/files.h"
#include "source/source_file.h"
#include "stage_timer.hpp"
#include "support/fingerprint.h"
#include "target.hpp"

namespace crux {
namespace fs = std::filesystem;
void LinkPublication::PublishIr() const {
  std::error_code ignored;
  const auto cgu_count = artifacts.keys.size();
  // Files of a CGU index this build does not have (an earlier build of the slot
  // had
  // more CGUs): `<prefix><n><suffix>` with n >= cgu_count.
  const auto remove_stale = [&](const fs::path& directory,
                                const std::string& prefix,
                                const std::string& suffix) {
    std::vector<fs::path> stale;
    for (const auto& entry : fs::directory_iterator(directory, ignored)) {
      const auto name = entry.path().filename().string();
      if (name.size() <= prefix.size() + suffix.size() ||
          !name.starts_with(prefix) || !name.ends_with(suffix)) {
        continue;
      }
      const auto digits = name.substr(
          prefix.size(), name.size() - prefix.size() - suffix.size());
      if (!std::all_of(digits.begin(), digits.end(),
                       [](char c) { return c >= '0' && c <= '9'; }) ||
          digits.size() > 18 || std::stoull(digits) >= cgu_count) {
        stale.push_back(entry.path());
      }
    }
    for (const auto& file : stale) {
      fs::remove(file, ignored);
    }
  };
  if (file_request.emit_llvm) {
    fs::create_directories(cache_state.ir_directory);
    for (size_t i = 0; i < cgu_count; ++i) {
      PublishFile(staged_irs / IrName(i), cache_state.ir_directory / IrName(i));
    }
    remove_stale(cache_state.ir_directory, "", ".ll");
  } else {
    // No ir/ unless asked for: an older one would describe another build.
    fs::remove_all(cache_state.ir_directory, ignored);
  }
}
void LinkPublication::PublishRuntime() const {
  std::error_code ignored;
  // Kept in the slot (unrecorded: the executable record covers its content) for
  // link-only experiments (`panic.o` contract).
  if (fs::exists(staged_runtime, ignored)) {
    PublishFile(staged_runtime, cache_state.runtime_object);
  } else {
    const auto existing_rt = QueryFileStat(cache_state.runtime_object)
                                 ? cache_state.stat_index.raw_fingerprint_of(
                                       cache_state.runtime_object,
                                       file_plan.runtime_bytes.size() + 1)
                                 : std::nullopt;
    if (!existing_rt || *existing_rt != build_identity.runtime_fp) {
      WriteWholeFile(staged_runtime, file_plan.runtime_bytes);
      PublishFile(staged_runtime, cache_state.runtime_object);
    }
  }
}
void LinkPublication::PublishPdb() const {
  std::error_code ignored;

  auto pdb = is_reloadable ? file_request.output.parent_path() /
                                 (file_request.output.stem().string() + "-" +
                                  reload_nonce + ".pdb")
                           : file_request.output;
  if (!is_reloadable) {
    pdb.replace_extension(".pdb");
  }
  if (fs::exists(staged_pdb.path, ignored)) {
    PublishFile(staged_pdb.path, pdb);
  } else if (!is_reloadable &&
             std::string_view(file_plan.selected->os) == "windows") {
    // A debug-off build retires the PDB an earlier debug build left.
    fs::remove(pdb, ignored);
  }
}
void LinkPublication::PublishSanitizer() const {
  if (sanitizer_runtime_missing(*file_plan.selected, file_request.sanitize,
                                file_request.output)) {
    // H1.5 (D510): the ASan DLL beside the executable (the loader's first
    // search dir), copied from the configured absolute path, never found on
    // PATH; before the executable, so a published sanitized exe always has its
    // runtime.
    const auto dll = AsanRuntimeDll();
    const RemoveOnExit staged_dll(file_request.output.parent_path() /
                                  ("." + dll.filename().string() +
                                   (".agni-staged-") + UniqueStagingSuffix()));
    fs::copy_file(dll, staged_dll.path, fs::copy_options::overwrite_existing);
    const auto dst_dll = file_request.output.parent_path() / dll.filename();
    try {
      PublishFile(staged_dll.path, dst_dll);
    } catch (const std::runtime_error&) {
      // A concurrent sibling build (e.g. parallel `tests/*.agni`) may have
      // already published the identical DLL and started a test process holding
      // it open. Verify exact BLAKE3 content match before accepting the
      // existing DLL.
      if (sanitizer_runtime_missing(*file_plan.selected, file_request.sanitize,
                                    file_request.output)) {
        throw;
      }
      std::error_code ec;
      const auto src_size = fs::file_size(dll, ec);
      if (ec) {
        throw;
      }
      const auto dst_size = fs::file_size(dst_dll, ec);
      if (ec || dst_size != src_size ||
          file_fingerprint(dst_dll) != file_fingerprint(dll)) {
        throw;
      }
    }
  }
}
void LinkPublication::PublishImportLibrary() const {
  std::error_code ignored;
  if (fs::exists(staged_implib.path, ignored)) {
    auto implib = file_request.output;
    implib.replace_extension(".lib");
    PublishFile(staged_implib.path, implib);
  }
}
void LinkPublication::PublishSharedDependencies(
    const SharedDependencies& shared) const {
  const auto& dev_deps_result = shared.result;
  std::error_code ignored;
  if (dev_deps_result) {
    const fs::path dst_rt = file_request.output.parent_path() /
                            dev_deps_result->runtime_lib.filename();
    bool need_place = true;
    if (QueryFileStat(dst_rt)) {
      const auto existing =
          cache_state.stat_index.product_digest_of(dst_rt, kDevDepsMaxBytes);
      if (existing && existing->size == dev_deps_result->runtime_digest.size &&
          DigestEqual(existing->digest,
                      dev_deps_result->runtime_digest.digest)) {
        need_place = false;
      }
    }
    if (need_place) {
      const RemoveOnExit staged_rt_lib(file_request.output.parent_path() /
                                       ("." + dst_rt.filename().string() +
                                        (".agni-staged-") +
                                        UniqueStagingSuffix()));
      fs::copy_file(dev_deps_result->runtime_lib, staged_rt_lib.path,
                    fs::copy_options::overwrite_existing);
      try {
        PublishFile(staged_rt_lib.path, dst_rt);
      } catch (const std::runtime_error&) {
        const auto existing =
            file_product_digest(cache_state.secret, dst_rt, kDevDepsMaxBytes);
        if (!existing ||
            existing->size != dev_deps_result->runtime_digest.size ||
            !DigestEqual(existing->digest,
                         dev_deps_result->runtime_digest.digest)) {
          throw;
        }
      }
    }
    cache_state.placed_dev_deps_runtime = dst_rt;
    cache_state.placed_dev_deps_digest = dev_deps_result->runtime_digest;
    if (cache_state.use_store) {
      RequireNoLinks(cache, fs::path("dev-deps-sidecar"), "dev-deps sidecar");
      ReplaceFileContents(cache_state.dev_deps_sidecar_file,
                          format_dev_deps_sidecar(
                              cache_state.secret,
                              dev_deps_result->runtime_lib.filename().string(),
                              dev_deps_result->runtime_digest));
    }
  } else if (cache_state.use_store) {
    if (file_plan.dev_shared_deps_active) {
      RequireNoLinks(cache, fs::path("dev-deps-sidecar"), "dev-deps sidecar");
      ReplaceFileContents(cache_state.dev_deps_sidecar_file,
                          format_dev_deps_sidecar_none(cache_state.secret));
    } else {
      fs::remove(cache_state.dev_deps_sidecar_file, ignored);
    }
  }
}
Digest LinkPublication::Publish(
    Source& source, Timings& timings, const SharedDependencies& shared,
    std::optional<FileDigest>& linked_product) const {
  // The executable record, taken before publication: re-reading the published
  // path
  // afterwards could hash another writer's file.
  const auto linked = timings.measure("exe_record", [&] {
    FileDigest product;
    auto record =
        executable_record(cache_state.secret, build_identity.link_identity,
                          artifacts.keys, staged_output.path, &product);
    if (record) {
      linked_product = product;
    }
    return record;
  });
  if (!linked) {
    throw std::runtime_error("cannot read the linked executable " +
                             staged_output.path.string());
  }
  StageScope publish("publish");
  std::error_code ignored;
  PublishIr();
  PublishRuntime();
  PublishPdb();
  PublishSanitizer();
  PublishImportLibrary();
  PublishSharedDependencies(shared);
  PublishFile(staged_output.path, file_request.output);
  if (is_reloadable) {
    const auto staged_stamp = staging.path / "reload.stamp";
    WriteWholeFile(
        staged_stamp,
        reload_nonce + "\n" + file_request.output.filename().string() + "\n");
    PublishFile(staged_stamp,
                fs::path(file_request.output.string() + ".reload"));
  }
  // D-C8 / D-C34: `<output>.THIRD_PARTY_NOTICES.txt` when vendored C linked; a
  // build without it retires the one an earlier build wrote.
  if (std::string notices_error;
      !WriteThirdPartyNotices(file_request.output, runtime.vendored.libs,
                              runtime.vendor_dir, notices_error)) {
    source.fail("E9000", notices_error, {0, 0});
  }
  // A good build retires the slot's earlier failed module.
  fs::remove(failed_ir_path(cache), ignored);
  publish.stop();

  return *linked;
}
}  // namespace crux
