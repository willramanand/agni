#include "CSource.hpp"
#include "package/CInputs.hpp"
#include "package/Error.hpp"
#include "package/Features.hpp"
#include "package/PackageGraph.hpp"
#include "Target.hpp"
#include "target/AndroidTarget.hpp"
#include <filesystem>

#include "base/concurrency/WorkerLimits.hpp"
#include "base/concurrency/WorkerPool.hpp"
#include "config.hpp"
#include "GitSource.hpp"
#include "NativeTools.hpp"
#include "platform/Environment.hpp"
#include "platform/Files.hpp"
#include "platform/Subprocess.hpp"
#include "protocol/Json.hpp"
#include "support/Fingerprint.hpp"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <expected>
#include <fstream>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <sstream>
#include <system_error>
#include <utility>

namespace Agni::Project
{
namespace Fs = std::filesystem;
namespace
{

auto MakeCsError(const std::string& code, const std::string& message) -> std::unexpected<Error>
{
    return std::unexpected(Error(code, message));
}

auto SanitizeErrorOutput(std::string_view text) -> std::string
{
    std::string out(text.substr(0, 1024));
    for (char& c : out)
    {
        const auto k_U = static_cast<unsigned char>(c);
        if (c != '\n' && (k_U < 0x20 || k_U == 0x7f || k_U > 0x7f))
        {
            c = '?';
        }
    }
    return out;
}

auto ConfineExistingPath(const Fs::path& base, const Fs::path& rel, bool isDir, const std::string& where)
    -> std::expected<Fs::path, Error>
{
    if (rel.empty() || rel.is_absolute() || rel.has_root_name() || rel.has_root_directory())
    {
        return MakeCsError("PKG0001", where + " path must be relative to its dependency root");
    }
    for (const auto& part : rel)
    {
        if (part == "..")
        {
            return MakeCsError("PKG0001", where + " path cannot contain '..'");
        }
    }
    std::error_code ec;
    const auto k_CanonBase = Fs::canonical(base, ec);
    if (ec || k_CanonBase.empty())
    {
        return MakeCsError("PKG0002", where + " base directory is unavailable");
    }
    // Check no symlink along the path inside base.
    if (const auto k_Ok = TryRequireNoLinks(k_CanonBase, rel, where); !k_Ok)
    {
        return MakeCsError("PKG0002", k_Ok.error());
    }
    auto full = Fs::weakly_canonical(k_CanonBase / rel, ec);
    const auto k_Relative = full.lexically_relative(k_CanonBase);
    if (ec || full.empty() || k_Relative.empty() || *k_Relative.begin() == ".." || k_Relative.is_absolute())
    {
        return MakeCsError("PKG0001", where + " path resolves outside its dependency root");
    }
    if (isDir ? !Fs::is_directory(full, ec) : !Fs::is_regular_file(full, ec))
    {
        return MakeCsError("PKG0002", where + (isDir ? " directory does not exist" : " file does not exist"));
    }
    return full;
}

auto SplitIncludeEnv(std::string_view value) -> std::vector<Fs::path>
{
    std::vector<Fs::path> out;
#ifdef _WIN32
    constexpr char k_Sep = ';';
#else
    constexpr char k_Sep = ':';
#endif
    size_t start = 0;
    while (start <= value.size())
    {
        size_t end = value.find(k_Sep, start);
        if (end == std::string_view::npos)
        {
            end = value.size();
        }
        const auto k_Part = value.substr(start, end - start);
        start = end + 1;
        if (!k_Part.empty() && Fs::path(k_Part).is_absolute())
        {
            std::error_code ec;
            auto canon = Fs::weakly_canonical(Fs::path(k_Part), ec);
            if (!ec && !canon.empty() && Fs::is_directory(canon, ec))
            {
                out.push_back(std::move(canon));
            }
        }
    }
    return out;
}

// Clang's own builtin resource include directory (`<clang>/../lib/clang/<ver>/include` or
// `<clang>/clang/<ver>/include`) holding `stddef.h`; the highest numeric version wins.
auto ClangBuiltinInclude() -> std::optional<Fs::path>
{
    if (NativeTools::Clang().empty())
    {
        return std::nullopt;
    }
    std::error_code ec;
    const Fs::path k_ClangExe = Fs::weakly_canonical(NativeTools::Clang(), ec);
    if (ec || k_ClangExe.empty() || !k_ClangExe.is_absolute())
    {
        return std::nullopt;
    }
    std::vector<Fs::path> found;
    const Fs::path k_Parent = k_ClangExe.parent_path();
    for (const Fs::path& base : {k_Parent.parent_path() / "lib" / "clang", k_Parent / "clang"})
    {
        std::error_code dirEc;
        if (!Fs::is_directory(base, dirEc))
        {
            continue;
        }
        std::error_code itEc;
        for (Fs::directory_iterator it(base, itEc), end; !itEc && it != end; it.increment(itEc))
        {
            std::error_code fileEc;
            const Fs::path k_IncDir = it->path() / "include";
            if (Fs::is_regular_file(k_IncDir / "stddef.h", fileEc))
            {
                auto canonInc = Fs::weakly_canonical(k_IncDir, fileEc);
                if (!fileEc && !canonInc.empty())
                {
                    found.push_back(std::move(canonInc));
                }
                else
                {
                    found.push_back(k_IncDir);
                }
            }
        }
    }
    if (found.empty())
    {
        return std::nullopt;
    }
    return *std::max_element(found.begin(), found.end(),
                             [](const Fs::path& a, const Fs::path& b)
                             {
                                 const auto k_Version = [](const Fs::path& p)
                                 {
                                     const std::string k_Name = p.parent_path().filename().string();
                                     int number = 0;
                                     const auto k_Parsed =
                                         std::from_chars(k_Name.data(), k_Name.data() + k_Name.size(), number);
                                     return k_Parsed.ec == std::errc() ? number : 0;
                                 };
                                 return k_Version(a) < k_Version(b);
                             });
}

auto HostSystemIncludeRoots() -> std::vector<Fs::path>
{
    std::vector<Fs::path> roots;
    const auto k_AppendAll = [&](const std::vector<Fs::path>& list)
    {
        for (const auto& p : list)
        {
            if (std::find(roots.begin(), roots.end(), p) == roots.end())
            {
                roots.push_back(p);
            }
        }
    };
    std::string configured;
    if (NativeTools::UseCapturedSdk())
    {
        configured = AGNI_HOST_INCLUDE;
    }
    if (!configured.empty())
    {
        k_AppendAll(SplitIncludeEnv(configured));
    }
    if (const auto k_EnvInc = TryEnvironmentValue("INCLUDE"); k_EnvInc && *k_EnvInc && !(*k_EnvInc)->empty())
    {
        k_AppendAll(SplitIncludeEnv(**k_EnvInc));
    }
#ifdef _WIN32
    if (roots.empty() && !NativeTools::UseCapturedSdk())
    {
        k_AppendAll(NativeTools::InstalledWindowsSdk().m_Includes);
    }
#endif
    // Clang's own builtin resource include directory (`<clang>/../lib/clang/<ver>/include`).
    if (!NativeTools::Clang().empty())
    {
        std::error_code ec;
        const auto k_ClangDir = NativeTools::Clang().parent_path();
        const auto k_ClangLib = Fs::weakly_canonical(k_ClangDir.parent_path() / "lib" / "clang", ec);
        if (!ec && Fs::is_directory(k_ClangLib, ec))
        {
            roots.push_back(k_ClangLib);
        }
    }
    if (const auto k_BuiltinInc = ClangBuiltinInclude())
    {
        if (std::find(roots.begin(), roots.end(), *k_BuiltinInc) == roots.end())
        {
            roots.push_back(*k_BuiltinInc);
        }
    }
#ifdef _WIN32
    for (const char* envName : {"ProgramFiles", "ProgramFiles(x86)", "SystemRoot"})
    {
        if (const auto k_Val = TryEnvironmentValue(envName); k_Val && *k_Val && !(*k_Val)->empty())
        {
            std::error_code ec;
            auto canon = Fs::weakly_canonical(Fs::path(**k_Val), ec);
            if (!ec && !canon.empty())
            {
                roots.push_back(std::move(canon));
            }
        }
    }
#else
    for (const char* sysDir : {"/usr/include", "/usr/local/include", "/usr/lib", "/lib"})
    {
        std::error_code ec;
        auto canon = Fs::weakly_canonical(Fs::path(sysDir), ec);
        if (!ec && Fs::is_directory(canon, ec))
        {
            roots.push_back(std::move(canon));
        }
    }
#endif
    return roots;
}

auto IsUnderRoot(const Fs::path& path, const Fs::path& root) -> bool
{
    if (root.empty())
    {
        return false;
    }
    std::error_code ec;
    const auto k_CPath = Fs::weakly_canonical(path, ec);
    const auto k_CRoot = Fs::weakly_canonical(root, ec);
    if (ec || k_CPath.empty() || k_CRoot.empty())
    {
        return false;
    }
    const auto k_Rel = k_CPath.lexically_relative(k_CRoot);
    return !k_Rel.empty() && *k_Rel.begin() != ".." && !k_Rel.is_absolute();
}

auto EffectiveStd(const CSource& cs) -> std::string
{
    if (!cs.m_StdVer.empty())
    {
        return cs.m_StdVer;
    }
    return cs.m_Lang == "c++" ? "c++17" : "c11";
}

auto SpecIdentity(const CSource& cs, const Fs::path& base, const std::string& gitChecksum,
                  const std::vector<std::string>& targetLinks) -> std::string
{
    std::ostringstream out;
    out << "name=" << cs.m_Name << "\nlang=" << cs.m_Lang << "\nstd=" << EffectiveStd(cs) << "\ngit=" << cs.m_Git
        << "\nrev=" << cs.m_Rev << "\nchecksum=" << gitChecksum << "\nsubdir=" << cs.m_Subdir.generic_string()
        << "\nprefix=" << cs.m_SymbolPrefix;
    if (cs.m_Git.empty())
    {
        std::error_code ec;
        const auto k_CanonBase = Fs::weakly_canonical(base, ec);
        out << "\nbase=" << (ec ? base : k_CanonBase).generic_string();
    }
    for (const auto& f : cs.m_Files)
    {
        out << "\nfile=" << f.generic_string();
    }
    for (const auto& i : cs.m_Includes)
    {
        out << "\ninc=" << i.generic_string();
    }
    for (const auto& [k_K, k_V] : cs.m_Defines)
    {
        out << "\ndef=" << k_K << "=" << k_V;
    }
    for (const auto& l : targetLinks)
    {
        out << "\nlink=" << l;
    }
    out << "\nlicense=" << cs.m_License << "\nnotice=" << cs.m_Notice.generic_string();
    return Fingerprint(out.str());
}

auto IsCrossTarget(const TargetDescription& target) -> bool
{
    return std::string_view(target.m_Name) != std::string_view(HostTarget().m_Name);
}

auto AndroidMultiarchSubdir(const TargetDescription& target) -> std::string
{
    if (std::string_view(target.m_Os) != "android")
    {
        return {};
    }
    const std::string_view k_Arch(target.m_Arch ? target.m_Arch : "");
    if (k_Arch == "arm64" || k_Arch == "aarch64")
    {
        return "aarch64-linux-android";
    }
    if (k_Arch == "x64" || k_Arch == "x86_64")
    {
        return "x86_64-linux-android";
    }
    return {};
}

auto ParseAndroidApiSuffix(std::string_view text) -> int
{
    if (text.empty())
    {
        return 0;
    }
    int api = 0;
    for (const char k_C : text)
    {
        if (k_C < '0' || k_C > '9')
        {
            return 0;
        }
        api = api * 10 + (k_C - '0');
        if (api > 99)
        {
            return 0;
        }
    }
    return api;
}

auto EffectiveAndroidTriple(const TargetDescription& target, int explicitApi) -> std::string
{
    const std::string_view k_Base = target.m_LlvmTriple ? std::string_view(target.m_LlvmTriple) : std::string_view{};
    if (!IsAndroidTarget(target))
    {
        return std::string(k_Base);
    }
    for (const std::string_view k_Prefix : {"aarch64-linux-android", "x86_64-linux-android"})
    {
        if (k_Base.starts_with(k_Prefix))
        {
            const std::string_view k_Suffix = k_Base.substr(k_Prefix.size());
            if (!k_Suffix.empty() && ParseAndroidApiSuffix(k_Suffix) > 0)
            {
                return std::string(k_Base);
            }
            break;
        }
    }
    int api = k_DefaultAndroidMinApi;
    if (explicitApi > 0)
    {
        api = explicitApi;
    }
    else if (const auto k_Env = TryEnvironmentValue("AGNI_ANDROID_API"); k_Env && *k_Env && !(*k_Env)->empty())
    {
        if (const auto k_Parsed = ParseAndroidApiLevel(**k_Env); k_Parsed)
        {
            api = *k_Parsed;
        }
    }
    if (auto qual = AndroidClangTriple(target, api); qual)
    {
        return std::move(*qual);
    }
    return std::string(k_Base);
}

auto AndroidBaseTriplesMatch(std::string_view lhs, std::string_view rhs) -> bool
{
    if (lhs == rhs)
    {
        return true;
    }
    for (const std::string_view k_Prefix : {"aarch64-linux-android", "x86_64-linux-android"})
    {
        if (lhs.starts_with(k_Prefix) && rhs.starts_with(k_Prefix))
        {
            const auto k_LSuf = lhs.substr(k_Prefix.size());
            const auto k_RSuf = rhs.substr(k_Prefix.size());
            const bool k_LOk = k_LSuf.empty() || ParseAndroidApiSuffix(k_LSuf) > 0;
            const bool k_ROk = k_RSuf.empty() || ParseAndroidApiSuffix(k_RSuf) > 0;
            return k_LOk && k_ROk;
        }
    }
    return false;
}

auto GnuMultiarchSubdir(const TargetDescription& target) -> std::string
{
    if (std::string_view(target.m_Os) != "linux")
    {
        return {};
    }
    const std::string_view k_Arch(target.m_Arch ? target.m_Arch : "");
    const std::string_view k_Env(target.m_Environment && *target.m_Environment ? target.m_Environment : "gnu");
    if (k_Arch == "arm64" || k_Arch == "aarch64")
    {
        return "aarch64-linux-" + std::string(k_Env);
    }
    if (k_Arch == "x64" || k_Arch == "x86_64")
    {
        return "x86_64-linux-" + std::string(k_Env);
    }
    return {};
}

// Validates an explicit target sysroot against `target`. When a `target-sdk.json`
// manifest is present at `<sysroot>/target-sdk.json` or `<sysroot>/../target-sdk.json`,
// its `profile` and `triple` MUST agree with `target`. Returns canonical sysroot path
// and an optional SDK identity fingerprint.
struct ValidatedSysroot
{
    Fs::path m_Path;
    std::vector<Fs::path> m_IncludeDirs;
    std::string m_Identity;
    int m_AndroidApi = 0;
};

auto ValidateSysrootForTarget(const Fs::path& rawSysroot, const TargetDescription& target, const std::string& where)
    -> std::expected<ValidatedSysroot, Error>
{
    std::error_code ec;
    const Fs::path k_Canon = Fs::canonical(rawSysroot, ec);
    if (ec || k_Canon.empty() || !Fs::is_directory(k_Canon, ec))
    {
        return MakeCsError("PKG0002", where + ": --sysroot directory is unavailable: " + rawSysroot.string());
    }
    std::string sdkDigest;
    int manifestAndroidApi = 0;
    const bool k_IsAndroid = std::string_view(target.m_Os) == "android";
    for (const Fs::path& manifest : {k_Canon / "target-sdk.json", k_Canon.parent_path() / "target-sdk.json"})
    {
        if (!Fs::is_regular_file(manifest, ec))
        {
            continue;
        }
        const auto k_Read = ReadBounded(manifest, size_t{1024} * 1024);
        if (k_Read.m_Status != BoundedRead::Status::Ok)
        {
            return MakeCsError("PKG0002", where + ": target-sdk.json is unreadable or too large");
        }
        const Agni::Protocol::JsonLimits k_Limits;
        auto parsed = Agni::Protocol::TryParseJson(k_Read.m_Text, k_Limits);
        if (!parsed.m_Value || !parsed.m_Value->IsObject())
        {
            return MakeCsError("PKG0002", where + ": target-sdk.json must be a valid JSON object: " + parsed.m_Error);
        }
        const auto* profile = parsed.m_Value->StringAt("profile");
        if (!profile || *profile != std::string_view(target.m_Name))
        {
            return MakeCsError("PKG0001", where + ": --sysroot target-sdk.json profile '" + (profile ? *profile : "") +
                                              "' does not match target '" + target.m_Name + "'");
        }
        const auto* triple = parsed.m_Value->StringAt("triple");
        const bool k_TripleMatch = triple && (k_IsAndroid
                                                  ? AndroidBaseTriplesMatch(*triple, target.m_LlvmTriple)
                                                  : (*triple == std::string_view(target.m_LlvmTriple)));
        if (!k_TripleMatch)
        {
            return MakeCsError("PKG0001", where + ": --sysroot target-sdk.json triple '" + (triple ? *triple : "") +
                                              "' does not match target '" + target.m_LlvmTriple + "'");
        }
        if (k_IsAndroid)
        {
            if (const auto k_MinApi = parsed.m_Value->IntegerAt("min_api"); k_MinApi && *k_MinApi >= 21 && *k_MinApi <= 99)
            {
                manifestAndroidApi = static_cast<int>(*k_MinApi);
            }
            else if (const auto k_Api = parsed.m_Value->IntegerAt("android_api"); k_Api && *k_Api >= 21 && *k_Api <= 99)
            {
                manifestAndroidApi = static_cast<int>(*k_Api);
            }
        }
        sdkDigest = Fingerprint(k_Read.m_Text);
        break;
    }
    ValidatedSysroot out;
    out.m_Path = k_Canon;
    out.m_AndroidApi = manifestAndroidApi;
    out.m_Identity = k_Canon.generic_string() + (sdkDigest.empty() ? "" : (":" + sdkDigest));
    const std::string k_Multiarch = k_IsAndroid ? AndroidMultiarchSubdir(target) : GnuMultiarchSubdir(target);
    if (!k_Multiarch.empty())
    {
        const Fs::path k_MultiInc = k_Canon / "usr" / "include" / k_Multiarch;
        if (Fs::is_directory(k_MultiInc, ec))
        {
            out.m_IncludeDirs.push_back(Fs::weakly_canonical(k_MultiInc, ec));
        }
    }
    for (const Fs::path& cand : {k_Canon / "usr" / "include", k_Canon / "include"})
    {
        if (Fs::is_directory(cand, ec))
        {
            const Fs::path k_CandCanon = Fs::weakly_canonical(cand, ec);
            if (!ec && !k_CandCanon.empty() &&
                std::find(out.m_IncludeDirs.begin(), out.m_IncludeDirs.end(), k_CandCanon) == out.m_IncludeDirs.end())
            {
                out.m_IncludeDirs.push_back(k_CandCanon);
            }
        }
    }
    if ((std::string_view(target.m_Os) == "linux" || k_IsAndroid) && out.m_IncludeDirs.empty())
    {
        return MakeCsError("PKG0002", where + ": --sysroot for " + std::string(target.m_Os) +
                                          " target contains no usr/include or include directory");
    }
    return out;
}

auto TargetSystemIncludeRoots(const TargetDescription& target, const std::optional<ValidatedSysroot>& sysroot,
                              const std::optional<Fs::path>& builtinInc) -> std::vector<Fs::path>
{
    if (sysroot)
    {
        std::vector<Fs::path> roots = sysroot->m_IncludeDirs;
        if (std::find(roots.begin(), roots.end(), sysroot->m_Path) == roots.end())
        {
            roots.push_back(sysroot->m_Path);
        }
        if (builtinInc && std::find(roots.begin(), roots.end(), *builtinInc) == roots.end())
        {
            roots.push_back(*builtinInc);
        }
        return roots;
    }
    if (IsCrossTarget(target))
    {
        // Cross builds without explicit sysroot must NEVER inherit host include roots.
        std::vector<Fs::path> roots;
        if (builtinInc)
        {
            roots.push_back(*builtinInc);
        }
        return roots;
    }
    return HostSystemIncludeRoots();
}

auto IsCoffArchiver(const Fs::path& archiver) -> bool
{
    std::string stem = archiver.stem().string();
    std::transform(stem.begin(), stem.end(), stem.begin(),
                   [](unsigned char c)
                   {
                       return static_cast<char>(std::tolower(c));
                   });
    return stem == "lld-link" || stem == "lib" || stem == "link";
}

auto ArchiverForTarget(const TargetDescription& target) -> Fs::path
{
    Fs::path defaultArchiver = NativeTools::Archiver();
    const bool k_TargetWindows = std::string_view(target.m_Os) == "windows";
    if (!k_TargetWindows && (defaultArchiver.empty() || IsCoffArchiver(defaultArchiver)))
    {
        // Prefer `llvm-ar` beside the configured Clang when producing ELF archives
        // from a Windows host (where NativeTools::Archiver() is typically lld-link).
        if (!NativeTools::Clang().empty())
        {
            const Fs::path k_Dir = NativeTools::Clang().parent_path();
            for (const char* name : {"llvm-ar.exe", "llvm-ar"})
            {
                const Fs::path k_Cand = k_Dir / name;
                std::error_code ec;
                if (Fs::is_regular_file(k_Cand, ec))
                {
                    return k_Cand;
                }
            }
        }
    }
    return defaultArchiver;
}

auto WriteArchive(const std::vector<Fs::path>& objects, const Fs::path& archivePath, const TargetDescription& target,
                  const std::string& where) -> std::expected<void, Error>
{
    const Fs::path k_Archiver = ArchiverForTarget(target);
    if (k_Archiver.empty())
    {
        return MakeCsError("PKG0002", where + ": no archiver (lld-link / llvm-ar) configured");
    }
    const bool k_UseCoffLib = IsCoffArchiver(k_Archiver);
    const bool k_TargetWindows = std::string_view(target.m_Os) == "windows";
    if (k_UseCoffLib && !k_TargetWindows)
    {
        return MakeCsError("PKG0002", where + ": COFF archiver '" + k_Archiver.filename().string() +
                                          "' cannot build static archive for target '" + target.m_Name + "'");
    }
    const auto k_Staged = archivePath.parent_path() / (archivePath.filename().string() + ".staged");
    std::error_code ec;
    Fs::remove(k_Staged, ec);
    std::vector<std::string> args{k_Archiver.string()};
    if (k_UseCoffLib)
    {
        args.emplace_back("/lib");
        args.emplace_back("/nologo");
        args.push_back("/out:" + k_Staged.string());
    }
    else
    {
        args.emplace_back("rcsD");
        args.push_back(k_Staged.string());
    }
    for (const auto& obj : objects)
    {
        args.push_back(obj.string());
    }
    const auto k_Res = TryCaptureProcess(args, 65536, false, k_CSourceCompileTimeoutMs);
    if (!k_Res)
    {
        Fs::remove(k_Staged, ec);
        return MakeCsError("PKG0001", where + " archiver failed:\n" + SanitizeErrorOutput(k_Res.error()));
    }
    if (k_Res->m_ExitCode != 0)
    {
        Fs::remove(k_Staged, ec);
        return MakeCsError("PKG0001", where + " archiver failed:\n" + SanitizeErrorOutput(k_Res->m_Err + k_Res->m_Out));
    }
    Fs::rename(k_Staged, archivePath, ec);
    if (ec)
    {
        Fs::remove(k_Staged, ec);
        return MakeCsError("PKG0003", where + ": failed to publish static archive");
    }
    return {};
}

auto DepfileMetaMatches(const Fs::path& metaPath, const Fs::path& objPath, const std::string& expectedKey,
                        const Fs::path& sourceBase, const std::vector<Fs::path>& sysRoots) -> bool
{
    std::error_code ec;
    if (!Fs::is_regular_file(objPath, ec) || !Fs::is_regular_file(metaPath, ec))
    {
        return false;
    }
    const auto k_Meta = ReadBounded(metaPath, k_MaxCSourceDepfileBytes);
    if (k_Meta.m_Status != BoundedRead::Status::Ok)
    {
        return false;
    }
    std::istringstream in(k_Meta.m_Text);
    std::string line;
    if (!std::getline(in, line) || line != "agni-cobj-3")
    {
        return false;
    }
    if (!std::getline(in, line) || line != expectedKey)
    {
        return false;
    }
    while (std::getline(in, line))
    {
        const auto k_Tab = line.find('\t');
        if (k_Tab == std::string::npos)
        {
            return false;
        }
        const auto k_Digest = line.substr(0, k_Tab);
        const Fs::path k_Dep(line.substr(k_Tab + 1));
        if (!Fs::is_regular_file(k_Dep, ec))
        {
            return false;
        }
        // Re-check confinement in case a symlink appeared since cache write.
        if (!IsUnderRoot(k_Dep, sourceBase) && std::none_of(sysRoots.begin(), sysRoots.end(),
                                                            [&](const Fs::path& r)
                                                            {
                                                                return IsUnderRoot(k_Dep, r);
                                                            }))
        {
            return false;
        }
        const auto k_DepDigest = TryFileFingerprint(k_Dep);
        if (!k_DepDigest || *k_DepDigest != k_Digest)
        {
            return false;
        }
    }
    return true;
}

} // namespace

auto ParseCSourceDepfile(std::string_view content, const Fs::path& sourceBase, const std::vector<Fs::path>& systemRoots)
    -> std::expected<std::vector<Fs::path>, Error>
{
    if (content.size() > k_MaxCSourceDepfileBytes)
    {
        return MakeCsError("PKG0001", "[c-source] depfile exceeds 1 MiB safety limit");
    }
    if (content.find('\0') != std::string_view::npos)
    {
        return MakeCsError("PKG0001", "[c-source] depfile contains NUL byte");
    }
    // Unfold backslash line continuations (both `\\\r\n` and `\\\n`).
    std::string flat;
    flat.reserve(content.size());
    for (size_t i = 0; i < content.size(); ++i)
    {
        if (content[i] == '\\')
        {
            if (i + 1 < content.size() && content[i + 1] == '\n')
            {
                ++i;
                flat.push_back(' ');
                continue;
            }
            if (i + 2 < content.size() && content[i + 1] == '\r' && content[i + 2] == '\n')
            {
                i += 2;
                flat.push_back(' ');
                continue;
            }
        }
        flat.push_back(content[i]);
    }
    // Find `<target>: <deps...>` (`:` followed by space or end-of-line; ignore Windows drive
    // `C:\`).
    size_t colon = std::string::npos;
    for (size_t i = 0; i < flat.size(); ++i)
    {
        if (flat[i] == ':' && (i + 1 == flat.size() || flat[i + 1] == ' ' || flat[i + 1] == '\t' ||
                               flat[i + 1] == '\n' || flat[i + 1] == '\r'))
        {
            colon = i;
            break;
        }
    }
    if (colon == std::string::npos)
    {
        return MakeCsError("PKG0001", "[c-source] malformed depfile (missing ':' separator)");
    }

    std::vector<Fs::path> deps;
    size_t pos = colon + 1;
    while (pos < flat.size())
    {
        while (pos < flat.size() && (flat[pos] == ' ' || flat[pos] == '\t' || flat[pos] == '\r' || flat[pos] == '\n'))
        {
            ++pos;
        }
        if (pos >= flat.size())
        {
            break;
        }
        std::string token;
        while (pos < flat.size() && flat[pos] != ' ' && flat[pos] != '\t' && flat[pos] != '\r' && flat[pos] != '\n')
        {
            if (flat[pos] == '\\' && pos + 1 < flat.size() &&
                (flat[pos + 1] == ' ' || flat[pos + 1] == '#' || flat[pos + 1] == '\\'))
            {
                token.push_back(flat[pos + 1]);
                pos += 2;
            }
            else if (flat[pos] == '$' && pos + 1 < flat.size() && flat[pos + 1] == '$')
            {
                token.push_back('$');
                pos += 2;
            }
            else
            {
                token.push_back(flat[pos]);
                ++pos;
            }
        }
        if (token.empty())
        {
            continue;
        }
        if (deps.size() >= k_MaxCSourceDepfileDeps)
        {
            return MakeCsError("PKG0001", "[c-source] depfile exceeds max dependency limit (" +
                                              std::to_string(k_MaxCSourceDepfileDeps) + ")");
        }
        const Fs::path k_RawDep(token);
        const Fs::path k_Candidate = k_RawDep.is_absolute() ? k_RawDep : (sourceBase / k_RawDep);
        std::error_code ec;
        const auto k_Canon = Fs::weakly_canonical(k_Candidate, ec);
        if (ec || k_Canon.empty())
        {
            return MakeCsError("PKG0001", "[c-source] depfile references unresolvable path");
        }
        const bool k_InSource = IsUnderRoot(k_Canon, sourceBase);
        const bool k_InSystem = std::any_of(systemRoots.begin(), systemRoots.end(),
                                            [&](const Fs::path& r)
                                            {
                                                return IsUnderRoot(k_Canon, r);
                                            });
        if (!k_InSource && !k_InSystem)
        {
            return MakeCsError("PKG0001", "[c-source] header escapes dependency root: " + SanitizeErrorOutput(token));
        }
        if (!k_RawDep.is_absolute() || !k_InSystem)
        {
            for (const auto& seg : k_RawDep)
            {
                if (seg == "..")
                {
                    return MakeCsError("PKG0001", "[c-source] depfile contains parent traversal '..'");
                }
            }
        }
        if (k_InSource && std::find(deps.begin(), deps.end(), k_Canon) == deps.end())
        {
            deps.push_back(k_Canon);
        }
    }
    return deps;
}

auto PrepareCSources(const Graph& graph, const FeatureSets& featureSets, const TargetDescription& target,
                     const std::string& profile, int optLevel, const std::string& debugLevel, GitFetch fetch,
                     bool compile, const Fs::path* cacheDir, const Fs::path* sysroot)
    -> std::expected<CSourceBuildResult, Error>
{
    CSourceBuildResult out;
    const auto k_EntryIt = graph.m_Packages.find(graph.m_Entry);
    if (k_EntryIt == graph.m_Packages.end())
    {
        return MakeCsError("PKG0002", "[c-source] entry package missing from graph");
    }
    const auto& entry = k_EntryIt->second;
    std::optional<ValidatedSysroot> validSysroot;
    if (sysroot != nullptr && !sysroot->empty())
    {
        auto sysRes = ValidateSysrootForTarget(*sysroot, target, "[c-source]");
        if (!sysRes)
        {
            return std::unexpected(sysRes.error());
        }
        validSysroot = std::move(*sysRes);
    }
    const bool k_IsCross = IsCrossTarget(target);
    const bool k_StrictIncludes = k_IsCross || validSysroot.has_value();
    const bool k_TargetLinux = std::string_view(target.m_Os) == "linux";
    const bool k_TargetAndroid = std::string_view(target.m_Os) == "android";
    const bool k_TargetPic = k_TargetLinux || k_TargetAndroid;
    const std::string k_EffectiveTriple =
        EffectiveAndroidTriple(target, validSysroot ? validSysroot->m_AndroidApi : 0);
    const auto k_BuiltinInc = ClangBuiltinInclude();
    const auto k_SysRoots = TargetSystemIncludeRoots(target, validSysroot, k_BuiltinInc);
    const bool k_CustomCache = cacheDir != nullptr && !cacheDir->empty();
    const auto k_StateDir = std::string(".agni");
    const Fs::path k_CacheRootBase =
        k_CustomCache ? (*cacheDir / "c-source") : (entry.m_Root / k_StateDir / "c-source");
    // Preserve native host cache layout (`<cache>/c-source/<name>`), while isolating
    // cross-target objects and archives under `<cache>/c-source/<target>/<name>`.
    const Fs::path k_CacheRoot = k_IsCross ? (k_CacheRootBase / target.m_Name) : k_CacheRootBase;

    if (compile)
    {
        std::error_code dirEc;
        if (k_CustomCache)
        {
            Fs::create_directories(*cacheDir, dirEc);
            if (dirEc)
            {
                return MakeCsError("PKG0002", "c-source cache directory unavailable: " + dirEc.message());
            }
            if (const auto k_Ok = TryRequireNoLinks(*cacheDir, Fs::path("c-source"), "c-source cache"); !k_Ok)
            {
                return MakeCsError("PKG0002", k_Ok.error());
            }
        }
        else
        {
            if (const auto k_Ok = TryRequireNoLinks(entry.m_Root, Fs::path(k_StateDir) / "c-source", "c-source cache");
                !k_Ok)
            {
                return MakeCsError("PKG0002", k_Ok.error());
            }
        }
        if (k_IsCross)
        {
            if (const auto k_Ok = TryRequireNoLinks(k_CacheRootBase, target.m_Name, "c-source target cache"); !k_Ok)
            {
                return MakeCsError("PKG0002", k_Ok.error());
            }
        }
        Fs::create_directories(k_CacheRoot, dirEc);
        if (dirEc)
        {
            return MakeCsError("PKG0002", "c-source cache directory unavailable: " + dirEc.message());
        }
    }

    struct Seen
    {
        std::string m_SpecHash;
        std::string m_PkgId;
    };
    std::map<std::string, Seen> seen;
    std::set<std::string> syntheticModules;

    for (const auto& [k_PkgId, k_Pkg] : graph.m_Packages)
    {
        const auto k_EnabledIt = featureSets.find(k_PkgId);
        const std::vector<std::string> k_NoFeats;
        const auto& enabledFeats = k_EnabledIt == featureSets.end() ? k_NoFeats : k_EnabledIt->second;

        for (const auto& [k_CsName, k_Cs] : k_Pkg.m_CSources)
        {
            const std::string k_Where = "[c-source." + k_CsName + "]";
            if (!k_Cs.m_Feature.empty())
            {
                if (std::find(enabledFeats.begin(), enabledFeats.end(), k_Cs.m_Feature) == enabledFeats.end())
                {
                    continue; // feature gate closed
                }
            }

            if (k_Cs.m_Lang == "c++")
            {
                out.m_UsedCpp = true;
            }

            // 1. Resolve dependency root (git checkout or contained local path or pkg.root).
            Fs::path base;
            std::string gitChecksum;
            if (!k_Cs.m_Git.empty())
            {
                if (fetch == GitFetch::Unprepared)
                {
                    // Check without network? Callers using check still validate checkout existence
                    // when git_checkout is invoked with offline/unprepared.
                }
                auto checkoutRes = TryGitCheckout(k_Cs.m_Git, k_Cs.m_Rev, fetch);
                if (!checkoutRes)
                {
                    return std::unexpected(checkoutRes.error());
                }
                const Fs::path k_Checkout = std::move(*checkoutRes);
                if (const auto* origin = GitOrigin(k_Checkout))
                {
                    gitChecksum = origin->m_Checksum;
                }
                if (k_Cs.m_Subdir.empty())
                {
                    base = k_Checkout;
                }
                else
                {
                    auto resolved = ConfineExistingPath(k_Checkout, k_Cs.m_Subdir, true, k_Where + " subdir");
                    if (!resolved)
                    {
                        return std::unexpected(resolved.error());
                    }
                    base = std::move(*resolved);
                }
            }
            else if (!k_Cs.m_Path.empty())
            {
                auto resolved = ConfineExistingPath(k_Pkg.m_Root, k_Cs.m_Path, true, k_Where + " path");
                if (!resolved)
                {
                    return std::unexpected(resolved.error());
                }
                base = std::move(*resolved);
            }
            else
            {
                std::error_code ec;
                base = Fs::canonical(k_Pkg.m_Root, ec);
                if (ec || base.empty())
                {
                    return MakeCsError("PKG0002", k_Where + ": package root unavailable");
                }
            }

            // Collect target links (`all` + OS-specific).
            std::vector<std::string> csLinks;
            for (const char* key : {"all", target.m_Os})
            {
                if (auto const k_It = k_Cs.m_Links.find(key); k_It != k_Cs.m_Links.end())
                {
                    for (const auto& lib : k_It->second)
                    {
                        if (std::find(csLinks.begin(), csLinks.end(), lib) == csLinks.end())
                        {
                            csLinks.push_back(lib);
                        }
                    }
                }
            }

            // Dedup / clash check (D-GX.16).
            const auto k_Hash = SpecIdentity(k_Cs, base, gitChecksum, csLinks);
            if (auto const k_It = seen.find(k_CsName); k_It != seen.end())
            {
                if (k_It->second.m_SpecHash != k_Hash)
                {
                    std::string message = k_Where;
                    message.append(" conflicts with another package's [c-source.").append(k_CsName);
                    message.append("] (different source, files, or defines)");
                    return MakeCsError("PKG0001", message);
                }
                continue; // identical spec deduplicates
            }
            seen.emplace(k_CsName, Seen{k_Hash, k_PkgId});

            // Record lock metadata row.
            CSourceLock lockRow;
            lockRow.m_Name = k_CsName;
            lockRow.m_Source = k_Cs.m_Git.empty() ? "path" : "git";
            lockRow.m_Git = k_Cs.m_Git;
            lockRow.m_Rev = k_Cs.m_Rev;
            lockRow.m_Checksum = gitChecksum;
            lockRow.m_License = k_Cs.m_License;
            lockRow.m_Notice = k_Cs.m_Notice.generic_string();
            out.m_LockRows.push_back(lockRow);

            // Validate notice file if declared.
            if (!k_Cs.m_Notice.empty())
            {
                if (auto notice = ConfineExistingPath(base, k_Cs.m_Notice, false, k_Where + " notice"); !notice)
                {
                    return std::unexpected(notice.error());
                }
            }

            // Confine all files, includes, and headers strictly inside `base`.
            std::vector<Fs::path> srcFiles;
            srcFiles.reserve(k_Cs.m_Files.size());
            for (const auto& f : k_Cs.m_Files)
            {
                auto resolved = ConfineExistingPath(base, f, false, k_Where + " files");
                if (!resolved)
                {
                    return std::unexpected(resolved.error());
                }
                srcFiles.push_back(std::move(*resolved));
            }
            std::vector<Fs::path> incDirs;
            incDirs.reserve(k_Cs.m_Includes.size());
            for (const auto& inc : k_Cs.m_Includes)
            {
                auto resolved = ConfineExistingPath(base, inc, true, k_Where + " includes");
                if (!resolved)
                {
                    return std::unexpected(resolved.error());
                }
                incDirs.push_back(std::move(*resolved));
            }
            std::vector<Fs::path> hdrFiles;
            hdrFiles.reserve(k_Cs.m_Headers.size());
            for (const auto& h : k_Cs.m_Headers)
            {
                auto resolved = ConfineExistingPath(base, h, false, k_Where + " headers");
                if (!resolved)
                {
                    return std::unexpected(resolved.error());
                }
                hdrFiles.push_back(std::move(*resolved));
            }

            // Append target links cleanly.
            for (const auto& lib : csLinks)
            {
                if (std::find(out.m_LinkLibraries.begin(), out.m_LinkLibraries.end(), lib) == out.m_LinkLibraries.end())
                {
                    out.m_LinkLibraries.push_back(lib);
                }
            }

            const Fs::path k_CsCache = k_CacheRoot / k_CsName;
            // Synthetic `[c-import]` bridge if headers are declared.
            if (!hdrFiles.empty())
            {
                const std::string k_ModName = k_Cs.m_Module.empty() ? ("c::" + k_CsName) : k_Cs.m_Module;
                if (!syntheticModules.insert(k_ModName).second)
                {
                    std::string message = k_Where;
                    message.append(" module '").append(k_ModName);
                    message.append("' duplicates another c-source module");
                    return MakeCsError("PKG0001", message);
                }
                CImport synth;
                synth.m_Name = "csource_" + k_CsName;
                synth.m_Module = k_ModName;
                synth.m_Includes = incDirs;
                synth.m_ClangBuiltins = true;
                synth.m_EnvBases.push_back(base);
                for (const auto& [k_K, k_V] : k_Cs.m_Defines)
                {
                    synth.m_Defines.push_back(k_V.empty() ? k_K : std::string(k_K).append("=").append(k_V));
                }
                if (hdrFiles.size() == 1)
                {
                    synth.m_Header = hdrFiles[0];
                }
                else
                {
                    if (compile)
                    {
                        if (const auto k_Ok = TryRequireNoLinks(k_CacheRoot, k_CsName, "c-source cache directory");
                            !k_Ok)
                        {
                            return MakeCsError("PKG0002", k_Ok.error());
                        }
                        std::error_code dirEc;
                        Fs::create_directories(k_CsCache, dirEc);
                        if (dirEc)
                        {
                            return MakeCsError("PKG0002", k_Where + ": cache directory failed: " + dirEc.message());
                        }
                        std::string umbrella;
                        for (const auto& h : hdrFiles)
                        {
                            umbrella += "#include \"" + h.generic_string() + "\"\n";
                        }
                        const auto k_UmbPath = k_CsCache / "umbrella.h";
                        if (const auto k_Ok =
                                TryRequireNoLinks(k_CacheRoot, Fs::path(k_CsName) / "umbrella.h", "umbrella header");
                            !k_Ok)
                        {
                            return MakeCsError("PKG0002", k_Ok.error());
                        }
                        if (const auto k_Ok = TryWriteWholeFile(k_UmbPath, umbrella); !k_Ok)
                        {
                            return MakeCsError("PKG0002", k_Ok.error());
                        }
                        synth.m_Header = k_UmbPath;
                        const auto k_CanonCache = Fs::canonical(k_CsCache, dirEc);
                        if (dirEc || k_CanonCache.empty())
                        {
                            return MakeCsError("PKG0002", k_Where + ": cache directory unavailable");
                        }
                        synth.m_EnvBases.push_back(k_CanonCache);
                    }
                    else
                    {
                        synth.m_Header = hdrFiles[0];
                    }
                }
                out.m_SyntheticCImports.push_back(std::move(synth));
            }

            if (!compile)
            {
                continue; // `agni fetch` only fetched checkouts & validated paths
            }

            if (NativeTools::Clang().empty())
            {
                return MakeCsError("PKG0002", k_Where + ": no clang binary configured for C compilation");
            }
            if (const auto k_Ok = TryRequireNoLinks(k_CacheRoot, k_CsName, "c-source cache directory"); !k_Ok)
            {
                return MakeCsError("PKG0002", k_Ok.error());
            }
            std::error_code dirEc;
            Fs::create_directories(k_CsCache, dirEc);
            if (dirEc)
            {
                return MakeCsError("PKG0002", k_Where + ": cache directory failed: " + dirEc.message());
            }

            // Compile each translation unit with object cache (`agni-cobj-3`) & bounded depfile.
            std::vector<Fs::path> objects(srcFiles.size());
            struct PendingTu
            {
                size_t m_Idx = 0;
                Fs::path m_Src;
                std::string m_SrcDigest;
                std::string m_CompileKey;
                Fs::path m_ObjPath;
                Fs::path m_DepPath;
                Fs::path m_MetaPath;
            };
            std::vector<PendingTu> pending;
            const std::string k_OptFlag = optLevel == 0 ? "-O0" : (optLevel >= 3 ? "-O3" : "-O2");
            const std::string k_StdFlag = "-std=" + EffectiveStd(k_Cs);
            const std::string k_LangFlag = k_Cs.m_Lang == "c++" ? "c++" : "c";
            const Fs::path k_TargetArchiver = ArchiverForTarget(target);
            std::string compilerKey =
                NativeTools::Identity(NativeTools::Clang()) + "\n" + NativeTools::Identity(k_TargetArchiver);
            for (const auto& dir : k_SysRoots)
            {
                compilerKey += "\n" + dir.generic_string();
            }
            const auto k_Tools = Fingerprint(compilerKey);
            const std::string k_SysrootKey = validSysroot ? validSysroot->m_Identity : std::string("no-sysroot");
            const std::string k_PicKey = k_TargetPic ? "pic" : "nopic";
            const std::string k_CppKey = k_Cs.m_Lang == "c++" ? "cpp-noexc-nortti" : "c";
            std::string archiveInputs;

            for (size_t idx = 0; idx < srcFiles.size(); ++idx)
            {
                const auto& src = srcFiles[idx];
                const auto k_SrcDigestRes = TryFileFingerprint(src);
                if (!k_SrcDigestRes)
                {
                    return MakeCsError("PKG0002", k_SrcDigestRes.error());
                }
                const auto& srcDigest = *k_SrcDigestRes;
                std::ostringstream keyBuf;
                keyBuf << "agni-cobj-3|" << k_Tools << "|" << profile << "|" << target.m_Name << "|"
                       << k_EffectiveTriple << "|" << target.m_LlvmDatalayout << "|" << k_SysrootKey << "|"
                       << (k_StrictIncludes ? "nostdinc" : "hostinc") << "|" << k_PicKey << "|" << k_CppKey << "|"
                       << k_OptFlag << "|" << debugLevel << "|" << k_Cs.m_Lang << "|" << EffectiveStd(k_Cs) << "|"
                       << (k_BuiltinInc ? k_BuiltinInc->generic_string() : "") << "|" << k_Hash << "|" << idx << "|"
                       << srcDigest;
                const auto k_CompileKey = Fingerprint(keyBuf.str());
                archiveInputs += k_CompileKey + "\n";
                const auto k_Stem = "obj_" + std::to_string(idx) + "_" + k_CompileKey.substr(0, 12);
                const auto k_ObjPath = k_CsCache / (k_Stem + ".o");
                const auto k_DepPath = k_CsCache / (k_Stem + ".d");
                const auto k_MetaPath = k_CsCache / (k_Stem + ".meta");

                objects[idx] = k_ObjPath;
                if (DepfileMetaMatches(k_MetaPath, k_ObjPath, k_CompileKey, base, k_SysRoots))
                {
                    continue;
                }
                pending.push_back(PendingTu{idx, src, srcDigest, k_CompileKey, k_ObjPath, k_DepPath, k_MetaPath});
            }

            const bool k_AnyRecompiled = !pending.empty();
            if (k_AnyRecompiled)
            {
                std::vector<std::string> baseArgv{
                    NativeTools::Clang().string(),
                    "--no-default-config",
                    "-x",
                    k_LangFlag,
                    "-c",
                    k_StdFlag,
                    "-target",
                    k_EffectiveTriple,
                    k_OptFlag,
                    "-ffunction-sections",
                    "-fdata-sections",
                    "-MD",
                };
                if (k_TargetPic)
                {
                    baseArgv.emplace_back("-fPIC");
                }
                if (k_StrictIncludes)
                {
                    baseArgv.emplace_back("-nostdinc");
                }
                if (validSysroot)
                {
                    baseArgv.push_back("--sysroot=" + validSysroot->m_Path.string());
                }
                if (k_Cs.m_Lang == "c++")
                {
                    baseArgv.emplace_back("-fno-exceptions");
                    baseArgv.emplace_back("-fno-rtti");
                    if (std::string_view(target.m_Os) == "windows")
                    {
                        baseArgv.emplace_back("-D_HAS_EXCEPTIONS=0");
                    }
                }
                if (debugLevel != "none")
                {
                    baseArgv.emplace_back("-g");
                }
                for (const auto& inc : incDirs)
                {
                    baseArgv.emplace_back("-I");
                    baseArgv.push_back(inc.string());
                }
                if (k_StrictIncludes)
                {
                    // Clang builtin headers must precede sysroot headers so
                    // limits.h / stdint.h #include_next into the sysroot cleanly.
                    if (k_BuiltinInc)
                    {
                        baseArgv.emplace_back("-isystem");
                        baseArgv.push_back(k_BuiltinInc->string());
                    }
                    if (validSysroot)
                    {
                        for (const auto& sysInc : validSysroot->m_IncludeDirs)
                        {
                            baseArgv.emplace_back("-isystem");
                            baseArgv.push_back(sysInc.string());
                        }
                    }
                }
                else if (std::string_view(target.m_Os) == "windows")
                {
                    if (k_BuiltinInc)
                    {
                        baseArgv.emplace_back("-isystem");
                        baseArgv.push_back(k_BuiltinInc->string());
                    }
                    std::string hostInc;
                    if (NativeTools::UseCapturedSdk())
                    {
                        hostInc = AGNI_HOST_INCLUDE;
                    }
                    for (const auto& sysInc : SplitIncludeEnv(hostInc))
                    {
                        baseArgv.emplace_back("-isystem");
                        baseArgv.push_back(sysInc.string());
                    }
                    if (hostInc.empty())
                    {
                        if (const auto k_EnvInc = TryEnvironmentValue("INCLUDE");
                            k_EnvInc && *k_EnvInc && !(*k_EnvInc)->empty())
                        {
                            for (const auto& sysInc : SplitIncludeEnv(**k_EnvInc))
                            {
                                baseArgv.emplace_back("-isystem");
                                baseArgv.push_back(sysInc.string());
                            }
#ifdef _WIN32
                        }
                        else if (!NativeTools::UseCapturedSdk())
                        {
                            for (const auto& dir : NativeTools::InstalledWindowsSdk().m_Includes)
                            {
                                baseArgv.emplace_back("-isystem");
                                baseArgv.push_back(dir.string());
                            }
#endif
                        }
                    }
                }
                for (const auto& [k_K, k_V] : k_Cs.m_Defines)
                {
                    baseArgv.push_back(k_V.empty() ? ("-D" + k_K)
                                                   : std::string("-D").append(k_K).append("=").append(k_V));
                }

                std::mutex errMu;
                size_t errTuIdx = SIZE_MAX;
                std::string errCode;
                std::string errMsg;
                auto recordError = [&](size_t tuIdx, std::string code, std::string msg)
                {
                    const std::lock_guard<std::mutex> k_Lock(errMu);
                    if (tuIdx < errTuIdx)
                    {
                        errTuIdx = tuIdx;
                        errCode = std::move(code);
                        errMsg = std::move(msg);
                    }
                };

                auto const k_CompileTu = [&](size_t pIdx) -> bool
                {
                    const auto& item = pending[pIdx];
                    std::vector<std::string> argv = baseArgv;
                    argv.emplace_back("-MF");
                    argv.push_back(item.m_DepPath.string());
                    argv.push_back(item.m_Src.string());
                    argv.emplace_back("-o");
                    argv.push_back(item.m_ObjPath.string());

                    const auto k_Res = TryCaptureProcess(argv, 65536, false, k_CSourceCompileTimeoutMs);
                    if (!k_Res)
                    {
                        recordError(item.m_Idx, "PKG0001",
                                    k_Where + " compilation failed for " + item.m_Src.filename().string() + ":\n" +
                                        SanitizeErrorOutput(k_Res.error()));
                        return false;
                    }
                    if (k_Res->m_ExitCode != 0)
                    {
                        recordError(item.m_Idx, "PKG0001",
                                    k_Where + " compilation failed for " + item.m_Src.filename().string() + ":\n" +
                                        SanitizeErrorOutput(k_Res->m_Err + k_Res->m_Out));
                        return false;
                    }

                    // Read & strictly confine depfile before caching metadata.
                    const auto k_DepRead = ReadBounded(item.m_DepPath, k_MaxCSourceDepfileBytes);
                    if (k_DepRead.m_Status != BoundedRead::Status::Ok)
                    {
                        recordError(item.m_Idx, "PKG0001", k_Where + ": missing or oversized depfile after compile");
                        return false;
                    }
                    const auto k_Deps = ParseCSourceDepfile(k_DepRead.m_Text, base, k_SysRoots);
                    if (!k_Deps)
                    {
                        recordError(item.m_Idx, k_Deps.error().m_Code, k_Deps.error().what());
                        return false;
                    }
                    std::ostringstream metaOut;
                    metaOut << "agni-cobj-3\n" << item.m_CompileKey << "\n";
                    metaOut << item.m_SrcDigest << "\t" << item.m_Src.string() << "\n";
                    for (const auto& d : *k_Deps)
                    {
                        std::error_code depEc;
                        if (!Fs::is_regular_file(d, depEc))
                        {
                            recordError(item.m_Idx, "PKG0001", k_Where + ": depfile entry missing");
                            return false;
                        }
                        const auto k_DepDigest = TryFileFingerprint(d);
                        if (!k_DepDigest)
                        {
                            recordError(item.m_Idx, "PKG0002", k_DepDigest.error());
                            return false;
                        }
                        metaOut << *k_DepDigest << "\t" << d.string() << "\n";
                    }
                    if (const auto k_Ok = TryWriteWholeFile(item.m_MetaPath, metaOut.str()); !k_Ok)
                    {
                        recordError(item.m_Idx, "PKG0002", k_Ok.error());
                        return false;
                    }
                    return true;
                };

                if (pending.size() >= 2)
                {
                    RunPool(DefaultWorkers(pending.size()), pending.size(), k_CompileTu);
                }
                else
                {
                    (void)k_CompileTu(0);
                }

                if (errTuIdx != SIZE_MAX)
                {
                    return MakeCsError(errCode, errMsg);
                }
            }

            const Fs::path k_ArchivePath = k_CsCache / ("lib" + k_CsName + ".a");
            std::error_code ec;
            // Objects are keyed by toolchain, but the public archive name is stable.
            // A -> B -> A must re-archive the original cached objects on the third build.
            const auto k_Inputs = k_CsCache / ("lib" + k_CsName + ".a.inputs");
            if (const auto k_Ok =
                    TryRequireNoLinks(k_CacheRoot, Fs::path(k_CsName) / k_Inputs.filename(), "c-source archive inputs");
                !k_Ok)
            {
                return MakeCsError("PKG0002", k_Ok.error());
            }
            const auto k_ExpectedInputs = Fingerprint(archiveInputs);
            std::string previousInputs;
            if (Fs::is_regular_file(k_Inputs, ec) && Fs::file_size(k_Inputs, ec) == k_ExpectedInputs.size())
            {
                std::ifstream in(k_Inputs, std::ios::binary);
                std::getline(in, previousInputs);
            }
            if (k_AnyRecompiled || previousInputs != k_ExpectedInputs || !Fs::is_regular_file(k_ArchivePath, ec))
            {
                if (const auto k_Ok = TryRequireNoLinks(k_CacheRoot, Fs::path(k_CsName) / ("lib" + k_CsName + ".a"),
                                                        "c-source archive");
                    !k_Ok)
                {
                    return MakeCsError("PKG0002", k_Ok.error());
                }
                if (const auto k_Ok = TryWriteWholeFile(k_Inputs, ""); !k_Ok)
                {
                    return MakeCsError("PKG0002", k_Ok.error());
                }
                if (const auto k_Ok = WriteArchive(objects, k_ArchivePath, target, k_Where); !k_Ok)
                {
                    return std::unexpected(k_Ok.error());
                }
                if (const auto k_Ok = TryWriteWholeFile(k_Inputs, k_ExpectedInputs); !k_Ok)
                {
                    return MakeCsError("PKG0002", k_Ok.error());
                }
            }
            const auto k_ArchiveAbs = Fs::canonical(k_ArchivePath, ec);
            if (ec || k_ArchiveAbs.empty())
            {
                return MakeCsError("PKG0002", k_Where + ": failed to resolve static archive");
            }
            const auto k_ArchiveDigest = TryFileFingerprint(k_ArchiveAbs);
            if (!k_ArchiveDigest)
            {
                return MakeCsError("PKG0002", k_ArchiveDigest.error());
            }
            out.m_InputDigests.push_back(k_ArchiveAbs.string() + "=" + *k_ArchiveDigest);
            out.m_Archives.push_back(k_ArchiveAbs);
        }
    }

    return out;
}

} // namespace Agni::Project
