#include "driver/output_plan.h"

#include <filesystem>
#include <string>
#include <system_error>
#include <string_view>
#include <utility>

#include "config.hpp"
#include "diagnostics/Diagnostic.hpp"
#include "diagnostics/Recovery.hpp"
#include "driver/build_identity.h"
#include "driver/file_plan.h"
#include "driver/file_request.h"
#include "driver/file_session.h"
#include "driver/output_guard.h"
#include "model/Function.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "platform/Files.hpp"
#include "source/SourceFile.hpp"
#include "target.hpp"

namespace Agni {
namespace fs = std::filesystem;
// H1.5 slice 5d (D83, D516): the `--fuzz-target=<fn>` function: `fn <fn>(data:
// Slice<u8>)` in the root module, returning nothing; nullptr when there is
// none. Slice 5e (D518): `<module>::<fn>` (what `agni fuzz` passes) names the
// same function when <module> is the root module's name (`a.b` spelled `a::b`);
// another module is refused.
const Function* FuzzTargetFunction(const Program& program,
                                   std::string_view name) {
  // In a package build the root's name carries the package id
  // (`<id>.<declared>`, modules/open_unit.cc): the declared name is what the
  // user writes.
  const auto& unit = *program.units[0];
  const auto& root = unit.module;
  if (const auto split = name.rfind("::"); split != std::string_view::npos) {
    std::string_view declared = root.name;
    const std::string prefix = unit.package_id + '.';
    if (!unit.package_id.empty() && declared.starts_with(prefix)) {
      declared.remove_prefix(prefix.size());
    }
    std::string spelled;
    for (char c : declared) {
      spelled += c == '.' ? std::string("::") : std::string(1, c);
    }
    if (name.substr(0, split) != spelled) {
      return nullptr;
    }
    name = name.substr(split + 2);
  }
  for (const auto& f : root.functions) {
    // A generic fn has no body of its own to call until c4 lowers instances
    // (D115).
    if (f.name != name || !f.generics.empty()) {
      continue;
    }
    const bool takes_bytes =
        f.parameters.size() == 1 && f.parameters[0].type.slice() &&
        f.parameters[0].type.form == Type::SharedReference &&
        f.parameters[0].type.element->element &&
        f.parameters[0].type.element->element->form == Type::Named &&
        f.parameters[0].type.element->element->name == "u8";
    return takes_bytes && f.result.form == Type::Named &&
                   f.result.name == "void"
               ? &f
               : nullptr;
  }
  return nullptr;
}
// Takes an LLVM-allocated message (LLVMDisposeMessage).

bool PrepareBuildOutput(FileSession& session, const FilePlan& file_plan,
                        const BuildIdentity& build_identity,
                        const Program& program, OutputGuard& output_guard) {
  auto& file_request = session.file_request;
  auto& source = session.source;
  const auto fail = [&](std::string code, std::string message) -> bool {
    RecordFailure(source, Diagnostic{std::move(code), std::move(message),
                                     {0, 0}, source.Locate({0, 0})});
    return false;
  };
  const auto state_root = fs::path(".agni");
  if (file_request.emit_obj && file_request.output.empty()) {
    // D919: a directory of objects, one per CGU, beside the default
    // executables.
    file_request.output =
        state_root / "build" /
        (program.units[0]->module.name + "-" + file_request.target + "-obj");
    if (auto ok = TryRequireNoLinks({}, file_request.output.parent_path(),
                                    "build output directory");
        !ok) {
      return fail("E9000", ok.error());
    }
  }
  if (file_request.output.empty() && file_plan.library) {
    // RF2.a1: `<name>.dll` / `<name>.lib` on Windows, `lib<name>.so` /
    // `lib<name>.a`.
    const bool windows = std::string_view(file_plan.selected->os) == "windows";
    const bool shared = file_request.library_kind == "shared" ||
                        file_request.library_kind == "reloadable";
    file_request.output =
        state_root / "build" /
        ((windows ? "" : "lib") + program.units[0]->module.name +
         (windows ? (shared ? ".dll" : ".lib") : (shared ? ".so" : ".a")));
    if (auto ok = TryRequireNoLinks({}, file_request.output.parent_path(),
                                    "build output directory");
        !ok) {
      return fail("E9000", ok.error());
    }
  }
  if (file_request.output.empty()) {
    file_request.output = state_root / "build" /
                          (program.units[0]->module.name +
#ifdef _WIN32
                           ".exe"
#else
                           ""
#endif
                          );
    // The working directory may be an untrusted checkout: a planted `.agni`
    // link must not redirect the output, its lock or staged link products
    // elsewhere.
    if (auto ok = TryRequireNoLinks({}, file_request.output.parent_path(),
                                    "build output directory");
        !ok) {
      return fail("E9000", ok.error());
    }
  }
  std::error_code out_ec;
  const auto abs_out = fs::absolute(file_request.output, out_ec);
  file_request.output =
      (out_ec ? file_request.output : abs_out).lexically_normal();
  if (output_guard.Protects(file_request.output)) {
    return fail("E0005", "output must not overwrite an input source");
  }
  if (!file_request.timings_path.empty() &&
      SamePath(file_request.output, file_request.timings_path)) {
    return fail("E0005", "executable and timings destinations must differ");
  }
  if (!file_request.emit_deps_path.empty() &&
      SamePath(file_request.output, file_request.emit_deps_path)) {
    return fail("E0005", "executable and depfile destinations must differ");
  }
  if (!file_request.output.parent_path().empty()) {
    std::error_code dir_ec;
    fs::create_directories(file_request.output.parent_path(), dir_ec);
    if (dir_ec) {
      return fail("E9000",
                  "cannot create output directory " +
                      file_request.output.parent_path().string() + ": " +
                      dir_ec.message());
    }
  }
  // Reported here, after the frontend and the output checks, as before the fast
  // path existed: the probes above only set the flags (a missing one also
  // disables the fast path, whose key would not match anyway).
  if (build_identity.llvm_missing) {
    return fail("E9000",
                "configured LLVM library is missing; reconfigure Agni with "
                "LLVM " CRUX_LLVM_VERSION
                " or set AGNI_LLVM_LIBRARY to an absolute path");
  }
  if (build_identity.linker_missing && !file_request.emit_obj) {
    return fail("E9000",
                "configured linker is missing; reconfigure the compiler or set "
                "AGNI_LLD and AGNI_CLANG to absolute paths");
  }
  if (file_plan.fuzzer &&
      !FuzzTargetFunction(program, file_request.fuzz_target)) {
    // D83: the shim passes libFuzzer's bytes as one shared view and ignores no
    // result.
    return fail("E0005",
                "--fuzz-target names no `fn " + file_request.fuzz_target +
                    "(data: Slice<u8>)` in the root module");
  }
  return true;
}
}  // namespace Agni
