#include "driver/NativeCommand.hpp"

#include <algorithm>
#include <cstddef>
#include <expected>
#include <filesystem>
#include <iostream>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "ffi/CHeader.hpp"
#include "daemon.hpp"
#include "diagnostics/Diagnostic.hpp"
#include "diagnostics/Recovery.hpp"
#include "driver/FilePlan.hpp"
#include "driver/FileRequest.hpp"
#include "driver/LinkRuntime.hpp"
#include "driver/LinkStaging.hpp"
#include "driver/SharedDependencies.hpp"
#include "link/DevDeps.hpp"
#include "link/LinkOptions.hpp"
#include "link/LinkPlan.hpp"
#include "link/ThinLto.hpp"
#include "lowering/api/Options.hpp"
#include "model/Function.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/Unit.hpp"
#include "natvis.hpp"
#include "noop.hpp"
#include "platform/Environment.hpp"
#include "platform/Files.hpp"
#include "platform/ProcessTuning.hpp"
#include "platform/Subprocess.hpp"
#include "progress.hpp"
#include "runtime_embed.hpp"
#include "source/SourceFile.hpp"
#include "support/ToolName.hpp"
#include "target.hpp"

namespace Agni {
namespace fs = std::filesystem;

std::expected<void, std::string> NativeCommandPlan::AddCommonOptions(
    std::vector<std::string>& link_extra) const {
  if (file_request.debug_level != LoweringOptions::Debug::None &&
      std::string_view(file_plan.selected->os) == "windows") {
    // The executable records the published PDB name, not the staged one.
    auto pdb_name = file_request.output.filename();
    if (is_reloadable) {
      pdb_name = fs::path(file_request.output.stem().string() + "-" +
                          reload_nonce + ".pdb");
    } else {
      pdb_name.replace_extension(".pdb");
    }
    // H1.3b (D500): the Agni natvis views (fixed + this program's payload
    // enums) go into the PDB; they change the PDB only, never the objects or
    // the exe code.
    const auto natvis = staging.path / "crux.natvis";
    if (auto wr = TryWriteWholeFile(natvis, natvis_for(program, embedded_natvis()));
        !wr) {
      return std::unexpected(wr.error());
    }
    link_extra = {"/DEBUG:GHASH", "/PDB:" + staged_pdb.path.string(),
                  "/PDBALTPATH:" + pdb_name.string(),
                  "/NATVIS:" + natvis.string(),
                  // H1.6b (D523): keep the remapped relative source paths (as
                  // the panic line prints them); lld would make them absolute
                  // against the link's cwd, naming a file that does not exist.
                  "/PDBSOURCEPATH:."};
  }
  // Test-only (link-size ctest, D-C39): AGNI_INTERNAL_LINK_MAP=<file> asks the
  // linker for its map (which input sections survived GC); the output bytes do
  // not change.
  if (const auto map_env = TryEnvironmentValue("AGNI_INTERNAL_LINK_MAP");
      map_env && *map_env && !(*map_env)->empty()) {
    const auto& map_file = *map_env;
    link_extra.push_back(std::string_view(file_plan.selected->os) == "windows"
                             ? "/MAP:" + *map_file
                             : "-Map=" + *map_file);
  }
  if (!file_request.sanitize.empty()) {
    // H1.5 (D82): the runtime libs the driver's -fsanitize=<set> line would
    // add.
    const auto extra = SanitizerLinkArguments(file_request.sanitize);
    if (!extra) {
      return std::unexpected(extra.error());
    }
    link_extra.insert(link_extra.end(), extra->begin(), extra->end());
  }
  // R6a.8 (D988): validated bare names -> `name.lib` / `-lname`, resolved by
  // the linker's own SDK / toolchain search paths only.
  for (const auto& named : file_request.link_libraries) {
    link_extra.push_back(link_library_argument(*file_plan.selected, named));
  }
  if (file_request.link_cpp) {
    if (std::string_view(file_plan.selected->os) == "windows") {
      link_extra.emplace_back("libcpmt.lib");
    } else if (std::string_view(file_plan.selected->os) == "macos") {
      link_extra.emplace_back("-lc++");
    } else {
      link_extra.emplace_back("-lstdc++");
    }
  }
  link_extra.insert(link_extra.end(), runtime.system_link_args.begin(),
                    runtime.system_link_args.end());
  return {};
}
void NativeCommandPlan::AddSharedDependencies(
    const SharedDependencies& shared,
    std::vector<std::string>& link_extra) const {
  if (shared.result) {
    if (windows_os) {
      const auto crt_args = WindowsDevDepsDynamicCrtArgs();
      link_extra.insert(link_extra.end(), crt_args.begin(), crt_args.end());
      if (shared.result->m_IncludesRuntime) {
        // Moving runtime objects into dev-deps-*.dll removes their embedded
        // `#pragma comment(lib, ...)` directives
        // (`runtime/{panic,crash,os_random}.c`) from the EXE link; kicked-out
        // stdlib CGUs (e.g. `std.sys.windows`) still rely on these SDK import
        // libs (zero overhead when unreferenced).
        auto ascii_lower = [](std::string_view s) {
          std::string out(s);
          for (char& ch : out) {
            if (ch >= 'A' && ch <= 'Z') {
              ch = static_cast<char>(ch - 'A' + 'a');
            }
          }
          return out;
        };
        for (const char* rt_sdk_lib :
             {"synchronization.lib", "advapi32.lib", "bcrypt.lib"}) {
          if (std::none_of(link_extra.begin(), link_extra.end(),
                           [&](const std::string& a) {
                             return ascii_lower(a).find(rt_sdk_lib) !=
                                    std::string::npos;
                           })) {
            link_extra.emplace_back(rt_sdk_lib);
          }
        }
      }
    } else {
      link_extra.emplace_back("-rpath=$ORIGIN");
    }
  }
}
bool NativeCommandPlan::AddExports(Source& source,
                                   std::vector<std::string>& link_extra) const {
  const auto fail = [&](std::string code, std::string message) -> bool {
    RecordFailure(source, Diagnostic{std::move(code), std::move(message),
                                     {0, 0}, source.Locate({0, 0})});
    return false;
  };
  // RF2.a1 (history.md#library-output): a shared library links the captured
  // -shared line
  // (+ a Windows import library, a Linux soname and an export list of exactly
  // the `export C fn`s); a static one archives the same inputs (objects,
  // runtime, helpers).
  if (file_request.library_kind == "shared" && !SharedLinkAvailable()) {
    return fail("E9002",
                "shared libraries are unavailable: the compiler captured "
                "no -shared link line; reconfigure the compiler");
  }
  if (file_request.library_kind == "static" && !ArchiveAvailable()) {
    return fail("E9002",
                "static libraries are unavailable: no archiver (llvm-ar) "
                "was found when the compiler was configured");
  }
  if (file_request.library_kind == "shared" ||
      file_request.library_kind == "reloadable") {
    if (windows_os) {
      // The DLL links under its staged name; a name-only module definition
      // makes the export table and import library name the published file
      // (exports still come from dllexport, D-C380).
      const auto definition = staging.path / "library.def";
      std::string def_text =
          "LIBRARY \"" + file_request.output.filename().string() + "\"\n";
      if (is_reloadable) {
        def_text += "EXPORTS\n  crux_rt_bind_host\n";
      }
      if (auto wr = TryWriteWholeFile(definition, def_text); !wr) {
        return fail("E9000", wr.error());
      }
      link_extra.push_back("/DEF:" + definition.string());
      link_extra.push_back("/IMPLIB:" + staged_implib.path.string());
    } else {
      std::string script = "{\n  global:\n";
      for (const auto& unit : program.m_Units) {
        for (const auto& f : unit->m_Module.m_Functions) {
          if (LibraryExport(program, *unit, f)) {
            script += "    " + f.m_LinkName + ";\n";
          }
        }
      }
      if (!library_header.m_AbiSymbol.empty()) {
        script += "    " + library_header.m_AbiSymbol + ";\n";
      }
      if (is_reloadable) {
        script += "    crux_rt_bind_host;\n";
        link_extra.push_back("--undefined=crux_rt_bind_host");
      }
      script += "  local: *;\n};\n";
      const auto exports = staging.path / "exports.map";
      if (auto wr = TryWriteWholeFile(exports, script); !wr) {
        return fail("E9000", wr.error());
      }
      link_extra.push_back("-soname=" +
                           file_request.output.filename().string());
      link_extra.push_back("--version-script=" + exports.string());
    }
  }
  return true;
}
std::expected<size_t, std::string> NativeCommandPlan::AddTuning(
    size_t link_threads, std::vector<std::string>& link_extra) const {
  size_t linker_cpu_budget = 0;
  if (file_request.library_kind != "static") {
    auto final_link_threads = link_threads;
#ifdef _WIN32
    // lld-link records all expanded options in the PDB. A variable /threads or
    // /opt:lldltojobs changes its GUID and the executable even with /Brepro.
    // LLVM honors the linker's affinity on single-group hosts. Otherwise only
    // a constant 1 fits every -j budget, including -j 1.
    if (windows_os &&
        file_request.debug_level != LoweringOptions::Debug::None) {
      if (SingleProcessorGroup()) {
        linker_cpu_budget = link_threads;
        final_link_threads = 0;
      } else {
        final_link_threads = 1;
      }
    }
#endif
    const auto tuned = ReleaseLinkArguments(file_request.opt_level);
    link_extra.insert(link_extra.end(), tuned.begin(), tuned.end());
    const auto gc_args = DeadStripLinkArguments(
        file_plan.selected->os,
        file_request.debug_level != LoweringOptions::Debug::None);
    link_extra.insert(link_extra.end(), gc_args.begin(), gc_args.end());
    const auto thread_args =
        LinkerThreadArguments(file_plan.selected->os, final_link_threads);
    link_extra.insert(link_extra.end(), thread_args.begin(), thread_args.end());
    if (file_plan.thin_lto) {
      const auto thinlto_cache = cache / "thinlto-cache";
      std::error_code dir_ec;
      fs::create_directories(thinlto_cache, dir_ec);
      if (dir_ec) {
        return std::unexpected("cannot create ThinLTO cache directory " +
                               thinlto_cache.string() + ": " +
                               dir_ec.message());
      }
      const auto lto_args =
          ThinLtoLinkArguments(file_plan.selected->os, thinlto_cache,
                               file_request.opt_level, final_link_threads);
      link_extra.insert(link_extra.end(), lto_args.begin(), lto_args.end());
    }
  }

  return linker_cpu_budget;
}
std::expected<NativeCommand, std::string> NativeCommandPlan::Prepare(
    Source& source, const SharedDependencies& shared,
    const std::vector<std::string>& link_inputs, size_t link_threads) const {
  std::vector<std::string> link_extra;
  if (auto common = AddCommonOptions(link_extra); !common) {
    return std::unexpected(common.error());
  }
  AddSharedDependencies(shared, link_extra);
  if (!AddExports(source, link_extra)) {
    return std::unexpected(std::string{});
  }
  auto linker_cpu_budget = AddTuning(link_threads, link_extra);
  if (!linker_cpu_budget) {
    return std::unexpected(linker_cpu_budget.error());
  }
  // Over ~300 objects the line can pass Windows' 32767-character limit:
  // LinkCommand
  // then moves it to a response file in staging (link-checked, under the output
  // lock). H1.1: a debug build on Windows links its CodeView into
  // `<output>.pdb` (ELF keeps DWARF in the executable). H1.3 makes the PDB a
  // recorded product (D76).
  auto link_cmd =
      file_request.library_kind == "static"
          ? ArchiveCommand(link_inputs, staged_output.path,
                           staging.path / "link.rsp")
      : (file_request.library_kind == "shared" ||
         file_request.library_kind == "reloadable")
          ? SharedLinkCommand(link_inputs, staged_output.path,
                              staging.path / "link.rsp", link_extra)
          : LinkCommand(link_inputs, staged_output.path,
                        staging.path / "link.rsp", link_extra);
  if (!link_cmd) {
    return std::unexpected(link_cmd.error());
  }
  auto link_args = std::move(*link_cmd);
  // Test-only (vendor-cruxc-link ctest): AGNI_INTERNAL_LINK_LINE=<file> records
  // the link arguments, one per line.
  if (const auto line_env = TryEnvironmentValue("AGNI_INTERNAL_LINK_LINE");
      line_env && *line_env) {
    const auto& line_file = *line_env;
    std::string line;
    for (const auto& argument : link_args) {
      line += argument + "\n";
    }
    if (auto wr = TryWriteWholeFile(*line_file, line); !wr) {
      return std::unexpected(wr.error());
    }
  }
  if (file_request.verbose && !file_request.json) {
    const progress::Hold quiet;
    std::cerr << '[' << k_ToolName << "] link:";
    for (const auto& argument : link_args) {
      std::cerr << ' ' << argument;
    }
    std::cerr << '\n';
  }

  return NativeCommand{std::move(link_args), *linker_cpu_budget};
}
bool NativeCommand::Execute(Source& source, Timings& timings) const {
  int status = 0;
  bool launch_failed = false;
  {
    // The linker writes to this stderr: no progress line over its messages.
    std::optional<progress::Hold> quiet;
    if (progress::draws_on_stderr()) {
      quiet.emplace();
    }
    status = timings.measure("link", [&] {
      if (daemon_is_server_process() || cpu_budget != 0) {
        auto cap = TryCaptureLinker(arguments, cpu_budget);
        if (!cap) {
          RecordFailure(source,
                        Diagnostic{"E9000", cap.error(), {0, 0},
                                   source.Locate({0, 0})});
          launch_failed = true;
          return 1;
        }
        auto& res = *cap;
        if (!res.m_Out.empty()) {
          std::cout << res.m_Out;
        }
        if (!res.m_Err.empty()) {
          std::cerr << res.m_Err;
        }
        return res.m_ExitCode;
      }
      const auto run_res = TryRunProcess(arguments, 0, true);
      if (!run_res) {
        RecordFailure(source,
                      Diagnostic{"E9000", run_res.error(), {0, 0},
                                 source.Locate({0, 0})});
        launch_failed = true;
        return 1;
      }
      return *run_res;
    });
  }
  if (launch_failed) {
    return false;
  }
  progress::advance();
  if (status) {
    RecordFailure(
        source,
        Diagnostic{
            "E9002",
            "native link failed; the link line (linker, libraries, C runtime "
            "and SDK paths) was captured when the compiler was configured: "
            "after a C SDK or toolchain update, reconfigure and rebuild the "
            "compiler",
            {0, 0}, source.Locate({0, 0})});
    return false;
  }
  return true;
}
}  // namespace Agni
