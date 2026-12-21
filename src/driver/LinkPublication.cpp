#include "driver/LinkPublication.hpp"

#include <algorithm>
#include <cstddef>
#include <expected>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include "backend/IrFailure.hpp"
#include "base/Digest.hpp"
#include "cache/ObjectStore.hpp"
#include "cache/Products.hpp"
#include "driver/BuildIdentity.hpp"
#include "driver/CacheState.hpp"
#include "driver/CguArtifacts.hpp"
#include "driver/EmitUnit.hpp"
#include "driver/FilePlan.hpp"
#include "driver/FileRequest.hpp"
#include "driver/LinkRuntime.hpp"
#include "driver/LinkStaging.hpp"
#include "driver/SharedDependencies.hpp"
#include "link/DevDeps.hpp"
#include "link/LinkOptions.hpp"
#include "link/VendorNotices.hpp"
#include "noop.hpp"
#include "platform/FileStat.hpp"
#include "platform/Files.hpp"
#include "source/SourceFile.hpp"
#include "stage_timer.hpp"
#include "support/Fingerprint.hpp"
#include "target.hpp"

namespace Agni {
namespace fs = std::filesystem;
std::expected<void, std::string> LinkPublication::PublishIr() const {
  std::error_code ignored;
  const auto cgu_count = artifacts.keys.size();
  // Files of a CGU index this build does not have (an earlier build of the slot
  // had
  // more CGUs): `<prefix><n><suffix>` with n >= cgu_count.
  const auto remove_stale = [&](const fs::path& directory,
                                const std::string& prefix,
                                const std::string& suffix) {
    std::vector<fs::path> stale;
    for (fs::directory_iterator it(directory, ignored), end;
         !ignored && it != end; it.increment(ignored)) {
      const auto& entry = *it;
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
    std::error_code dir_ec;
    fs::create_directories(cache_state.ir_directory, dir_ec);
    if (dir_ec) {
      return std::unexpected("cannot create IR directory " +
                             cache_state.ir_directory.string() + ": " +
                             dir_ec.message());
    }
    for (size_t i = 0; i < cgu_count; ++i) {
      if (auto pub = TryPublishFile(staged_irs / IrName(i),
                                    cache_state.ir_directory / IrName(i));
          !pub) {
        return std::unexpected(pub.error());
      }
    }
    remove_stale(cache_state.ir_directory, "", ".ll");
  } else {
    // No ir/ unless asked for: an older one would describe another build.
    fs::remove_all(cache_state.ir_directory, ignored);
  }
  return {};
}
std::expected<void, std::string> LinkPublication::PublishRuntime() const {
  std::error_code ignored;
  // Kept in the slot (unrecorded: the executable record covers its content) for
  // link-only experiments (`panic.o` contract).
  if (fs::exists(staged_runtime, ignored)) {
    if (auto pub = TryPublishFile(staged_runtime, cache_state.runtime_object);
        !pub) {
      return std::unexpected(pub.error());
    }
  } else {
    const auto existing_rt = QueryFileStat(cache_state.runtime_object)
                                 ? cache_state.stat_index.RawFingerprintOf(
                                       cache_state.runtime_object,
                                       file_plan.runtime_bytes.size() + 1)
                                 : std::nullopt;
    if (!existing_rt || *existing_rt != build_identity.runtime_fp) {
      if (auto wr = TryWriteWholeFile(staged_runtime, file_plan.runtime_bytes);
          !wr) {
        return std::unexpected(wr.error());
      }
      if (auto pub = TryPublishFile(staged_runtime, cache_state.runtime_object);
          !pub) {
        return std::unexpected(pub.error());
      }
    }
  }
  return {};
}
std::expected<void, std::string> LinkPublication::PublishPdb() const {
  std::error_code ignored;

  auto pdb = is_reloadable ? file_request.output.parent_path() /
                                 (file_request.output.stem().string() + "-" +
                                  reload_nonce + ".pdb")
                           : file_request.output;
  if (!is_reloadable) {
    pdb.replace_extension(".pdb");
  }
  if (fs::exists(staged_pdb.path, ignored)) {
    if (auto pub = TryPublishFile(staged_pdb.path, pdb); !pub) {
      return std::unexpected(pub.error());
    }
  } else if (!is_reloadable &&
             std::string_view(file_plan.selected->os) == "windows") {
    // A debug-off build retires the PDB an earlier debug build left.
    fs::remove(pdb, ignored);
  }
  return {};
}
std::expected<void, std::string> LinkPublication::PublishSanitizer() const {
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
    std::error_code copy_ec;
    fs::copy_file(dll, staged_dll.path, fs::copy_options::overwrite_existing,
                  copy_ec);
    if (copy_ec) {
      return std::unexpected("cannot copy sanitizer runtime " + dll.string() +
                             ": " + copy_ec.message());
    }
    const auto dst_dll = file_request.output.parent_path() / dll.filename();
    if (auto pub = TryPublishFile(staged_dll.path, dst_dll); !pub) {
      // A concurrent sibling build (e.g. parallel `tests/*.agni`) may have
      // already published the identical DLL and started a test process holding
      // it open. Verify exact BLAKE3 content match before accepting the
      // existing DLL.
      if (sanitizer_runtime_missing(*file_plan.selected, file_request.sanitize,
                                    file_request.output)) {
        return std::unexpected(pub.error());
      }
      std::error_code ec;
      const auto src_size = fs::file_size(dll, ec);
      if (ec) {
        return std::unexpected(pub.error());
      }
      const auto dst_size = fs::file_size(dst_dll, ec);
      if (ec || dst_size != src_size) {
        return std::unexpected(pub.error());
      }
      const auto dst_fp = TryFileFingerprint(dst_dll);
      const auto src_fp = TryFileFingerprint(dll);
      if (!dst_fp || !src_fp || *dst_fp != *src_fp) {
        return std::unexpected(pub.error());
      }
    }
  }
  return {};
}
std::expected<void, std::string> LinkPublication::PublishImportLibrary() const {
  std::error_code ignored;
  if (fs::exists(staged_implib.path, ignored)) {
    auto implib = file_request.output;
    implib.replace_extension(".lib");
    if (auto pub = TryPublishFile(staged_implib.path, implib); !pub) {
      return std::unexpected(pub.error());
    }
  }
  return {};
}
std::expected<void, std::string> LinkPublication::PublishSharedDependencies(
    const SharedDependencies& shared) const {
  const auto& dev_deps_result = shared.result;
  std::error_code ignored;
  if (dev_deps_result) {
    const fs::path dst_rt = file_request.output.parent_path() /
                            dev_deps_result->m_RuntimeLib.filename();
    bool need_place = true;
    if (QueryFileStat(dst_rt)) {
      const auto existing =
          cache_state.stat_index.ProductDigestOf(dst_rt, k_DevDepsMaxBytes);
      if (existing && existing->m_Size == dev_deps_result->m_RuntimeDigest.m_Size &&
          DigestEqual(existing->m_Digest,
                      dev_deps_result->m_RuntimeDigest.m_Digest)) {
        need_place = false;
      }
    }
    if (need_place) {
      const RemoveOnExit staged_rt_lib(file_request.output.parent_path() /
                                       ("." + dst_rt.filename().string() +
                                        (".agni-staged-") +
                                        UniqueStagingSuffix()));
      std::error_code copy_ec;
      fs::copy_file(dev_deps_result->m_RuntimeLib, staged_rt_lib.path,
                    fs::copy_options::overwrite_existing, copy_ec);
      if (copy_ec) {
        return std::unexpected("cannot copy dev-deps runtime " +
                               dev_deps_result->m_RuntimeLib.string() + ": " +
                               copy_ec.message());
      }
      if (auto pub = TryPublishFile(staged_rt_lib.path, dst_rt); !pub) {
        const auto existing =
            FileProductDigest(cache_state.secret, dst_rt, k_DevDepsMaxBytes);
        if (!existing ||
            existing->m_Size != dev_deps_result->m_RuntimeDigest.m_Size ||
            !DigestEqual(existing->m_Digest,
                         dev_deps_result->m_RuntimeDigest.m_Digest)) {
          return std::unexpected(pub.error());
        }
      }
    }
    cache_state.placed_dev_deps_runtime = dst_rt;
    cache_state.placed_dev_deps_digest = dev_deps_result->m_RuntimeDigest;
    if (cache_state.use_store) {
      if (auto ok = TryRequireNoLinks(cache, fs::path("dev-deps-sidecar"),
                                      "dev-deps sidecar");
          !ok) {
        return std::unexpected(ok.error());
      }
      if (auto wr = TryReplaceFileContents(
              cache_state.dev_deps_sidecar_file,
              format_dev_deps_sidecar(
                  cache_state.secret,
                  dev_deps_result->m_RuntimeLib.filename().string(),
                  dev_deps_result->m_RuntimeDigest));
          !wr) {
        return std::unexpected(wr.error());
      }
    }
  } else if (cache_state.use_store) {
    if (file_plan.dev_shared_deps_active) {
      if (auto ok = TryRequireNoLinks(cache, fs::path("dev-deps-sidecar"),
                                      "dev-deps sidecar");
          !ok) {
        return std::unexpected(ok.error());
      }
      if (auto wr = TryReplaceFileContents(
              cache_state.dev_deps_sidecar_file,
              format_dev_deps_sidecar_none(cache_state.secret));
          !wr) {
        return std::unexpected(wr.error());
      }
    } else {
      fs::remove(cache_state.dev_deps_sidecar_file, ignored);
    }
  }
  return {};
}
std::expected<Digest, std::string> LinkPublication::Publish(
    Source& /*source*/, Timings& timings, const SharedDependencies& shared,
    std::optional<FileDigest>& linked_product) const {
  // The executable record, taken before publication: re-reading the published
  // path
  // afterwards could hash another writer's file.
  const auto linked = timings.measure("exe_record", [&] {
    FileDigest product;
    auto record =
        ExecutableRecord(cache_state.secret, build_identity.link_identity,
                         artifacts.keys, staged_output.path, &product);
    if (record) {
      linked_product = product;
    }
    return record;
  });
  if (!linked) {
    return std::unexpected("cannot read the linked executable " +
                           staged_output.path.string());
  }
  StageScope publish("publish");
  std::error_code ignored;
  if (auto r = PublishIr(); !r) return std::unexpected(r.error());
  if (auto r = PublishRuntime(); !r) return std::unexpected(r.error());
  if (auto r = PublishPdb(); !r) return std::unexpected(r.error());
  if (auto r = PublishSanitizer(); !r) return std::unexpected(r.error());
  if (auto r = PublishImportLibrary(); !r) return std::unexpected(r.error());
  if (auto r = PublishSharedDependencies(shared); !r) {
    return std::unexpected(r.error());
  }
  if (auto pub = TryPublishFile(staged_output.path, file_request.output);
      !pub) {
    return std::unexpected(pub.error());
  }
  if (is_reloadable) {
    const auto staged_stamp = staging.path / "reload.stamp";
    if (auto wr = TryWriteWholeFile(
            staged_stamp, reload_nonce + "\n" +
                              file_request.output.filename().string() + "\n");
        !wr) {
      return std::unexpected(wr.error());
    }
    if (auto pub = TryPublishFile(
            staged_stamp, fs::path(file_request.output.string() + ".reload"));
        !pub) {
      return std::unexpected(pub.error());
    }
  }
  // D-C8 / D-C34: `<output>.THIRD_PARTY_NOTICES.txt` when vendored C linked; a
  // build without it retires the one an earlier build wrote.
  if (std::string notices_error;
      !WriteThirdPartyNotices(file_request.output, runtime.vendored.m_Libs,
                              runtime.vendor_dir, notices_error)) {
    return std::unexpected(notices_error);
  }
  // A good build retires the slot's earlier failed module.
  fs::remove(FailedIrPath(cache), ignored);
  publish.stop();

  return *linked;
}
}  // namespace Agni
