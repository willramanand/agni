#include "cli/manifest_bindings.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <iostream>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "base/hash.h"
#include "ffi/bind_c/bind_c.h"
#include "ffi/bind_c/manifest.h"
#include "package/c_imports.h"
#include "package/c_inputs.h"
#include "package/error.h"
#include "package/package_graph.h"
#include "platform/files.h"
#include "support/tool_name.h"
#include "target.hpp"

namespace crux::cli {
namespace {
namespace fs = std::filesystem;
namespace cp = crux::project;
// R6a.9e slice 3 (D791): the agni.lock row of one generated (or vendored)
// output: its bind-c manifest (untrusted, bounded reader) names every header
// opened; only inputs under the package root count toward `headers` (SDK /
// system roots differ per machine), `output` = BLAKE3 of the
// `.agni` bytes as read now.
// CI.1: each package-local input is also re-read now (bounded, CRLF folded like
// bind-c): a vendored output is never regenerated, so its manifest digests
// alone would hide a header edited since `bind-c --vendor`. `vendored`: the row
// keeps the manifest digests (what the output was bound from) and `stale` marks
// a mismatch. A table bind-c just generated records the manifest digests too
// (the bytes bind-c bound, not a later re-read); a cache table under `check
// --locked` records the bytes now on disk, so an edit since the last build
// shows as drift (headers). The `bind-c` arguments for one table (argv[0] =
// "bind-c"): what Generate runs, and what a vendored table's options digest is
// recomputed from (CI.1).
std::vector<std::string> CImportArguments(const cp::Package& package,
                                          const cp::CImport& import,
                                          const crux::TargetDescription& target,
                                          const fs::path& output) {
  std::vector<std::string> arguments{"bind-c",
                                     "--header",
                                     import.header.string(),
                                     "--module",
                                     cp::CImportModuleDeclaration(import),
                                     "--target",
                                     target.name,
                                     "--out",
                                     output.string()};
  for (const auto& include : import.includes) {
    arguments.insert(arguments.end(), {"--include", include.string()});
  }
  for (const auto& include : import.system_includes) {
    arguments.insert(arguments.end(), {"--system-include", include.string()});
  }
  if (import.clang_builtins) {
    arguments.emplace_back("--clang-builtins");
  }
  for (const auto& define : import.defines) {
    arguments.insert(arguments.end(), {"--define", define});
  }
  if (!import.dylib_table.empty()) {
    arguments.insert(arguments.end(), {"--dylib-table", import.dylib_table});
  }
  // HX1.7 (L1604): the paths were checked at manifest parse; bind-c re-resolves
  // them and refuses one that a link swapped in since then takes outside the
  // package root or, for an env-rooted entry (D793), outside the canonical
  // ${NAME} value the manifest check resolved (the base, not the entry: bind-c
  // would canonicalize the entry to itself). The package root comes first: the
  // options digest spells paths relative to it.
  arguments.insert(arguments.end(), {"--confine", package.root.string()});
  for (const auto& base : import.env_bases) {
    arguments.insert(arguments.end(), {"--confine", base.string()});
  }
  return arguments;
}
// CI.1 (finding 5): a committed manifest is untrusted; its inputs are read at
// most once each and at most this many bytes in all, so a hostile one cannot
// make a check re-read the same large header a million times.
constexpr uint64_t kImportLockReadBudget = uint64_t{1} << 30;
// Where a lock row's output comes from: bind-c just wrote it (`kGenerated`),
// vendor/c-import
// (`kVendored`), or the build cache as `check --locked` finds it (`kCached`,
// never regenerated).
enum class LockRowSource { kGenerated, kVendored, kCached };
cp::CImportLock CImportLockRow(const cp::Package& package,
                               const std::string& name,
                               const cp::CImport& import,
                               const crux::TargetDescription& target,
                               const fs::path& output, LockRowSource source) {
  const bool vendored = source == LockRowSource::kVendored;
  std::string why;
  const auto manifest =
      crux::bind_c::read_manifest(crux::bind_c::manifest_path(output), why);
  if (!manifest) {
    throw cp::Error("PKG0001", "[c-import." + name +
                                   "] bind-c manifest is unusable: " + why);
  }
  if (manifest->target != target.name) {
    throw cp::Error(
        "PKG0001",
        "[c-import." + name +
            "] output was generated for another target; run " +
            std::string(crux::tool_name) +
            (vendored ? " bind-c --vendor --target " : " build --target ") +
            std::string(target.name));
  }
  std::vector<fs::path> roots{import.header.parent_path()};
  roots.insert(roots.end(), import.includes.begin(), import.includes.end());
  roots.insert(roots.end(), import.system_includes.begin(),
               import.system_includes.end());
  std::string recorded;
  std::string live;
  const auto append = [](std::string& into, const std::string& spelled,
                         std::string_view digest) {
    into += std::to_string(spelled.size());
    into += ':';
    into += spelled;
    into += '=';
    into += digest;
    into += '\n';
  };
  std::set<std::string> seen;
  uint64_t budget = kImportLockReadBudget;
  for (const auto& input : manifest->inputs) {
    if (input.root >= roots.size()) {
      continue;  // the clang builtins root (last) or a root this table no
                 // longer names
    }
    const auto file = roots[input.root] / input.path;
    const auto relative = file.lexically_relative(package.root);
    if (relative.empty() || *relative.begin() == "..") {
      continue;
    }
    const auto spelled = relative.generic_string();
    if (!seen.insert(spelled).second) {
      continue;  // listed twice (bind-c never does): read and counted once
    }
    append(recorded, spelled, input.digest);
    if (source == LockRowSource::kGenerated) {
      continue;  // bind-c read these bytes just now: nothing to re-read
    }
    const auto bytes =
        crux::ReadBounded(file, static_cast<size_t>(std::min<uint64_t>(
                                    crux::bind_c::header_max_bytes, budget)));
    if (bytes.status == crux::BoundedRead::kOk) {
      budget -= bytes.text.size();
    } else if (bytes.status == crux::BoundedRead::kTooLarge &&
               budget < crux::bind_c::header_max_bytes) {
      throw cp::Error(
          "PKG0001",
          "[c-import." + name + "] the headers its manifest lists exceed " +
              std::to_string(kImportLockReadBudget >> 20) + " MiB in all");
    }
    append(live, spelled,
           bytes.status == crux::BoundedRead::kOk
               ? crux::bind_c::text_digest(bytes.text)
               : std::string("unreadable"));
  }
  const auto bytes =
      crux::ReadBounded(output, crux::bind_c::manifest_max_bytes);
  if (bytes.status != crux::BoundedRead::kOk) {
    throw cp::Error(
        "PKG0001", "[c-import." + name + "] output is unreadable or too large");
  }
  cp::CImportLock row{
      name,
      target.name,
      crux::HashHex(source == LockRowSource::kCached ? live : recorded),
      crux::bind_c::text_digest(bytes.text),
      manifest->generator,
      ""};
  row.vendored = vendored;
  if (vendored && live != recorded) {
    row.stale = "headers";
  } else if (vendored && manifest->options.empty()) {
    row.options_unchecked =
        true;  // vendored before CI.1: a plain build says so
  } else if (source != LockRowSource::kGenerated &&
             !manifest->options.empty()) {
    // CI.1 (D-CI1-2): a `define`, header or include edit in the toml changes
    // what bind-c would bind (a define can change a struct's layout) without
    // touching a header byte. A cache manifest from before CI.1 has no options
    // digest; the next build regenerates.
    const auto current = crux::bind_c::options_digest(
        CImportArguments(package, import, target, output), why);
    if (!current) {
      throw cp::Error("PKG0001",
                      "[c-import." + name + "] bind-c options: " + why);
    }
    if (*current != manifest->options) {
      row.stale = "options";
    }
  }
  return row;
}
}  // namespace

int RunProjectBinding(std::span<std::string> arguments) {
  std::vector<char*> argv;
  argv.reserve(arguments.size());
  for (auto& argument : arguments) {
    argv.push_back(argument.data());
  }
  auto* const saved = std::cout.rdbuf(std::cerr.rdbuf());
  int code = 1;
  try {
    code = crux::bind_c::run_bind_c(static_cast<int>(argv.size()), argv.data());
  } catch (...) {
    std::cout.rdbuf(saved);
    throw;
  }
  std::cout.rdbuf(saved);
  return code;
}

// R6a.9e (D-C236): runs `agni bind-c` in process for each `[c-import.*]` of the
// entry package into the project build cache (`.agni/c-import/..`, links
// refused, cp::c_import_output). The paths come validated from cp::package_at
// (inside the package root or under an env root, D793); bind-c re-checks every
// file the header opens against the roots (D985). Its stdout notes go to
// stderr, so a JSON report stays clean; a refusal stops the build naming the
// table. A vendored module root (D792) is never generated (no libclang) unless
// `vendor` re-vendors. Each output's lock row is recorded / checked (`locked`,
// D791) once all are generated.
void ManifestBindings::Generate(bool locked, bool vendor,
                                std::span<const project::CImport> extra) const {
  std::vector<cp::CImportLock> rows;
  std::vector<std::pair<const cp::CImport*, bool>> work;
  for (const auto& [name, import] : package.c_imports) {
    (void)name;
    work.emplace_back(&import, true);
  }
  for (const auto& import : extra) {
    work.emplace_back(&import, false);
  }
  for (const auto& [import_ptr, declared] : work) {
    const auto& import = *import_ptr;
    const auto& name = import.name;
    if (declared && !vendor && cp::CImportIsVendored(package.root, import)) {
      const auto vendored = cp::CImportVendored(package.root, import);
      if (!fs::is_regular_file(vendored)) {
        throw cp::Error("PKG0002",
                        "[c-import." + name + "] is not vendored; run " +
                            std::string(crux::tool_name) + " bind-c --vendor");
      }
      rows.push_back(CImportLockRow(package, name, import, target, vendored,
                                    LockRowSource::kVendored));
      if (rows.back().options_unchecked && !locked) {
        std::cerr << "warning: [c-import." << name
                  << "] was vendored before the options check; its [c-import] "
                     "options "
                     "are not checked (re-run "
                  << crux::tool_name << " bind-c --vendor)\n";
      }
      if (const auto& stale = rows.back().stale; !stale.empty() && !locked) {
        // D-CI1-1: no libclang on this path (D792), so nothing is regenerated;
        // the build keeps the vendored output and the lock its vendored digest,
        // and says so.
        std::cerr << "warning: [c-import." << name
                  << (stale == "options" ? "] its [c-import] options changed"
                                         : "] a header changed")
                  << " since it was vendored; the build uses vendor/c-import "
                     "as it is (run "
                  << crux::tool_name << " bind-c --vendor)\n";
      }
      continue;
    }
    const auto output = cp::CImportOutput(package.root, import);
    // Every directory down to the output, the output and its manifest: none may
    // be a link (a planted link would redirect bind-c's writes outside the
    // cache).
    for (const auto& written : {output, crux::bind_c::manifest_path(output)}) {
      crux::RequireNoLinks(package.root,
                           written.lexically_relative(package.root),
                           "c-import cache path");
    }
    fs::create_directories(output.parent_path());
    auto arguments = CImportArguments(package, import, target, output);
    crux::InternalRaceHook("AGNI_INTERNAL_C_IMPORT_RACE");
    const int code = RunProjectBinding(arguments);
    if (code != 0) {
      throw cp::Error("PKG0001",
                      "[c-import." + name + "] bind-c failed (see above)");
    }
    if (declared) {
      rows.push_back(CImportLockRow(package, name, import, target, output,
                                    LockRowSource::kGenerated));
    }
    if (declared && vendor) {
      // D792: the output and its manifest (lock row inputs) are committed under
      // vendor/c-import; no link anywhere from the package root down to them.
      const auto vendored = cp::CImportVendored(package.root, import);
      for (const auto& written :
           {vendored, crux::bind_c::manifest_path(vendored)}) {
        crux::RequireNoLinks(package.root,
                             written.lexically_relative(package.root),
                             "c-import vendor path");
      }
      fs::create_directories(vendored.parent_path());
      fs::copy_file(output, vendored, fs::copy_options::overwrite_existing);
      fs::copy_file(crux::bind_c::manifest_path(output),
                    crux::bind_c::manifest_path(vendored),
                    fs::copy_options::overwrite_existing);
      std::cerr << "bind-c: vendored [c-import." << name << "] into "
                << vendored.lexically_relative(package.root).generic_string()
                << "\n";
    }
  }
  cp::RecordCImportLock(package.root, package, target.name, rows, locked,
                        extra_known_names);
}
// CI.1: `check --locked` (and the other commands that never run bind-c) still
// holds each declared table to its agni.lock row: the row is built from what
// they read (vendor/c-import, or the build cache, as attach_c_imports picks)
// plus the headers on disk now. A table not generated yet is left to
// attach_c_imports (PKG0002 "run build").
void ManifestBindings::CheckLock() const {
  if (package.c_imports.empty()) {
    return;
  }
  std::vector<cp::CImportLock> rows;
  for (const auto& [name, import] : package.c_imports) {
    const bool vendored = cp::CImportIsVendored(package.root, import);
    const auto output = vendored ? cp::CImportVendored(package.root, import)
                                 : cp::CImportOutput(package.root, import);
    std::error_code error;
    if (!fs::is_regular_file(output, error)) {
      continue;
    }
    rows.push_back(CImportLockRow(
        package, name, import, target, output,
        vendored ? LockRowSource::kVendored : LockRowSource::kCached));
  }
  cp::RecordCImportLock(package.root, package, target.name, rows, true,
                        extra_known_names);
}

}  // namespace crux::cli
