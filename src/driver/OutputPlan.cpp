#include "driver/OutputPlan.hpp"

#include <filesystem>
#include <string>
#include <system_error>
#include <string_view>
#include <utility>

#include "config.hpp"
#include "diagnostics/Diagnostic.hpp"
#include "diagnostics/Recovery.hpp"
#include "driver/BuildIdentity.hpp"
#include "driver/FilePlan.hpp"
#include "driver/FileRequest.hpp"
#include "driver/FileSession.hpp"
#include "driver/OutputGuard.hpp"
#include "link/CrossLinkPlan.hpp"
#include "link/VendorNotices.hpp"
#include "model/Function.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "NativeTools.hpp"
#include "platform/Files.hpp"
#include "source/SourceFile.hpp"
#include "Target.hpp"

namespace Agni
{
namespace Fs = std::filesystem;
// H1.5 slice 5d (D83, D516): the `--fuzz-target=<fn>` function: `fn <fn>(data:
// Slice<u8>)` in the root module, returning nothing; nullptr when there is
// none. Slice 5e (D518): `<module>::<fn>` (what `agni fuzz` passes) names the
// same function when <module> is the root module's name (`a.b` spelled `a::b`);
// another module is refused.
auto FuzzTargetFunction(const Program& program, std::string_view name) -> const Function*
{
    // In a package build the root's name carries the package id
    // (`<id>.<declared>`, modules/open_unit.cc): the declared name is what the
    // user writes.
    const auto& unit = *program.m_Units[0];
    const auto& root = unit.m_Module;
    if (const auto k_Split = name.rfind("::"); k_Split != std::string_view::npos)
    {
        std::string_view declared = root.m_Name;
        const std::string k_Prefix = unit.m_PackageId + '.';
        if (!unit.m_PackageId.empty() && declared.starts_with(k_Prefix))
        {
            declared.remove_prefix(k_Prefix.size());
        }
        std::string spelled;
        for (const char k_C : declared)
        {
            spelled += k_C == '.' ? std::string("::") : std::string(1, k_C);
        }
        if (name.substr(0, k_Split) != spelled)
        {
            return nullptr;
        }
        name = name.substr(k_Split + 2);
    }
    for (const auto& f : root.m_Functions)
    {
        // A generic fn has no body of its own to call until c4 lowers instances
        // (D115).
        if (f.m_Name != name || !f.m_Generics.empty())
        {
            continue;
        }
        const bool k_TakesBytes = f.m_Parameters.size() == 1 && f.m_Parameters[0].m_Type.Slice() &&
                                  f.m_Parameters[0].m_Type.m_Form == Type::Form::SharedReference &&
                                  f.m_Parameters[0].m_Type.m_Element->m_Element &&
                                  f.m_Parameters[0].m_Type.m_Element->m_Element->m_Form == Type::Form::Named &&
                                  f.m_Parameters[0].m_Type.m_Element->m_Element->m_Name == "u8";
        return k_TakesBytes && f.m_Result.m_Form == Type::Form::Named && f.m_Result.m_Name == "void" ? &f : nullptr;
    }
    return nullptr;
}
// Takes an LLVM-allocated message (LLVMDisposeMessage).

auto PrepareBuildOutput(FileSession& session, const FilePlan& filePlan, const BuildIdentity& buildIdentity,
                        const Program& program, OutputGuard& outputGuard) -> bool
{
    auto& fileRequest = session.m_FileRequest;
    auto& source = session.m_Source;
    const auto k_Fail = [&](std::string code, std::string message) -> bool
    {
        RecordFailure(source, Diagnostic{std::move(code), std::move(message), {0, 0}, source.Locate({0, 0})});
        return false;
    };
    const auto k_StateRoot = Fs::path(".agni");
    const std::string_view k_TargetName = filePlan.m_Selected->m_Name;
    const std::string_view k_TargetOs = filePlan.m_Selected->m_Os;
    const bool k_IsForeign = k_TargetName != ResolveDefaultTarget(NativeTools::BundledDefaultProfile()).m_Name;
    const std::string k_ActiveProfile = !filePlan.m_Build.m_Profiles.empty()
                                            ? filePlan.m_Build.m_Profiles.front()
                                            : (fileRequest.m_Release ? std::string("release") : std::string("dev"));
    if (fileRequest.m_Output.empty())
    {
        OutputNamingRequest naming;
        naming.m_StateRoot = k_StateRoot;
        naming.m_ModuleName = program.m_Units[0]->m_Module.m_Name;
        naming.m_TargetName = fileRequest.m_Target;
        naming.m_TargetOs = std::string(k_TargetOs);
        naming.m_Profile = k_ActiveProfile;
        naming.m_IsForeignTarget = k_IsForeign;
        naming.m_EmitObj = fileRequest.m_EmitObj;
        naming.m_LibraryKind = filePlan.m_Library ? fileRequest.m_LibraryKind : std::string{};
        fileRequest.m_Output = ResolveDefaultOutputPath(naming);
        // The working directory may be an untrusted checkout: a planted `.agni`
        // link (or a link at the default `--emit-obj` directory itself) must not
        // redirect the output, its lock or staged link products elsewhere.
        const Fs::path k_CheckedDir = fileRequest.m_EmitObj ? fileRequest.m_Output : fileRequest.m_Output.parent_path();
        if (auto ok = TryRequireNoLinks({}, k_CheckedDir, "build output directory"); !ok)
        {
            return k_Fail("E9000", ok.error());
        }
    }
    std::error_code outEc;
    const auto k_AbsOut = Fs::absolute(fileRequest.m_Output, outEc);
    fileRequest.m_Output = (outEc ? fileRequest.m_Output : k_AbsOut).lexically_normal();
    if (outputGuard.Protects(fileRequest.m_Output))
    {
        return k_Fail("E0005", "output must not overwrite an input source");
    }
    if (!fileRequest.m_TimingsPath.empty() && SamePath(fileRequest.m_Output, fileRequest.m_TimingsPath))
    {
        return k_Fail("E0005", "executable and timings destinations must differ");
    }
    if (!fileRequest.m_EmitDepsPath.empty() && SamePath(fileRequest.m_Output, fileRequest.m_EmitDepsPath))
    {
        return k_Fail("E0005", "executable and depfile destinations must differ");
    }
    if (!fileRequest.m_HeaderPath.empty() && SamePath(fileRequest.m_Output, fileRequest.m_HeaderPath))
    {
        return k_Fail("E0005", "output and emitted header destinations must differ");
    }
    // Check sidecar collisions (header, debug symbols, import library, notices) against
    // protected sources and requested report destinations.
    const bool k_TargetWindows = k_TargetOs == "windows";
    const bool k_TargetWindowsMsvc = k_TargetWindows && std::string_view(filePlan.m_Selected->m_Abi) == "msvc";
    const bool k_HasPdbSidecar = k_TargetWindowsMsvc && !fileRequest.m_EmitObj &&
                                 fileRequest.m_DebugLevel != LoweringOptions::Debug::None &&
                                 fileRequest.m_LibraryKind != "static";
    const bool k_HasImplibSidecar =
        k_TargetWindows && (fileRequest.m_LibraryKind == "shared" || fileRequest.m_LibraryKind == "reloadable");
    const auto k_CheckSidecar = [&](const Fs::path& sidecar, std::string_view label) -> bool
    {
        if (sidecar.empty())
        {
            return true;
        }
        if (outputGuard.Protects(sidecar))
        {
            return k_Fail("E0005", std::string(label) + " sidecar must not overwrite an input source");
        }
        if (!fileRequest.m_TimingsPath.empty() && SamePath(sidecar, fileRequest.m_TimingsPath))
        {
            return k_Fail("E0005", std::string(label) + " sidecar and timings destinations must differ");
        }
        if (!fileRequest.m_EmitDepsPath.empty() && SamePath(sidecar, fileRequest.m_EmitDepsPath))
        {
            return k_Fail("E0005", std::string(label) + " sidecar and depfile destinations must differ");
        }
        if (!fileRequest.m_HeaderPath.empty() && SamePath(sidecar, fileRequest.m_HeaderPath))
        {
            return k_Fail("E0005", std::string(label) + " sidecar and emitted header destinations must differ");
        }
        return true;
    };
    if (k_HasPdbSidecar)
    {
        Fs::path pdbPath = fileRequest.m_Output;
        pdbPath.replace_extension(".pdb");
        if (!k_CheckSidecar(pdbPath, "debug symbol"))
        {
            return false;
        }
    }
    if (k_HasImplibSidecar)
    {
        Fs::path implibPath = fileRequest.m_Output;
        implibPath.replace_extension(".lib");
        if (!k_CheckSidecar(implibPath, "import library"))
        {
            return false;
        }
    }
    if (!fileRequest.m_EmitObj && !k_CheckSidecar(ThirdPartyNoticesPath(fileRequest.m_Output), "notices"))
    {
        return false;
    }
    if (!fileRequest.m_Output.parent_path().empty())
    {
        std::error_code dirEc;
        Fs::create_directories(fileRequest.m_Output.parent_path(), dirEc);
        if (dirEc)
        {
            return k_Fail("E9000", "cannot create output directory " + fileRequest.m_Output.parent_path().string() +
                                       ": " + dirEc.message());
        }
    }
    // Reported here, after the frontend and the output checks, as before the fast
    // path existed: the probes above only set the flags (a missing one also
    // disables the fast path, whose key would not match anyway).
    if (buildIdentity.m_LlvmMissing)
    {
        return k_Fail("E9000", "configured LLVM library is missing; reconfigure Agni with "
                               "LLVM " AGNI_LLVM_VERSION " or set AGNI_LLVM_LIBRARY to an absolute path");
    }
    if (buildIdentity.m_LinkerMissing && !fileRequest.m_EmitObj)
    {
        if (NativeTools::IsExplicitEnvSet("AGNI_CLANG") && NativeTools::Clang().empty())
        {
            return k_Fail("E9000", "configured AGNI_CLANG override is invalid or missing; set AGNI_CLANG to an "
                                   "absolute path to an existing clang executable");
        }
        if (NativeTools::IsExplicitEnvSet("AGNI_LLD") && NativeTools::Linker().empty())
        {
            return k_Fail("E9000", "configured AGNI_LLD override is invalid or missing; set AGNI_LLD to an "
                                   "absolute path to an existing linker executable");
        }
        return k_Fail("E9000", "configured linker is missing; reconfigure the compiler or set "
                               "AGNI_LLD and AGNI_CLANG to absolute paths");
    }
    if (filePlan.m_Fuzzer && !FuzzTargetFunction(program, fileRequest.m_FuzzTarget))
    {
        // D83: the shim passes libFuzzer's bytes as one shared view and ignores no
        // result.
        return k_Fail("E0005", "--fuzz-target names no `fn " + fileRequest.m_FuzzTarget +
                                   "(data: Slice<u8>)` in the root module");
    }
    return true;
}
} // namespace Agni
