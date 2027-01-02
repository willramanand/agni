#include "cli/AndroidCommand.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <expected>
#include <filesystem>
#include <iostream>
#include <map>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "TomlInclude.hpp"
#include "platform/Environment.hpp"
#include "platform/Files.hpp"
#include "platform/Subprocess.hpp"
#include "protocol/Json.hpp"
#include "support/Fingerprint.hpp"
#include "support/json_escape/JsonEscape.hpp"

namespace Agni::Cli
{
namespace
{
namespace Fs = std::filesystem;

constexpr std::string_view k_SchemaVersion = "1";
constexpr std::string_view k_TemplateId = "agni-android";
constexpr std::string_view k_TemplateRevision = "2027.01.1";
constexpr int64_t k_MinSupportedAndroidApi = 28;
constexpr int64_t k_MaxSupportedAndroidApi = 37;
constexpr int64_t k_MaxVersionCode = 2100000000;
constexpr size_t k_MaxManifestBytes = size_t{1024} * 1024;
constexpr unsigned k_DefaultTestTimeoutMs = 120000;
constexpr size_t k_DefaultLogLines = 500;
constexpr size_t k_DefaultLogMaxBytes = size_t{512} * 1024;

constexpr std::array<std::string_view, 2> k_SupportedAbis = {"arm64-v8a", "x86_64"};

constexpr std::array<std::string_view, 19> k_AllowedServices = {
    "p0.lifecycle",    "p0.storage", "p0.ime",      "p0.clipboard",     "p0.permissions",
    "p1.documents",    "p1.share",   "p1.intents",  "p1.notifications", "p1.connectivity",
    "p2.photo_picker", "p2.camera",  "p2.location", "p2.biometric",     "p2.sensors",
    "p3.work",         "p3.widget",  "p4.billing",  "p4.media",
};

constexpr std::array<std::string_view, 53> k_JavaKeywords = {
    "abstract",  "assert",   "boolean",  "break",    "byte",    "case",         "catch",     "char",       "class",
    "const",     "continue", "default",  "do",       "double",  "else",         "enum",      "extends",    "final",
    "finally",   "float",    "for",      "goto",     "if",      "implements",   "import",    "instanceof", "int",
    "interface", "long",     "native",   "new",      "package", "private",      "protected", "public",     "return",
    "short",     "static",   "strictfp", "super",    "switch",  "synchronized", "this",      "throw",      "throws",
    "transient", "try",      "void",     "volatile", "while",   "true",         "false",     "null",
};

constexpr std::array<std::string_view, 27> k_ForbiddenKeys = {
    "sdk_dir",       "ndk_dir",           "android_sdk",   "android_ndk",    "local_sdk",      "local_ndk",
    "sdk_path",      "ndk_path",          "sdk_root",      "ndk_root",       "java_home",      "gradle_home",
    "keystore_path", "keystore_password", "key_password",  "store_password", "signing_secret", "signing_password",
    "signing_key",   "private_key",       "client_secret", "api_key",        "secret",         "token",
    "password",      "passphrase",        "credentials",
};

auto ToLowerAscii(std::string_view text) -> std::string
{
    std::string out;
    out.reserve(text.size());
    for (const char k_Ch : text)
    {
        out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(k_Ch))));
    }
    return out;
}

auto TrimWhitespace(std::string_view text) -> std::string_view
{
    while (!text.empty() && std::isspace(static_cast<unsigned char>(text.front())))
    {
        text.remove_prefix(1);
    }
    while (!text.empty() && std::isspace(static_cast<unsigned char>(text.back())))
    {
        text.remove_suffix(1);
    }
    return text;
}

auto Contains(const auto& arr, std::string_view value) -> bool
{
    return std::find(arr.begin(), arr.end(), value) != arr.end();
}

auto SplitString(std::string_view text, char delim) -> std::vector<std::string_view>
{
    std::vector<std::string_view> parts;
    size_t start = 0;
    while (start <= text.size())
    {
        const size_t k_Pos = text.find(delim, start);
        if (k_Pos == std::string_view::npos)
        {
            parts.push_back(text.substr(start));
            break;
        }
        parts.push_back(text.substr(start, k_Pos - start));
        start = k_Pos + 1;
    }
    return parts;
}

auto IsValidReverseDnsIdentifier(std::string_view value) -> bool
{
    if (value.empty() || value.size() > 150)
    {
        return false;
    }
    const auto k_Parts = SplitString(value, '.');
    if (k_Parts.size() < 2)
    {
        return false;
    }
    for (const std::string_view k_Seg : k_Parts)
    {
        if (k_Seg.empty())
        {
            return false;
        }
        const unsigned char k_First = static_cast<unsigned char>(k_Seg.front());
        if (!std::isalpha(k_First))
        {
            return false;
        }
        for (const char k_Ch : k_Seg)
        {
            const auto k_Uch = static_cast<unsigned char>(k_Ch);
            if (!std::isalnum(k_Uch) && k_Ch != '_')
            {
                return false;
            }
        }
        if (Contains(k_JavaKeywords, k_Seg))
        {
            return false;
        }
    }
    return true;
}

auto IsSafeLibraryName(std::string_view name) -> bool
{
    if (name.empty() || name.size() > 64)
    {
        return false;
    }
    const unsigned char k_First = static_cast<unsigned char>(name.front());
    if (!std::isalpha(k_First))
    {
        return false;
    }
    for (const char k_Ch : name)
    {
        const auto k_Uch = static_cast<unsigned char>(k_Ch);
        if (!std::isalnum(k_Uch) && k_Ch != '_')
        {
            return false;
        }
    }
    return true;
}

auto IsAbsoluteOrLocalPath(std::string_view path) -> bool
{
    if (path.empty())
    {
        return false;
    }
    if (path.front() == '/' || path.front() == '\\' || path.starts_with("~/") || path.starts_with("~\\"))
    {
        return true;
    }
    if (path.size() >= 2 && std::isalpha(static_cast<unsigned char>(path[0])) && path[1] == ':')
    {
        return true;
    }
    return false;
}

auto HasParentTraversal(std::string_view path) -> bool
{
    size_t start = 0;
    while (start <= path.size())
    {
        const size_t k_Pos = path.find_first_of("/\\", start);
        const std::string_view k_Seg =
            k_Pos == std::string_view::npos ? path.substr(start) : path.substr(start, k_Pos - start);
        if (k_Seg == "..")
        {
            return true;
        }
        if (k_Pos == std::string_view::npos)
        {
            break;
        }
        start = k_Pos + 1;
    }
    return false;
}

auto IsForbiddenKeyName(std::string_view key) -> bool
{
    const std::string k_Lower = ToLowerAscii(key);
    for (const std::string_view k_Bad : k_ForbiddenKeys)
    {
        if (k_Lower == k_Bad)
        {
            return true;
        }
    }
    return k_Lower.find("password") != std::string::npos || k_Lower.find("secret") != std::string::npos ||
           k_Lower.find("private_key") != std::string::npos || k_Lower.find("keystore_pass") != std::string::npos;
}

void CheckForbiddenKeysRecursive(const toml::table& table, std::string_view prefix,
                                 std::vector<AndroidValidationError>& errors)
{
    for (const auto& [key, node] : table)
    {
        const std::string_view k_KeyView = key.str();
        const std::string k_FullKey =
            prefix.empty() ? std::string(k_KeyView) : std::string(prefix) + "." + std::string(k_KeyView);
        if (IsForbiddenKeyName(k_KeyView))
        {
            errors.push_back(AndroidValidationError{
                "android_forbidden_key",
                k_FullKey,
                "local toolchain paths and signing secrets are forbidden in android.toml",
            });
        }
        if (const auto* child = node.as_table())
        {
            CheckForbiddenKeysRecursive(*child, k_FullKey, errors);
        }
    }
}

void RejectUnknownKeys(const toml::table& table, std::string_view section, const std::vector<std::string_view>& allowed,
                       std::vector<AndroidValidationError>& errors)
{
    for (const auto& [key, node] : table)
    {
        (void)node;
        const std::string_view k_KeyView = key.str();
        if (IsForbiddenKeyName(k_KeyView))
        {
            continue;
        }
        if (std::find(allowed.begin(), allowed.end(), k_KeyView) == allowed.end())
        {
            const std::string k_Field =
                section.empty() ? std::string(k_KeyView) : std::string(section) + "." + std::string(k_KeyView);
            errors.push_back(AndroidValidationError{
                "android_unknown_key",
                k_Field,
                "unknown key in android.toml",
            });
        }
    }
}

auto DeriveLibraryName(std::string_view name) -> std::string
{
    std::string out;
    out.reserve(name.size());
    for (const char k_Ch : name)
    {
        const auto k_Uch = static_cast<unsigned char>(k_Ch);
        if (std::isalnum(k_Uch))
        {
            out.push_back(static_cast<char>(std::tolower(k_Uch)));
        }
        else if (!out.empty() && out.back() != '_')
        {
            out.push_back('_');
        }
    }
    while (!out.empty() && out.back() == '_')
    {
        out.pop_back();
    }
    if (out.empty() || !std::isalpha(static_cast<unsigned char>(out.front())))
    {
        out = "agni_app";
    }
    return out;
}

auto PackageToPath(std::string_view pkg) -> std::string
{
    std::string out(pkg);
    std::replace(out.begin(), out.end(), '.', '/');
    return out;
}

auto ReadOptionalString(const toml::table& tbl, std::string_view key, std::string_view fieldName,
                        std::vector<AndroidValidationError>& errors) -> std::optional<std::string>
{
    const auto* node = tbl.get(key);
    if (!node)
    {
        return std::nullopt;
    }
    const auto* str = node->as_string();
    if (!str)
    {
        errors.push_back({"android_invalid_type", std::string(fieldName), "expected string"});
        return std::nullopt;
    }
    return str->get();
}

auto ReadOptionalInt(const toml::table& tbl, std::string_view key, std::string_view fieldName,
                     std::vector<AndroidValidationError>& errors) -> std::optional<int64_t>
{
    const auto* node = tbl.get(key);
    if (!node)
    {
        return std::nullopt;
    }
    const auto* integer = node->as_integer();
    if (!integer)
    {
        errors.push_back({"android_invalid_type", std::string(fieldName), "expected integer"});
        return std::nullopt;
    }
    return integer->get();
}

auto ValidateRelativePath(std::string_view path, std::string_view fieldName,
                          std::vector<AndroidValidationError>& errors) -> void
{
    if (path.empty())
    {
        errors.push_back({"android_invalid_path", std::string(fieldName), "path must not be empty"});
        return;
    }
    if (IsAbsoluteOrLocalPath(path))
    {
        errors.push_back({"android_local_path_forbidden", std::string(fieldName),
                          "absolute or home-relative local paths are forbidden in android.toml"});
        return;
    }
    if (HasParentTraversal(path))
    {
        errors.push_back({"android_invalid_path", std::string(fieldName),
                          "parent traversal ('..') is forbidden in android.toml paths"});
    }
}

auto ErrorsToJson(const std::vector<AndroidValidationError>& errors) -> Agni::Protocol::Json
{
    using Agni::Protocol::Json;
    auto arr = Json::Array();
    for (const auto& err : errors)
    {
        auto obj = Json::Object();
        obj.Set("code", Json::String(err.m_Code));
        obj.Set("field", Json::String(err.m_Field));
        obj.Set("message", Json::String(err.m_Message));
        arr.Push(std::move(obj));
    }
    return arr;
}

auto DescriptorToJson(const AndroidDescriptor& desc) -> Agni::Protocol::Json
{
    using Agni::Protocol::Json;
    auto obj = Json::Object();
    obj.Set("app_id", Json::String(desc.m_AppId));
    obj.Set("namespace", Json::String(desc.m_Namespace));
    obj.Set("name", Json::String(desc.m_Name));
    obj.Set("library_name", Json::String(desc.m_LibraryName));
    obj.Set("version_code", Json::Number(desc.m_VersionCode));
    obj.Set("version_name", Json::String(desc.m_VersionName));
    obj.Set("min_sdk", Json::Number(desc.m_MinSdk));
    if (desc.m_TargetSdk)
    {
        obj.Set("target_sdk", Json::Number(*desc.m_TargetSdk));
    }
    if (desc.m_CompileSdk)
    {
        obj.Set("compile_sdk", Json::Number(*desc.m_CompileSdk));
    }
    auto abis = Json::Array();
    for (const auto& abi : desc.m_Abis)
    {
        abis.Push(Json::String(abi));
    }
    obj.Set("abis", std::move(abis));
    obj.Set("host", Json::String(desc.m_Host));
    obj.Set("module_type", Json::String(desc.m_ModuleType));
    obj.Set("native_library", Json::String(desc.m_NativeLibraryPath));
    obj.Set("bindings", Json::String(desc.m_BindingsPath));
    obj.Set("launcher_activity", Json::String(desc.m_LauncherActivity));
    auto services = Json::Array();
    for (const auto& svc : desc.m_EnabledServices)
    {
        services.Push(Json::String(svc));
    }
    obj.Set("enabled_services", std::move(services));
    if (!desc.m_TemplateId.empty())
    {
        obj.Set("template_id", Json::String(desc.m_TemplateId));
        obj.Set("template_revision", Json::String(desc.m_TemplateRevision));
    }
    return obj;
}

void PrintErrors(const std::vector<AndroidValidationError>& errors, bool jsonOutput)
{
    if (jsonOutput)
    {
        using Agni::Protocol::Json;
        auto root = Json::Object();
        root.Set("schema", Json::String(std::string(k_SchemaVersion)));
        root.Set("ok", Json::Boolean(false));
        root.Set("errors", ErrorsToJson(errors));
        std::cout << root.Dump() << '\n';
        return;
    }
    for (const auto& err : errors)
    {
        std::cerr << "error[" << err.m_Code << "]";
        if (!err.m_Field.empty())
        {
            std::cerr << " (" << err.m_Field << ")";
        }
        std::cerr << ": " << err.m_Message << '\n';
    }
}

auto SingleError(std::string code, std::string field, std::string message) -> std::vector<AndroidValidationError>
{
    return {AndroidValidationError{std::move(code), std::move(field), std::move(message)}};
}

auto GetEnvString(const char* name) -> std::string
{
    auto val = Agni::TryEnvironmentValue(name);
    if (!val || !*val)
    {
        return {};
    }
    return **val;
}

auto ExecutableName(std::string_view base) -> std::string
{
#ifdef _WIN32
    return std::string(base) + ".exe";
#else
    return std::string(base);
#endif
}

auto ScriptName(std::string_view base) -> std::string
{
#ifdef _WIN32
    return std::string(base) + ".cmd";
#else
    return std::string(base);
#endif
}

auto FindInPath(std::string_view toolName) -> Fs::path
{
    const std::string k_PathEnv = GetEnvString("PATH");
    if (k_PathEnv.empty())
    {
        return {};
    }
#ifdef _WIN32
    constexpr char k_Sep = ';';
#else
    constexpr char k_Sep = ':';
#endif
    for (const std::string_view k_Dir : SplitString(k_PathEnv, k_Sep))
    {
        if (k_Dir.empty())
        {
            continue;
        }
        std::error_code ec;
        const Fs::path k_Candidate = Fs::path(k_Dir) / std::string(toolName);
        if (Fs::is_regular_file(k_Candidate, ec))
        {
            return k_Candidate;
        }
    }
    return {};
}

auto ResolveAndroidSdkRoot(std::string_view explicitSdk) -> Fs::path
{
    std::error_code ec;
    if (!explicitSdk.empty())
    {
        return Fs::path(explicitSdk);
    }
    for (const char* envName : {"ANDROID_HOME", "ANDROID_SDK_ROOT"})
    {
        const std::string k_Val = GetEnvString(envName);
        if (!k_Val.empty() && Fs::is_directory(Fs::path(k_Val), ec))
        {
            return Fs::path(k_Val);
        }
    }
#ifdef _WIN32
    const std::string k_LocalApp = GetEnvString("LOCALAPPDATA");
    if (!k_LocalApp.empty())
    {
        const Fs::path k_Def = Fs::path(k_LocalApp) / "Android" / "Sdk";
        if (Fs::is_directory(k_Def, ec))
        {
            return k_Def;
        }
    }
#else
    const std::string k_Home = GetEnvString("HOME");
    if (!k_Home.empty())
    {
        const Fs::path k_Def = Fs::path(k_Home) / "Android" / "Sdk";
        if (Fs::is_directory(k_Def, ec))
        {
            return k_Def;
        }
    }
#endif
    return {};
}

auto ListDirNamesSorted(const Fs::path& dir) -> std::vector<std::string>
{
    std::vector<std::string> names;
    std::error_code ec;
    if (dir.empty() || !Fs::is_directory(dir, ec))
    {
        return names;
    }
    for (const auto& entry : Fs::directory_iterator(dir, ec))
    {
        if (ec)
        {
            break;
        }
        names.push_back(entry.path().filename().string());
    }
    std::sort(names.begin(), names.end());
    return names;
}

auto ResolveNdkRoot(std::string_view explicitNdk, const Fs::path& sdkRoot) -> Fs::path
{
    if (!explicitNdk.empty())
    {
        return Fs::path(explicitNdk);
    }
    const std::string k_Env = GetEnvString("AGNI_ANDROID_NDK");
    if (!k_Env.empty())
    {
        return Fs::path(k_Env);
    }
    const std::string k_NdkHome = GetEnvString("ANDROID_NDK_HOME");
    if (!k_NdkHome.empty())
    {
        return Fs::path(k_NdkHome);
    }
    if (!sdkRoot.empty())
    {
        const Fs::path k_NdkParent = sdkRoot / "ndk";
        const auto k_Revs = ListDirNamesSorted(k_NdkParent);
        if (!k_Revs.empty())
        {
            return k_NdkParent / k_Revs.back();
        }
    }
    return {};
}

auto ReadNdkRevision(const Fs::path& ndkRoot) -> std::string
{
    if (ndkRoot.empty())
    {
        return {};
    }
    auto text = Agni::TryReadWholeFile(ndkRoot / "source.properties", 65536);
    if (!text)
    {
        return {};
    }
    std::istringstream iss(*text);
    std::string line;
    while (std::getline(iss, line))
    {
        const std::string_view k_Trim = TrimWhitespace(line);
        if (k_Trim.starts_with("Pkg.Revision"))
        {
            const auto k_Eq = k_Trim.find('=');
            if (k_Eq != std::string_view::npos)
            {
                return std::string(TrimWhitespace(k_Trim.substr(k_Eq + 1)));
            }
        }
    }
    return {};
}

auto FindNdkLlvmBin(const Fs::path& ndkRoot) -> Fs::path
{
    if (ndkRoot.empty())
    {
        return {};
    }
    const Fs::path k_Prebuilt = ndkRoot / "toolchains" / "llvm" / "prebuilt";
    std::error_code ec;
    if (!Fs::is_directory(k_Prebuilt, ec))
    {
        return {};
    }
#ifdef _WIN32
    constexpr std::string_view k_Preferred = "windows-x86_64";
#elif defined(__APPLE__)
    constexpr std::string_view k_Preferred = "darwin-x86_64";
#else
    constexpr std::string_view k_Preferred = "linux-x86_64";
#endif
    Fs::path bin = k_Prebuilt / k_Preferred / "bin";
    if (Fs::is_directory(bin, ec))
    {
        return bin;
    }
    const auto k_Hosts = ListDirNamesSorted(k_Prebuilt);
    if (!k_Hosts.empty())
    {
        const Fs::path k_Fallback = k_Prebuilt / k_Hosts.front() / "bin";
        if (Fs::is_directory(k_Fallback, ec))
        {
            return k_Fallback;
        }
    }
    return {};
}

auto ResolveAdbPath(const Fs::path& sdkRoot) -> Fs::path
{
    std::error_code ec;
    if (!sdkRoot.empty())
    {
        const Fs::path k_Adb = sdkRoot / "platform-tools" / ExecutableName("adb");
        if (Fs::is_regular_file(k_Adb, ec))
        {
            return k_Adb;
        }
    }
    return FindInPath(ExecutableName("adb"));
}

auto ResolveJavaPath() -> Fs::path
{
    std::error_code ec;
    const std::string k_JavaHome = GetEnvString("JAVA_HOME");
    if (!k_JavaHome.empty())
    {
        const Fs::path k_Java = Fs::path(k_JavaHome) / "bin" / ExecutableName("java");
        if (Fs::is_regular_file(k_Java, ec))
        {
            return k_Java;
        }
    }
#ifdef _WIN32
    Fs::path jbr = Fs::path("C:/Program Files/Android/Android Studio/jbr/bin/java.exe");
    if (Fs::is_regular_file(jbr, ec))
    {
        return jbr;
    }
    Fs::path jdk21 = Fs::path("C:/Program Files/Java/graalvm-jdk21/bin/java.exe");
    if (Fs::is_regular_file(jdk21, ec))
    {
        return jdk21;
    }
#endif
    return FindInPath(ExecutableName("java"));
}

auto ResolveGradleExecutable(const Fs::path& projectRoot) -> Fs::path
{
    std::error_code ec;
#ifdef _WIN32
    Fs::path wrapper = projectRoot / "gradlew.bat";
#else
    Fs::path wrapper = projectRoot / "gradlew";
#endif
    if (!projectRoot.empty() && Fs::is_regular_file(wrapper, ec))
    {
        return wrapper;
    }
#ifdef _WIN32
    Fs::path cmd = FindInPath("gradle.bat");
    if (!cmd.empty())
    {
        return cmd;
    }
#endif
    return FindInPath("gradle");
}

struct DeviceEntry
{
    std::string m_Serial;
    std::string m_RawState;
    std::string m_State; // "authorized" | "offline" | "unauthorized" | other
    std::string m_Model;
    std::string m_Product;
    std::vector<std::string> m_Abis;
    std::optional<int64_t> m_ApiLevel;
    std::optional<int64_t> m_PageSize;
    std::string m_ProbeError;
};

auto ParseAdbDevicesOutput(std::string_view output) -> std::vector<DeviceEntry>
{
    std::vector<DeviceEntry> devices;
    std::istringstream iss{std::string(output)};
    std::string line;
    while (std::getline(iss, line))
    {
        const std::string_view k_Trim = TrimWhitespace(line);
        if (k_Trim.empty() || k_Trim.starts_with("List of devices") || k_Trim.starts_with("* daemon"))
        {
            continue;
        }
        std::istringstream lineStream{std::string(k_Trim)};
        std::string serial;
        std::string rawState;
        if (!(lineStream >> serial >> rawState))
        {
            continue;
        }
        DeviceEntry entry;
        entry.m_Serial = serial;
        entry.m_RawState = rawState;
        if (rawState == "device")
        {
            entry.m_State = "authorized";
        }
        else if (rawState == "offline")
        {
            entry.m_State = "offline";
        }
        else if (rawState == "unauthorized")
        {
            entry.m_State = "unauthorized";
        }
        else
        {
            entry.m_State = rawState;
        }
        std::string token;
        while (lineStream >> token)
        {
            if (token.starts_with("model:"))
            {
                entry.m_Model = token.substr(6);
            }
            else if (token.starts_with("product:"))
            {
                entry.m_Product = token.substr(8);
            }
        }
        devices.push_back(std::move(entry));
    }
    return devices;
}

auto ParsePositiveInt(std::string_view text) -> std::optional<int64_t>
{
    const std::string_view k_Trim = TrimWhitespace(text);
    if (k_Trim.empty())
    {
        return std::nullopt;
    }
    int64_t val = 0;
    for (const char k_Ch : k_Trim)
    {
        const auto k_Uch = static_cast<unsigned char>(k_Ch);
        if (!std::isdigit(k_Uch))
        {
            return std::nullopt;
        }
        val = val * 10 + static_cast<int64_t>(k_Uch - '0');
    }
    return val;
}

void ProbeAuthorizedDevice(const Fs::path& adbPath, DeviceEntry& device)
{
    if (device.m_State != "authorized" || adbPath.empty())
    {
        return;
    }
    const std::string k_Adb = adbPath.string();
    auto abiRes = Agni::TryCaptureProcess({k_Adb, "-s", device.m_Serial, "shell", "getprop", "ro.product.cpu.abilist"},
                                          65536, false, 15000);
    if (!abiRes || abiRes->m_ExitCode != 0)
    {
        device.m_ProbeError = abiRes ? "getprop ro.product.cpu.abilist failed" : abiRes.error();
        return;
    }
    for (const std::string_view k_Part : SplitString(TrimWhitespace(abiRes->m_Out), ','))
    {
        const std::string_view k_Abi = TrimWhitespace(k_Part);
        if (!k_Abi.empty())
        {
            device.m_Abis.emplace_back(k_Abi);
        }
    }

    auto sdkRes = Agni::TryCaptureProcess({k_Adb, "-s", device.m_Serial, "shell", "getprop", "ro.build.version.sdk"},
                                          65536, false, 15000);
    if (!sdkRes || sdkRes->m_ExitCode != 0)
    {
        device.m_ProbeError = sdkRes ? "getprop ro.build.version.sdk failed" : sdkRes.error();
        return;
    }
    device.m_ApiLevel = ParsePositiveInt(sdkRes->m_Out);

    auto pageRes =
        Agni::TryCaptureProcess({k_Adb, "-s", device.m_Serial, "shell", "getconf", "PAGE_SIZE"}, 65536, false, 15000);
    if (pageRes && pageRes->m_ExitCode == 0)
    {
        device.m_PageSize = ParsePositiveInt(pageRes->m_Out);
    }
}

auto DeviceToJson(const DeviceEntry& device) -> Agni::Protocol::Json
{
    using Agni::Protocol::Json;
    auto obj = Json::Object();
    obj.Set("serial", Json::String(device.m_Serial));
    obj.Set("state", Json::String(device.m_State));
    obj.Set("raw_state", Json::String(device.m_RawState));
    if (!device.m_Model.empty())
    {
        obj.Set("model", Json::String(device.m_Model));
    }
    if (!device.m_Product.empty())
    {
        obj.Set("product", Json::String(device.m_Product));
    }
    auto abis = Json::Array();
    for (const auto& abi : device.m_Abis)
    {
        abis.Push(Json::String(abi));
    }
    obj.Set("abis", std::move(abis));
    if (device.m_ApiLevel)
    {
        obj.Set("api_level", Json::Number(*device.m_ApiLevel));
    }
    if (device.m_PageSize)
    {
        obj.Set("page_size", Json::Number(*device.m_PageSize));
    }
    if (!device.m_ProbeError.empty())
    {
        obj.Set("probe_error", Json::String(device.m_ProbeError));
    }
    return obj;
}

auto SelectTargetDevice(const Fs::path& adbPath, std::string_view explicitSerial, std::optional<int64_t> minSdk,
                        std::string_view requiredAbi) -> std::expected<DeviceEntry, std::vector<AndroidValidationError>>
{
    if (adbPath.empty())
    {
        return std::unexpected(SingleError("adb_missing", "adb", "adb executable not found in SDK or PATH"));
    }
    auto res = Agni::TryCaptureProcess({adbPath.string(), "devices", "-l"}, 262144, false, 15000);
    if (!res)
    {
        return std::unexpected(SingleError("adb_failed", "adb", res.error()));
    }
    if (res->m_ExitCode != 0)
    {
        return std::unexpected(
            SingleError("adb_failed", "adb", "adb devices exited with " + std::to_string(res->m_ExitCode)));
    }
    auto devices = ParseAdbDevicesOutput(res->m_Out);
    DeviceEntry selected;
    if (!explicitSerial.empty())
    {
        const auto k_It = std::find_if(devices.begin(), devices.end(),
                                       [&](const DeviceEntry& d)
                                       {
                                           return d.m_Serial == explicitSerial;
                                       });
        if (k_It == devices.end())
        {
            return std::unexpected(
                SingleError("device_not_found", "device", "device not found: " + std::string(explicitSerial)));
        }
        selected = *k_It;
    }
    else
    {
        std::vector<DeviceEntry> authorized;
        for (const auto& d : devices)
        {
            if (d.m_State == "authorized")
            {
                authorized.push_back(d);
            }
        }
        if (authorized.empty())
        {
            if (!devices.empty())
            {
                return std::unexpected(
                    SingleError("device_" + devices.front().m_State, "device",
                                "no authorized device available (first state: " + devices.front().m_State + ")"));
            }
            return std::unexpected(SingleError("device_missing", "device", "no Android devices connected"));
        }
        if (authorized.size() > 1)
        {
            return std::unexpected(
                SingleError("device_ambiguous", "device",
                            "multiple authorized devices connected; pass explicit --device <serial>"));
        }
        selected = authorized.front();
    }

    if (selected.m_State == "offline")
    {
        return std::unexpected(SingleError("device_offline", "device", "device is offline: " + selected.m_Serial));
    }
    if (selected.m_State == "unauthorized")
    {
        return std::unexpected(
            SingleError("device_unauthorized", "device",
                        "device is unauthorized (accept USB debugging prompt): " + selected.m_Serial));
    }
    if (selected.m_State != "authorized")
    {
        return std::unexpected(
            SingleError("device_unavailable", "device",
                        "device state '" + selected.m_State + "' is not authorized: " + selected.m_Serial));
    }

    ProbeAuthorizedDevice(adbPath, selected);
    if (!selected.m_ProbeError.empty())
    {
        return std::unexpected(SingleError("device_probe_failed", "device", selected.m_ProbeError));
    }
    if (minSdk && (!selected.m_ApiLevel || *selected.m_ApiLevel < *minSdk))
    {
        return std::unexpected(
            SingleError("device_api_mismatch", "api_level",
                        "device API " + (selected.m_ApiLevel ? std::to_string(*selected.m_ApiLevel) : "unknown") +
                            " is below required min_sdk " + std::to_string(*minSdk)));
    }
    if (!requiredAbi.empty() &&
        std::find(selected.m_Abis.begin(), selected.m_Abis.end(), requiredAbi) == selected.m_Abis.end())
    {
        return std::unexpected(SingleError("device_abi_mismatch", "abi",
                                           "device does not support required ABI: " + std::string(requiredAbi)));
    }
    return selected;
}

auto ParseArgValue(int argc, const char* const* argv, int& index, std::string_view flag) -> std::optional<std::string>
{
    const std::string_view k_Arg = argv[index];
    if (k_Arg == flag)
    {
        if (index + 1 >= argc)
        {
            return std::nullopt;
        }
        ++index;
        return std::string(argv[index]);
    }
    const std::string k_Prefix = std::string(flag) + "=";
    if (k_Arg.starts_with(k_Prefix))
    {
        return std::string(k_Arg.substr(k_Prefix.size()));
    }
    return std::nullopt;
}

auto HasFlagPrefix(std::string_view arg, std::string_view flag) -> bool
{
    return arg == flag || (arg.starts_with(flag) && arg.size() > flag.size() && arg[flag.size()] == '=');
}

auto ReadInstalledVersionCode(std::string_view dumpsysText) -> std::optional<int64_t>
{
    std::istringstream iss{std::string(dumpsysText)};
    std::string line;
    while (std::getline(iss, line))
    {
        const auto k_Pos = line.find("versionCode=");
        if (k_Pos != std::string::npos)
        {
            const std::string_view k_Rest = std::string_view(line).substr(k_Pos + 12);
            size_t end = 0;
            while (end < k_Rest.size() && std::isdigit(static_cast<unsigned char>(k_Rest[end])))
            {
                ++end;
            }
            if (end > 0)
            {
                return ParsePositiveInt(k_Rest.substr(0, end));
            }
        }
    }
    return std::nullopt;
}

auto FindBuiltArtifact(const Fs::path& projectRoot, std::string_view variant, std::string_view kind) -> Fs::path
{
    std::error_code ec;
    std::vector<Fs::path> candidates;
    if (kind == "apk")
    {
        candidates.push_back(projectRoot / "app" / "build" / "outputs" / "apk" / variant /
                             ("app-" + std::string(variant) + ".apk"));
        candidates.push_back(projectRoot / "app" / "build" / "outputs" / "apk" / variant /
                             ("app-" + std::string(variant) + "-unsigned.apk"));
    }
    else if (kind == "aab")
    {
        candidates.push_back(projectRoot / "app" / "build" / "outputs" / "bundle" / variant /
                             ("app-" + std::string(variant) + ".aab"));
    }
    else if (kind == "aar")
    {
        candidates.push_back(projectRoot / "build" / "outputs" / "aar" /
                             (projectRoot.filename().string() + "-" + std::string(variant) + ".aar"));
        candidates.push_back(projectRoot / "library" / "build" / "outputs" / "aar" /
                             ("library-" + std::string(variant) + ".aar"));
    }
    for (const auto& cand : candidates)
    {
        if (Fs::is_regular_file(cand, ec))
        {
            return cand;
        }
    }
    return {};
}

auto GenerateRunId() -> std::string
{
    const auto k_Now = std::chrono::system_clock::now().time_since_epoch();
    const auto k_Micros = std::chrono::duration_cast<std::chrono::microseconds>(k_Now).count();
    const std::string k_Seed = "agni-run-" + std::to_string(k_Micros);
    const std::string k_Hash = Agni::Fingerprint(k_Seed);
    return k_Hash.substr(0, 16);
}

auto LoadExpectedTests(const Fs::path& path)
    -> std::expected<std::vector<std::string>, std::vector<AndroidValidationError>>
{
    auto text = Agni::TryReadWholeFile(path, size_t{4} * 1024 * 1024);
    if (!text)
    {
        return std::unexpected(SingleError("expected_tests_unreadable", "expected_tests", text.error()));
    }
    std::vector<std::string> tests;
    std::set<std::string> seen;
    std::istringstream iss(*text);
    std::string line;
    while (std::getline(iss, line))
    {
        const std::string_view k_Trim = TrimWhitespace(line);
        if (k_Trim.empty() || k_Trim.starts_with('#'))
        {
            continue;
        }
        std::string id(k_Trim);
        if (!seen.insert(id).second)
        {
            return std::unexpected(
                SingleError("expected_tests_duplicate", "expected_tests", "duplicate expected test ID: " + id));
        }
        tests.push_back(std::move(id));
    }
    return tests;
}

struct ParsedInstrumentStream
{
    std::map<std::string, int64_t> m_StatusByTest;
    std::vector<std::string> m_DuplicateTests;
    std::vector<std::string> m_Passed;
    std::vector<std::string> m_Failed;
    std::vector<std::string> m_Skipped;
    std::vector<std::string> m_ExecutedOrder;
    bool m_EndRecordSeen = false;
    std::optional<int64_t> m_InstrumentationCode;
    std::string m_RunIdEcho;
};

auto ParseInstrumentOutput(std::string_view output) -> ParsedInstrumentStream
{
    ParsedInstrumentStream parsed;
    std::istringstream iss{std::string(output)};
    std::string line;
    std::string curClass;
    std::string curTest;
    std::set<std::string> finished;

    while (std::getline(iss, line))
    {
        if (!line.empty() && line.back() == '\r')
        {
            line.pop_back();
        }
        const std::string_view k_Line = line;
        if (k_Line.starts_with("INSTRUMENTATION_STATUS: class="))
        {
            curClass = std::string(k_Line.substr(30));
        }
        else if (k_Line.starts_with("INSTRUMENTATION_STATUS: test="))
        {
            curTest = std::string(k_Line.substr(29));
        }
        else if (k_Line.starts_with("INSTRUMENTATION_STATUS: agni_run_id="))
        {
            parsed.m_RunIdEcho = std::string(k_Line.substr(36));
        }
        else if (k_Line.starts_with("INSTRUMENTATION_STATUS_CODE: "))
        {
            const std::string_view k_CodeStr = TrimWhitespace(k_Line.substr(29));
            int64_t code = 0;
            bool neg = false;
            size_t pos = 0;
            if (!k_CodeStr.empty() && k_CodeStr[0] == '-')
            {
                neg = true;
                pos = 1;
            }
            bool valid = pos < k_CodeStr.size();
            for (; pos < k_CodeStr.size(); ++pos)
            {
                if (!std::isdigit(static_cast<unsigned char>(k_CodeStr[pos])))
                {
                    valid = false;
                    break;
                }
                code = code * 10 + (k_CodeStr[pos] - '0');
            }
            if (neg)
            {
                code = -code;
            }
            if (valid && code != 1 && !curClass.empty() && !curTest.empty())
            {
                std::string id = curClass;
                id.push_back('#');
                id.append(curTest);
                if (!finished.insert(id).second)
                {
                    parsed.m_DuplicateTests.push_back(id);
                }
                else
                {
                    parsed.m_ExecutedOrder.push_back(id);
                    parsed.m_StatusByTest[id] = code;
                    if (code == 0)
                    {
                        parsed.m_Passed.push_back(id);
                    }
                    else if (code == -3 || code == -4)
                    {
                        parsed.m_Skipped.push_back(id);
                    }
                    else
                    {
                        parsed.m_Failed.push_back(id);
                    }
                }
                curClass.clear();
                curTest.clear();
            }
        }
        else if (k_Line.starts_with("INSTRUMENTATION_CODE: "))
        {
            const std::string_view k_CodeStr = TrimWhitespace(k_Line.substr(22));
            int64_t code = 0;
            bool neg = false;
            size_t pos = 0;
            if (!k_CodeStr.empty() && k_CodeStr[0] == '-')
            {
                neg = true;
                pos = 1;
            }
            bool valid = pos < k_CodeStr.size();
            for (; pos < k_CodeStr.size(); ++pos)
            {
                if (!std::isdigit(static_cast<unsigned char>(k_CodeStr[pos])))
                {
                    valid = false;
                    break;
                }
                code = code * 10 + (k_CodeStr[pos] - '0');
            }
            if (valid)
            {
                parsed.m_EndRecordSeen = true;
                parsed.m_InstrumentationCode = neg ? -code : code;
            }
        }
    }
    return parsed;
}

auto ParseXmlTestIds(std::string_view xml) -> std::vector<std::pair<std::string, bool>>
{
    std::vector<std::pair<std::string, bool>> results;
    size_t pos = 0;
    while ((pos = xml.find("<testcase", pos)) != std::string_view::npos)
    {
        const size_t k_End = xml.find('>', pos);
        if (k_End == std::string_view::npos)
        {
            break;
        }
        const std::string_view k_Tag = xml.substr(pos, k_End - pos + 1);
        const auto k_ExtractAttr = [&](std::string_view attrName) -> std::string
        {
            const std::string k_Needle = std::string(attrName) + "=\"";
            const size_t k_A = k_Tag.find(k_Needle);
            if (k_A == std::string_view::npos)
            {
                return {};
            }
            const size_t k_Start = k_A + k_Needle.size();
            const size_t k_Close = k_Tag.find('"', k_Start);
            if (k_Close == std::string_view::npos)
            {
                return {};
            }
            return std::string(k_Tag.substr(k_Start, k_Close - k_Start));
        };
        const std::string k_Class = k_ExtractAttr("classname");
        const std::string k_Name = k_ExtractAttr("name");
        bool failed = false;
        if (!k_Tag.ends_with("/>"))
        {
            const size_t k_CloseTag = xml.find("</testcase>", k_End);
            if (k_CloseTag != std::string_view::npos)
            {
                const std::string_view k_Body = xml.substr(k_End + 1, k_CloseTag - (k_End + 1));
                failed = k_Body.find("<failure") != std::string_view::npos ||
                         k_Body.find("<error") != std::string_view::npos;
                pos = k_CloseTag + 11;
            }
            else
            {
                pos = k_End + 1;
            }
        }
        else
        {
            pos = k_End + 1;
        }
        if (!k_Class.empty() && !k_Name.empty())
        {
            std::string fullId = k_Class;
            fullId.push_back('#');
            fullId.append(k_Name);
            results.emplace_back(std::move(fullId), failed);
        }
    }
    return results;
}

auto ComputeUnifiedDiff(std::string_view relPath, std::string_view oldText, std::string_view newText) -> std::string
{
    std::ostringstream oss;
    oss << "--- a/" << relPath << '\n';
    oss << "+++ b/" << relPath << '\n';
    const auto k_OldLines = SplitString(oldText, '\n');
    const auto k_NewLines = SplitString(newText, '\n');
    const size_t k_Max = std::max(k_OldLines.size(), k_NewLines.size());
    for (size_t i = 0; i < k_Max; ++i)
    {
        const bool k_HasOld = i < k_OldLines.size();
        const bool k_HasNew = i < k_NewLines.size();
        if (k_HasOld && k_HasNew && k_OldLines[i] == k_NewLines[i])
        {
            continue;
        }
        if (k_HasOld)
        {
            oss << '-' << k_OldLines[i] << '\n';
        }
        if (k_HasNew)
        {
            oss << '+' << k_NewLines[i] << '\n';
        }
    }
    return oss.str();
}

auto IsHostKotlinFile(std::string_view relPath) -> bool
{
    return relPath.ends_with(".kt") || relPath.ends_with(".kts");
}

struct TemplateFile
{
    std::string m_RelPath;
    std::string m_Content;
    bool m_IsHostEditable = false;
};

struct TemplateOptions
{
    std::string m_AppId = "dev.agni.sample";
    std::string m_Namespace;
    std::string m_Name = "AgniApp";
    std::string m_Host = "kotlin";
    std::string m_ModuleType = "app";
    int64_t m_MinSdk = 28;
    std::vector<std::string> m_Abis = {"arm64-v8a", "x86_64"};
};

auto BuildTemplateFiles(const TemplateOptions& opts) -> std::vector<TemplateFile>
{
    const std::string k_Namespace = opts.m_Namespace.empty() ? opts.m_AppId : opts.m_Namespace;
    const std::string k_LibName = DeriveLibraryName(opts.m_Name);
    const std::string k_PkgPath = PackageToPath(k_Namespace);
    const bool k_IsLib = opts.m_ModuleType == "library";
    const std::string k_Mod = k_IsLib ? "library" : "app";

    std::string abisToml = "[";
    for (size_t i = 0; i < opts.m_Abis.size(); ++i)
    {
        if (i > 0)
        {
            abisToml += ", ";
        }
        abisToml += "\"" + opts.m_Abis[i] + "\"";
    }
    abisToml += ']';

    std::string androidToml;
    androidToml += "app_id = \"" + opts.m_AppId + "\"\n";
    androidToml += "namespace = \"" + k_Namespace + "\"\n";
    androidToml += "name = \"" + opts.m_Name + "\"\n";
    androidToml += "library_name = \"" + k_LibName + "\"\n";
    androidToml += "version_code = 1\n";
    androidToml += "version_name = \"0.1.0\"\n";
    androidToml += "min_sdk = " + std::to_string(opts.m_MinSdk) + "\n";
    androidToml += "target_sdk = 35\n";
    androidToml += "compile_sdk = 35\n";
    androidToml += "abis = " + abisToml + "\n";
    androidToml += "host = \"" + opts.m_Host + "\"\n";
    androidToml += "module_type = \"" + opts.m_ModuleType + "\"\n";
    androidToml += "native_library = \"src/lib.agni\"\n";
    androidToml += "bindings = \"bindings.json\"\n";
    androidToml += "enabled_services = []\n\n";
    androidToml += "[template]\n";
    androidToml += "id = \"" + std::string(k_TemplateId) + "\"\n";
    androidToml += "revision = \"" + std::string(k_TemplateRevision) + "\"\n";

    std::string agniToml;
    agniToml += "[package]\n";
    agniToml += "name = \"" + k_LibName + "\"\n";
    agniToml += "version = \"0.1.0\"\n";
    agniToml += "edition = \"2026\"\n";

    const std::string k_LibAgni = "module " + k_LibName +
                                  ";\n\n"
                                  "// Checked integer total: returns 0 on ok, 1 on negative, 2 on overflow.\n"
                                  "export C fn ks_total(quantity: i64, price_cents: i64, out_total: i64*): i32 {\n"
                                  "    if (quantity < 0 || price_cents < 0) {\n"
                                  "        return 1;\n"
                                  "    }\n"
                                  "    if (quantity > 0 && price_cents > 9223372036854775807 / quantity) {\n"
                                  "        return 2;\n"
                                  "    }\n"
                                  "    unsafe {\n"
                                  "        *out_total = quantity *% price_cents;\n"
                                  "    }\n"
                                  "    return 0;\n"
                                  "}\n";

    const std::string k_BindingsJson = "{\n"
                                       "  \"schema\": 1,\n"
                                       "  \"library\": \"" +
                                       k_LibName +
                                       "\",\n"
                                       "  \"class\": \"" +
                                       k_Namespace +
                                       ".AgniNative\",\n"
                                       "  \"namespace\": \"" +
                                       k_Namespace +
                                       "\",\n"
                                       "  \"application_id\": \"" +
                                       opts.m_AppId +
                                       "\",\n"
                                       "  \"emit_on_unload\": false,\n"
                                       "  \"methods\": [\n"
                                       "    {\n"
                                       "      \"name\": \"nativeTotal\",\n"
                                       "      \"descriptor\": \"(JJ)J\",\n"
                                       "      \"c_export\": \"ks_total\",\n"
                                       "      \"adapter\": \"scalar_checked\",\n"
                                       "      \"is_static\": false,\n"
                                       "      \"parameters\": [\n"
                                       "        {\"name\": \"quantity\", \"role\": \"scalar\"},\n"
                                       "        {\"name\": \"priceCents\", \"role\": \"scalar\"}\n"
                                       "      ]\n"
                                       "    }\n"
                                       "  ]\n"
                                       "}\n";

    const std::string k_SettingsGradle = "pluginManagement {\n"
                                         "    repositories {\n"
                                         "        google()\n"
                                         "        mavenCentral()\n"
                                         "        gradlePluginPortal()\n"
                                         "    }\n"
                                         "}\n\n"
                                         "dependencyResolutionManagement {\n"
                                         "    repositoriesMode.set(RepositoriesMode.FAIL_ON_PROJECT_REPOS)\n"
                                         "    repositories {\n"
                                         "        google()\n"
                                         "        mavenCentral()\n"
                                         "    }\n"
                                         "}\n\n"
                                         "rootProject.name = \"" +
                                         opts.m_Name +
                                         "\"\n"
                                         "include(\":" +
                                         k_Mod + "\")\n";

    const std::string k_RootGradle = "plugins {\n"
                                     "    id(\"com.android." +
                                     std::string(k_IsLib ? "library" : "application") +
                                     "\") version \"8.7.3\" apply false\n"
                                     "    id(\"org.jetbrains.kotlin.android\") version \"2.0.21\" apply false\n"
                                     "    id(\"dev.agni.android\") version \"0.1.0\" apply false\n"
                                     "}\n";

    const std::string k_GradleProps = "org.gradle.jvmargs=-Xmx2g -Dfile.encoding=UTF-8\n"
                                      "org.gradle.configuration-cache=true\n"
                                      "org.gradle.caching=true\n"
                                      "android.useAndroidX=true\n"
                                      "kotlin.code.style=official\n";

    const std::string k_ModuleGradle =
        "plugins {\n"
        "    id(\"com.android." +
        std::string(k_IsLib ? "library" : "application") +
        "\")\n"
        "    id(\"org.jetbrains.kotlin.android\")\n"
        "    id(\"dev.agni.android\")\n"
        "}\n\n"
        "android {\n"
        "    namespace = \"" +
        k_Namespace +
        "\"\n"
        "    compileSdk = 35\n"
        "    defaultConfig {\n" +
        (k_IsLib ? std::string() : "        applicationId = \"" + opts.m_AppId + "\"\n") +
        "        minSdk = " + std::to_string(opts.m_MinSdk) + "\n" +
        (k_IsLib ? std::string()
                 : "        targetSdk = 35\n        versionCode = 1\n        versionName = \"0.1.0\"\n") +
        "    }\n"
        "    compileOptions {\n"
        "        sourceCompatibility = JavaVersion.VERSION_17\n"
        "        targetCompatibility = JavaVersion.VERSION_17\n"
        "    }\n"
        "    kotlinOptions {\n"
        "        jvmTarget = \"17\"\n"
        "    }\n"
        "}\n\n"
        "agniAndroid {\n"
        "    descriptor.set(rootProject.layout.projectDirectory.file(\"android.toml\"))\n"
        "}\n";

    const std::string k_Manifest =
        k_IsLib ? "<manifest xmlns:android=\"http://schemas.android.com/apk/res/android\" />\n"
                : "<manifest xmlns:android=\"http://schemas.android.com/apk/res/android\">\n"
                  "    <application android:label=\"" +
                      opts.m_Name +
                      "\" android:allowBackup=\"false\">\n"
                      "        <activity android:name=\".MainActivity\" android:exported=\"true\">\n"
                      "            <intent-filter>\n"
                      "                <action android:name=\"android.intent.action.MAIN\" />\n"
                      "                <category android:name=\"android.intent.category.LAUNCHER\" />\n"
                      "            </intent-filter>\n"
                      "        </activity>\n"
                      "    </application>\n"
                      "</manifest>\n";

    const std::string k_HostKtPath =
        k_Mod + "/src/main/kotlin/" + k_PkgPath + (k_IsLib ? "/AgniLibrary.kt" : "/MainActivity.kt");
    const std::string k_HostKt = k_IsLib
                                     ? "package " + k_Namespace +
                                           "\n\n"
                                           "object AgniLibrary {\n"
                                           "    fun computeTotal(quantity: Long, priceCents: Long): Long {\n"
                                           "        val out = LongArray(1)\n"
                                           "        val status = AgniNative.total(quantity, priceCents, out)\n"
                                           "        check(status == 0) { \"agni_total failed with status=$status\" }\n"
                                           "        return out[0]\n"
                                           "    }\n"
                                           "}\n"
                                     : "package " + k_Namespace +
                                           "\n\n"
                                           "import android.app.Activity\n"
                                           "import android.os.Bundle\n"
                                           "import android.widget.TextView\n\n"
                                           "class MainActivity : Activity() {\n"
                                           "    override fun onCreate(savedInstanceState: Bundle?) {\n"
                                           "        super.onCreate(savedInstanceState)\n"
                                           "        val label = TextView(this)\n"
                                           "        label.text = \"" +
                                           opts.m_Name + " (Agni Android " + opts.m_Host +
                                           ")\"\n"
                                           "        setContentView(label)\n"
                                           "    }\n"
                                           "}\n";

    return {
        {"android.toml", std::move(androidToml), false},
        {"agni.toml", std::move(agniToml), false},
        {"src/lib.agni", k_LibAgni, true},
        {"bindings.json", k_BindingsJson, false},
        {"settings.gradle.kts", k_SettingsGradle, true},
        {"build.gradle.kts", k_RootGradle, true},
        {"gradle.properties", k_GradleProps, false},
        {k_Mod + "/build.gradle.kts", k_ModuleGradle, true},
        {k_Mod + "/src/main/AndroidManifest.xml", k_Manifest, false},
        {k_HostKtPath, k_HostKt, true},
    };
}

auto LoadTemplateMetadata(const Fs::path& destDir) -> std::map<std::string, std::string>
{
    std::map<std::string, std::string> digests;
    auto text = Agni::TryReadWholeFile(destDir / ".agni-template.json", 262144);
    if (!text)
    {
        return digests;
    }
    auto parsed = Agni::Protocol::TryParseJson(*text);
    if (!parsed.m_Value || !parsed.m_Value->IsObject())
    {
        return digests;
    }
    const auto* filesObj = parsed.m_Value->Get("files");
    if (!filesObj || !filesObj->IsObject())
    {
        return digests;
    }
    for (const auto& member : filesObj->Members())
    {
        if (member.second.IsString())
        {
            digests[member.first] = member.second.Text();
        }
    }
    return digests;
}

auto BuildTemplateMetadataJson(const TemplateOptions& opts, const std::map<std::string, std::string>& digests)
    -> std::string
{
    using Agni::Protocol::Json;
    auto root = Json::Object();
    root.Set("schema", Json::String(std::string(k_SchemaVersion)));
    root.Set("template_id", Json::String(std::string(k_TemplateId)));
    root.Set("template_revision", Json::String(std::string(k_TemplateRevision)));
    root.Set("host", Json::String(opts.m_Host));
    root.Set("module_type", Json::String(opts.m_ModuleType));
    root.Set("app_id", Json::String(opts.m_AppId));
    auto files = Json::Object();
    for (const auto& entry : digests)
    {
        files.Set(entry.first, Json::String(entry.second));
    }
    root.Set("files", std::move(files));
    return root.Dump() + "\n";
}

auto HandleValidateManifest(int argc, const char* const* argv) -> int
{
    Fs::path manifestPath = "android.toml";
    bool jsonOutput = false;
    bool checkAuthority = false;
    for (int i = 0; i < argc; ++i)
    {
        const std::string_view k_Arg = argv[i];
        if (k_Arg == "--format" && i + 1 < argc)
        {
            jsonOutput = (std::string_view(argv[++i]) == "json");
        }
        else if (k_Arg == "--format=json")
        {
            jsonOutput = true;
        }
        else if (k_Arg == "--check-authority")
        {
            checkAuthority = true;
        }
        else if (HasFlagPrefix(k_Arg, "--path"))
        {
            if (auto val = ParseArgValue(argc, argv, i, "--path"))
            {
                manifestPath = *val;
            }
            else
            {
                PrintErrors(SingleError("cli_missing_value", "--path", "missing value for --path"), jsonOutput);
                return 2;
            }
        }
    }

    auto result = checkAuthority ? LoadAndValidateAndroidProject(
                                       manifestPath.parent_path().empty() ? Fs::path(".") : manifestPath.parent_path())
                                 : [&]() -> std::expected<AndroidDescriptor, std::vector<AndroidValidationError>>
    {
        auto text = Agni::TryReadWholeFile(manifestPath, k_MaxManifestBytes);
        if (!text)
        {
            return std::unexpected(SingleError("android_manifest_unreadable", manifestPath.string(), text.error()));
        }
        return ParseAndValidateAndroidToml(*text, manifestPath.string());
    }();

    if (!result)
    {
        PrintErrors(result.error(), jsonOutput);
        return 1;
    }

    if (jsonOutput)
    {
        using Agni::Protocol::Json;
        auto root = Json::Object();
        root.Set("schema", Json::String(std::string(k_SchemaVersion)));
        root.Set("ok", Json::Boolean(true));
        root.Set("descriptor", DescriptorToJson(*result));
        std::cout << root.Dump() << '\n';
    }
    else
    {
        std::cout << "OK: " << result->m_AppId << " (" << result->m_Host << ", " << result->m_ModuleType << ")\n";
    }
    return 0;
}

auto HandleDoctor(int argc, const char* const* argv) -> int
{
    bool jsonOutput = false;
    bool requireDevice = false;
    std::string explicitSdk;
    std::string explicitNdk;
    std::string explicitRuntimePack;
    Fs::path projectRoot = ".";

    for (int i = 0; i < argc; ++i)
    {
        const std::string_view k_Arg = argv[i];
        if (k_Arg == "--format" && i + 1 < argc)
        {
            jsonOutput = (std::string_view(argv[++i]) == "json");
        }
        else if (k_Arg == "--format=json")
        {
            jsonOutput = true;
        }
        else if (k_Arg == "--require-device")
        {
            requireDevice = true;
        }
        else if (HasFlagPrefix(k_Arg, "--sdk"))
        {
            if (auto v = ParseArgValue(argc, argv, i, "--sdk"))
            {
                explicitSdk = *v;
            }
        }
        else if (HasFlagPrefix(k_Arg, "--android-ndk"))
        {
            if (auto v = ParseArgValue(argc, argv, i, "--android-ndk"))
            {
                explicitNdk = *v;
            }
        }
        else if (HasFlagPrefix(k_Arg, "--target-sdk"))
        {
            if (auto v = ParseArgValue(argc, argv, i, "--target-sdk"))
            {
                explicitRuntimePack = *v;
            }
        }
        else if (HasFlagPrefix(k_Arg, "--project"))
        {
            if (auto v = ParseArgValue(argc, argv, i, "--project"))
            {
                projectRoot = *v;
            }
        }
    }

    std::error_code ec;
    auto exePathRes = Agni::TryExecutablePath();
    const Fs::path k_CompilerPath = exePathRes ? *exePathRes : Fs::path();
    const bool k_CompilerOk = !k_CompilerPath.empty() && Fs::is_regular_file(k_CompilerPath, ec);

    const Fs::path k_SdkRoot = ResolveAndroidSdkRoot(explicitSdk);
    const bool k_SdkOk = !k_SdkRoot.empty() && Fs::is_directory(k_SdkRoot, ec);
    const auto k_BuildTools = ListDirNamesSorted(k_SdkRoot / "build-tools");
    const auto k_Platforms = ListDirNamesSorted(k_SdkRoot / "platforms");
    const Fs::path k_AdbPath = ResolveAdbPath(k_SdkRoot);
    const bool k_AdbOk = !k_AdbPath.empty() && Fs::is_regular_file(k_AdbPath, ec);

    const Fs::path k_NdkRoot = ResolveNdkRoot(explicitNdk, k_SdkRoot);
    const bool k_NdkDirOk = !k_NdkRoot.empty() && Fs::is_directory(k_NdkRoot, ec);
    const std::string k_NdkRev = ReadNdkRevision(k_NdkRoot);
    const Fs::path k_NdkLlvmBin = FindNdkLlvmBin(k_NdkRoot);
    const Fs::path k_NdkStack = k_NdkDirOk ? (k_NdkRoot / ScriptName("ndk-stack")) : Fs::path();
    const bool k_NdkStackOk = !k_NdkStack.empty() && Fs::is_regular_file(k_NdkStack, ec);
    const Fs::path k_LlvmReadelf = !k_NdkLlvmBin.empty() ? (k_NdkLlvmBin / ExecutableName("llvm-readelf")) : Fs::path();
    const bool k_LlvmReadelfOk = !k_LlvmReadelf.empty() && Fs::is_regular_file(k_LlvmReadelf, ec);
    const Fs::path k_LlvmSymbolizer =
        !k_NdkLlvmBin.empty() ? (k_NdkLlvmBin / ExecutableName("llvm-symbolizer")) : Fs::path();
    const bool k_LlvmSymOk = !k_LlvmSymbolizer.empty() && Fs::is_regular_file(k_LlvmSymbolizer, ec);
    const bool k_NdkOk = k_NdkDirOk && !k_NdkRev.empty() && !k_NdkLlvmBin.empty();

    const Fs::path k_RuntimePackRoot =
        !explicitRuntimePack.empty()
            ? Fs::path(explicitRuntimePack)
            : (!GetEnvString("AGNI_ANDROID_RUNTIME_PACK").empty()
                   ? Fs::path(GetEnvString("AGNI_ANDROID_RUNTIME_PACK"))
                   : (!k_CompilerPath.empty()
                          ? k_CompilerPath.parent_path().parent_path() / "share" / "agni" / "targets"
                          : Fs::path()));
    const bool k_Arm64PackOk = !k_RuntimePackRoot.empty() && Fs::is_directory(k_RuntimePackRoot / "android-arm64", ec);
    const bool k_X64PackOk = !k_RuntimePackRoot.empty() && Fs::is_directory(k_RuntimePackRoot / "android-x64", ec);

    const Fs::path k_JavaPath = ResolveJavaPath();
    const bool k_JavaOk = !k_JavaPath.empty() && Fs::is_regular_file(k_JavaPath, ec);
    std::string javaVersion;
    if (k_JavaOk)
    {
        auto javaRes = Agni::TryCaptureProcess({k_JavaPath.string(), "-version"}, 16384, false, 10000);
        if (javaRes)
        {
            const std::string k_Combined = javaRes->m_Err.empty() ? javaRes->m_Out : javaRes->m_Err;
            const auto k_Nl = k_Combined.find('\n');
            javaVersion =
                std::string(TrimWhitespace(k_Nl == std::string::npos ? std::string_view(k_Combined)
                                                                     : std::string_view(k_Combined).substr(0, k_Nl)));
        }
    }

    const Fs::path k_GradlePath = ResolveGradleExecutable(projectRoot);
    const bool k_GradleOk = !k_GradlePath.empty() && Fs::is_regular_file(k_GradlePath, ec);

    std::vector<DeviceEntry> devices;
    size_t authorizedCount = 0;
    size_t offlineCount = 0;
    size_t unauthorizedCount = 0;
    if (k_AdbOk)
    {
        auto devRes = Agni::TryCaptureProcess({k_AdbPath.string(), "devices", "-l"}, 131072, false, 15000);
        if (devRes && devRes->m_ExitCode == 0)
        {
            devices = ParseAdbDevicesOutput(devRes->m_Out);
            for (const auto& d : devices)
            {
                if (d.m_State == "authorized")
                {
                    ++authorizedCount;
                }
                else if (d.m_State == "offline")
                {
                    ++offlineCount;
                }
                else if (d.m_State == "unauthorized")
                {
                    ++unauthorizedCount;
                }
            }
        }
    }

    const bool k_BuildReady = k_CompilerOk && k_SdkOk && !k_BuildTools.empty() && k_NdkOk && k_JavaOk;
    const bool k_DeviceReady = authorizedCount > 0;
    const bool k_OverallOk = k_BuildReady && (!requireDevice || k_DeviceReady);

    if (jsonOutput)
    {
        using Agni::Protocol::Json;
        auto root = Json::Object();
        root.Set("schema", Json::String(std::string(k_SchemaVersion)));
        root.Set("ok", Json::Boolean(k_OverallOk));
        root.Set("build_ready", Json::Boolean(k_BuildReady));
        root.Set("device_ready", Json::Boolean(k_DeviceReady));

        auto compiler = Json::Object();
        compiler.Set("ok", Json::Boolean(k_CompilerOk));
        compiler.Set("path", Json::String(k_CompilerPath.string()));
        root.Set("compiler", std::move(compiler));

        auto sdk = Json::Object();
        sdk.Set("ok", Json::Boolean(k_SdkOk && !k_BuildTools.empty()));
        sdk.Set("path", Json::String(k_SdkRoot.string()));
        auto btArr = Json::Array();
        for (const auto& bt : k_BuildTools)
        {
            btArr.Push(Json::String(bt));
        }
        sdk.Set("build_tools", std::move(btArr));
        auto platArr = Json::Array();
        for (const auto& p : k_Platforms)
        {
            platArr.Push(Json::String(p));
        }
        sdk.Set("platforms", std::move(platArr));
        sdk.Set("adb", Json::String(k_AdbPath.string()));
        sdk.Set("adb_ok", Json::Boolean(k_AdbOk));
        root.Set("sdk", std::move(sdk));

        auto ndk = Json::Object();
        ndk.Set("ok", Json::Boolean(k_NdkOk));
        ndk.Set("path", Json::String(k_NdkRoot.string()));
        ndk.Set("revision", Json::String(k_NdkRev));
        ndk.Set("llvm_bin", Json::String(k_NdkLlvmBin.string()));
        root.Set("ndk", std::move(ndk));

        auto rt = Json::Object();
        rt.Set("root", Json::String(k_RuntimePackRoot.string()));
        rt.Set("arm64_v8a", Json::Boolean(k_Arm64PackOk));
        rt.Set("x86_64", Json::Boolean(k_X64PackOk));
        root.Set("runtime_packs", std::move(rt));

        auto jvm = Json::Object();
        jvm.Set("ok", Json::Boolean(k_JavaOk));
        jvm.Set("path", Json::String(k_JavaPath.string()));
        jvm.Set("version", Json::String(javaVersion));
        root.Set("jvm", std::move(jvm));

        auto gradle = Json::Object();
        gradle.Set("ok", Json::Boolean(k_GradleOk));
        gradle.Set("path", Json::String(k_GradlePath.string()));
        root.Set("gradle", std::move(gradle));

        auto symbols = Json::Object();
        symbols.Set("ndk_stack_ok", Json::Boolean(k_NdkStackOk));
        symbols.Set("ndk_stack", Json::String(k_NdkStack.string()));
        symbols.Set("llvm_readelf_ok", Json::Boolean(k_LlvmReadelfOk));
        symbols.Set("llvm_readelf", Json::String(k_LlvmReadelf.string()));
        symbols.Set("llvm_symbolizer_ok", Json::Boolean(k_LlvmSymOk));
        symbols.Set("llvm_symbolizer", Json::String(k_LlvmSymbolizer.string()));
        root.Set("symbols", std::move(symbols));

        auto devObj = Json::Object();
        devObj.Set("ready", Json::Boolean(k_DeviceReady));
        devObj.Set("authorized", Json::Number(static_cast<int64_t>(authorizedCount)));
        devObj.Set("offline", Json::Number(static_cast<int64_t>(offlineCount)));
        devObj.Set("unauthorized", Json::Number(static_cast<int64_t>(unauthorizedCount)));
        auto devList = Json::Array();
        for (const auto& d : devices)
        {
            devList.Push(DeviceToJson(d));
        }
        devObj.Set("list", std::move(devList));
        root.Set("devices", std::move(devObj));

        std::cout << root.Dump() << '\n';
    }
    else
    {
        std::cout << "Agni Android Doctor\n";
        std::cout << "  compiler:     " << (k_CompilerOk ? "ok" : "missing") << " (" << k_CompilerPath.string()
                  << ")\n";
        std::cout << "  sdk:          " << (k_SdkOk ? "ok" : "missing") << " (" << k_SdkRoot.string() << ")\n";
        std::cout << "  ndk:          " << (k_NdkOk ? "ok" : "missing") << " (" << k_NdkRoot.string()
                  << (k_NdkRev.empty() ? "" : " rev " + k_NdkRev) << ")\n";
        std::cout << "  runtime_pack: arm64=" << (k_Arm64PackOk ? "ok" : "missing")
                  << " x86_64=" << (k_X64PackOk ? "ok" : "missing") << '\n';
        std::cout << "  jvm:          " << (k_JavaOk ? "ok" : "missing") << " (" << javaVersion << ")\n";
        std::cout << "  gradle:       " << (k_GradleOk ? "ok" : "missing") << " (" << k_GradlePath.string() << ")\n";
        std::cout << "  symbols:      ndk-stack=" << (k_NdkStackOk ? "ok" : "missing")
                  << " llvm-symbolizer=" << (k_LlvmSymOk ? "ok" : "missing") << '\n';
        std::cout << "  devices:      authorized=" << authorizedCount << " offline=" << offlineCount
                  << " unauthorized=" << unauthorizedCount << '\n';
        std::cout << "  build_ready:  " << (k_BuildReady ? "yes" : "no") << '\n';
        std::cout << "  device_ready: " << (k_DeviceReady ? "yes" : "no (does not block builds)") << '\n';
    }
    return k_OverallOk ? 0 : 1;
}

auto HandleDevices(int argc, const char* const* argv) -> int
{
    bool jsonOutput = false;
    std::string explicitSdk;
    std::string explicitSerial;
    std::string requiredAbi;
    std::optional<int64_t> minSdk;

    for (int i = 0; i < argc; ++i)
    {
        const std::string_view k_Arg = argv[i];
        if (k_Arg == "--format" && i + 1 < argc)
        {
            jsonOutput = (std::string_view(argv[++i]) == "json");
        }
        else if (k_Arg == "--format=json")
        {
            jsonOutput = true;
        }
        else if (HasFlagPrefix(k_Arg, "--sdk"))
        {
            if (auto v = ParseArgValue(argc, argv, i, "--sdk"))
            {
                explicitSdk = *v;
            }
        }
        else if (HasFlagPrefix(k_Arg, "--device"))
        {
            if (auto v = ParseArgValue(argc, argv, i, "--device"))
            {
                explicitSerial = *v;
            }
            else
            {
                PrintErrors(SingleError("cli_missing_value", "--device", "missing serial for --device"), jsonOutput);
                return 2;
            }
        }
        else if (HasFlagPrefix(k_Arg, "--abi"))
        {
            if (auto v = ParseArgValue(argc, argv, i, "--abi"))
            {
                requiredAbi = *v;
            }
        }
        else if (HasFlagPrefix(k_Arg, "--min-sdk"))
        {
            if (auto v = ParseArgValue(argc, argv, i, "--min-sdk"))
            {
                minSdk = ParsePositiveInt(*v);
            }
        }
    }

    const Fs::path k_SdkRoot = ResolveAndroidSdkRoot(explicitSdk);
    const Fs::path k_AdbPath = ResolveAdbPath(k_SdkRoot);
    if (k_AdbPath.empty())
    {
        PrintErrors(SingleError("adb_missing", "adb", "adb executable not found"), jsonOutput);
        return 1;
    }

    if (!explicitSerial.empty() || minSdk || !requiredAbi.empty())
    {
        auto selected = SelectTargetDevice(k_AdbPath, explicitSerial, minSdk, requiredAbi);
        if (!selected)
        {
            PrintErrors(selected.error(), jsonOutput);
            return 1;
        }
        if (jsonOutput)
        {
            using Agni::Protocol::Json;
            auto root = Json::Object();
            root.Set("schema", Json::String(std::string(k_SchemaVersion)));
            root.Set("ok", Json::Boolean(true));
            root.Set("selected", DeviceToJson(*selected));
            std::cout << root.Dump() << '\n';
        }
        else
        {
            std::cout << selected->m_Serial << " " << selected->m_State;
            if (selected->m_ApiLevel)
            {
                std::cout << " api=" << *selected->m_ApiLevel;
            }
            if (selected->m_PageSize)
            {
                std::cout << " page_size=" << *selected->m_PageSize;
            }
            std::cout << '\n';
        }
        return 0;
    }

    auto res = Agni::TryCaptureProcess({k_AdbPath.string(), "devices", "-l"}, 262144, false, 15000);
    if (!res || res->m_ExitCode != 0)
    {
        PrintErrors(SingleError("adb_failed", "adb", res ? "adb devices failed" : res.error()), jsonOutput);
        return 1;
    }
    auto devices = ParseAdbDevicesOutput(res->m_Out);
    for (auto& d : devices)
    {
        ProbeAuthorizedDevice(k_AdbPath, d);
    }

    if (jsonOutput)
    {
        using Agni::Protocol::Json;
        auto root = Json::Object();
        root.Set("schema", Json::String(std::string(k_SchemaVersion)));
        root.Set("ok", Json::Boolean(true));
        auto arr = Json::Array();
        for (const auto& d : devices)
        {
            arr.Push(DeviceToJson(d));
        }
        root.Set("devices", std::move(arr));
        std::cout << root.Dump() << '\n';
    }
    else
    {
        for (const auto& d : devices)
        {
            std::cout << d.m_Serial << "\t" << d.m_State;
            if (d.m_ApiLevel)
            {
                std::cout << "\tapi=" << *d.m_ApiLevel;
            }
            if (d.m_PageSize)
            {
                std::cout << "\tpage_size=" << *d.m_PageSize;
            }
            std::cout << '\n';
        }
    }
    return 0;
}

auto JoinAbis(const std::vector<std::string>& abis) -> std::string
{
    std::string out;
    for (size_t i = 0; i < abis.size(); ++i)
    {
        if (i > 0)
        {
            out += ',';
        }
        out += abis[i];
    }
    return out;
}

auto Capitalize(std::string_view s) -> std::string
{
    std::string out(s);
    if (!out.empty())
    {
        out[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(out[0])));
    }
    return out;
}

auto HandleBuildOrPackage(int argc, const char* const* argv, bool isPackage) -> int
{
    bool jsonOutput = false;
    std::string variant = "debug";
    bool explicitRelease = false;
    bool explicitDebug = false;
    bool wantApk = false;
    bool wantAab = false;
    bool wantAar = false;
    std::string abiFilter;
    Fs::path projectRoot = ".";

    for (int i = 0; i < argc; ++i)
    {
        const std::string_view k_Arg = argv[i];
        if (k_Arg == "--format" && i + 1 < argc)
        {
            jsonOutput = (std::string_view(argv[++i]) == "json");
        }
        else if (k_Arg == "--format=json")
        {
            jsonOutput = true;
        }
        else if (k_Arg == "--release")
        {
            explicitRelease = true;
            variant = "release";
        }
        else if (k_Arg == "--debug")
        {
            explicitDebug = true;
            variant = "debug";
        }
        else if (k_Arg == "--apk")
        {
            wantApk = true;
        }
        else if (k_Arg == "--aab")
        {
            wantAab = true;
        }
        else if (k_Arg == "--aar")
        {
            wantAar = true;
        }
        else if (HasFlagPrefix(k_Arg, "--variant"))
        {
            if (auto v = ParseArgValue(argc, argv, i, "--variant"))
            {
                variant = *v;
            }
        }
        else if (HasFlagPrefix(k_Arg, "--abi"))
        {
            if (auto v = ParseArgValue(argc, argv, i, "--abi"))
            {
                abiFilter = *v;
            }
        }
        else if (HasFlagPrefix(k_Arg, "--project"))
        {
            if (auto v = ParseArgValue(argc, argv, i, "--project"))
            {
                projectRoot = *v;
            }
        }
    }

    if (explicitRelease && explicitDebug)
    {
        PrintErrors(SingleError("cli_conflicting_flags", "variant", "--debug and --release cannot be combined"),
                    jsonOutput);
        return 2;
    }
    if (variant != "debug" && variant != "release")
    {
        PrintErrors(SingleError("cli_invalid_variant", "variant", "variant must be 'debug' or 'release'"), jsonOutput);
        return 2;
    }

    auto descRes = LoadAndValidateAndroidProject(projectRoot);
    if (!descRes)
    {
        PrintErrors(descRes.error(), jsonOutput);
        return 1;
    }
    const AndroidDescriptor& desc = *descRes;

    if (isPackage)
    {
        if (!wantApk && !wantAab && !wantAar)
        {
            PrintErrors(SingleError("cli_missing_artifact_kind", "package", "specify one of --aar, --apk, or --aab"),
                        jsonOutput);
            return 2;
        }
        if (wantAar && desc.m_ModuleType == "app")
        {
            PrintErrors(
                SingleError(
                    "aar_on_app_module_forbidden", "module_type",
                    "cannot package --aar from an app-only module (set module_type = \"library\" or \"hybrid\")"),
                jsonOutput);
            return 1;
        }
    }

    std::vector<std::string> targetAbis = desc.m_Abis;
    if (variant == "release")
    {
        // Release ALWAYS includes all configured ABIs; never inherits debug single-ABI.
        if (!abiFilter.empty() && abiFilter != JoinAbis(desc.m_Abis))
        {
            PrintErrors(SingleError("release_partial_abi_forbidden", "abi",
                                    "release builds must include all configured ABIs (" + JoinAbis(desc.m_Abis) +
                                        "); cannot narrow to '" + abiFilter + "'"),
                        jsonOutput);
            return 1;
        }
    }
    else if (!abiFilter.empty())
    {
        if (std::find(desc.m_Abis.begin(), desc.m_Abis.end(), abiFilter) == desc.m_Abis.end())
        {
            PrintErrors(SingleError("invalid_abi", "abi",
                                    "requested ABI '" + abiFilter + "' is not configured in android.toml"),
                        jsonOutput);
            return 1;
        }
        targetAbis = {abiFilter};
    }

    const Fs::path k_Gradle = ResolveGradleExecutable(projectRoot);
    if (k_Gradle.empty())
    {
        PrintErrors(
            SingleError("gradle_missing", "gradle", "no gradlew wrapper in project or gradle executable on PATH"),
            jsonOutput);
        return 1;
    }

    const std::string k_CapVar = Capitalize(variant);
    std::string gradleTask;
    if (isPackage && wantAab)
    {
        gradleTask = desc.m_ModuleType == "library" ? "bundle" + k_CapVar : ":app:bundle" + k_CapVar;
    }
    else if (isPackage && wantAar)
    {
        std::error_code ec;
        if (Fs::is_directory(projectRoot / "library", ec))
        {
            gradleTask = ":library:assemble" + k_CapVar;
        }
        else if (Fs::is_directory(projectRoot / "agni-sample-lib", ec))
        {
            gradleTask = ":agni-sample-lib:assemble" + k_CapVar;
        }
        else
        {
            gradleTask = "assemble" + k_CapVar;
        }
    }
    else
    {
        gradleTask = desc.m_ModuleType == "library" ? "assemble" + k_CapVar : ":app:assemble" + k_CapVar;
    }

    const std::vector<std::string> k_Cmd = {
        k_Gradle.string(),
        "--project-dir",
        projectRoot.string(),
        gradleTask,
        "-Pagni.variant=" + variant,
        "-Pagni.abis=" + JoinAbis(targetAbis),
        "-Pagni.releaseFullAbis=" + std::string(variant == "release" ? "true" : "false"),
    };
    const std::vector<std::string> k_Unset = {"AGNI_DEBUG_ABI"};
    const std::vector<std::pair<std::string, std::string>> k_Set = {{"AGNI_DAEMON", "0"}};
    auto runRes = Agni::TryCaptureProcess(k_Cmd, size_t{2} * 1024 * 1024, false, 600000, nullptr, &k_Unset, &k_Set);
    if (!runRes)
    {
        PrintErrors(SingleError("gradle_launch_failed", "gradle", runRes.error()), jsonOutput);
        return 1;
    }
    if (jsonOutput)
    {
        using Agni::Protocol::Json;
        auto root = Json::Object();
        root.Set("schema", Json::String(std::string(k_SchemaVersion)));
        root.Set("ok", Json::Boolean(runRes->m_ExitCode == 0));
        root.Set("task", Json::String(gradleTask));
        root.Set("variant", Json::String(variant));
        auto abiArr = Json::Array();
        for (const auto& abi : targetAbis)
        {
            abiArr.Push(Json::String(abi));
        }
        root.Set("abis", std::move(abiArr));
        root.Set("exit_code", Json::Number(runRes->m_ExitCode));
        std::cout << root.Dump() << '\n';
    }
    else
    {
        std::cout << runRes->m_Out;
        std::cerr << runRes->m_Err;
    }
    return runRes->m_ExitCode == 0 ? 0 : 1;
}

auto HandleRun(int argc, const char* const* argv) -> int
{
    bool jsonOutput = false;
    std::string explicitSdk;
    std::string explicitSerial;
    std::string variant = "debug";
    Fs::path projectRoot = ".";
    Fs::path explicitApk;

    for (int i = 0; i < argc; ++i)
    {
        const std::string_view k_Arg = argv[i];
        if (k_Arg == "--format" && i + 1 < argc)
        {
            jsonOutput = (std::string_view(argv[++i]) == "json");
        }
        else if (k_Arg == "--format=json")
        {
            jsonOutput = true;
        }
        else if (HasFlagPrefix(k_Arg, "--sdk"))
        {
            if (auto v = ParseArgValue(argc, argv, i, "--sdk"))
            {
                explicitSdk = *v;
            }
        }
        else if (HasFlagPrefix(k_Arg, "--device"))
        {
            if (auto v = ParseArgValue(argc, argv, i, "--device"))
            {
                explicitSerial = *v;
            }
        }
        else if (HasFlagPrefix(k_Arg, "--variant"))
        {
            if (auto v = ParseArgValue(argc, argv, i, "--variant"))
            {
                variant = *v;
            }
        }
        else if (HasFlagPrefix(k_Arg, "--project"))
        {
            if (auto v = ParseArgValue(argc, argv, i, "--project"))
            {
                projectRoot = *v;
            }
        }
        else if (HasFlagPrefix(k_Arg, "--apk"))
        {
            if (auto v = ParseArgValue(argc, argv, i, "--apk"))
            {
                explicitApk = *v;
            }
        }
    }

    auto descRes = LoadAndValidateAndroidProject(projectRoot);
    if (!descRes)
    {
        PrintErrors(descRes.error(), jsonOutput);
        return 1;
    }
    const AndroidDescriptor& desc = *descRes;
    if (desc.m_ModuleType == "library")
    {
        PrintErrors(SingleError("run_on_library_forbidden", "module_type", "cannot run an AAR library module directly"),
                    jsonOutput);
        return 1;
    }

    const Fs::path k_SdkRoot = ResolveAndroidSdkRoot(explicitSdk);
    const Fs::path k_AdbPath = ResolveAdbPath(k_SdkRoot);
    auto devRes = SelectTargetDevice(k_AdbPath, explicitSerial, desc.m_MinSdk, {});
    if (!devRes)
    {
        PrintErrors(devRes.error(), jsonOutput);
        return 1;
    }

    const Fs::path k_Apk = explicitApk.empty() ? FindBuiltArtifact(projectRoot, variant, "apk") : explicitApk;
    std::error_code ec;
    if (k_Apk.empty() || !Fs::is_regular_file(k_Apk, ec))
    {
        PrintErrors(SingleError("apk_missing", "apk",
                                "built APK not found for variant '" + variant + "'; run `agni android build` first"),
                    jsonOutput);
        return 1;
    }

    // Refuse downgrade without ever uninstalling or clearing app data.
    auto dumpRes = Agni::TryCaptureProcess(
        {k_AdbPath.string(), "-s", devRes->m_Serial, "shell", "dumpsys", "package", desc.m_AppId}, 262144, false,
        15000);
    if (dumpRes && dumpRes->m_ExitCode == 0)
    {
        if (const auto k_InstalledVer = ReadInstalledVersionCode(dumpRes->m_Out))
        {
            if (*k_InstalledVer > desc.m_VersionCode)
            {
                PrintErrors(SingleError("install_downgrade_refused", "version_code",
                                        "refusing downgrade from installed versionCode " +
                                            std::to_string(*k_InstalledVer) + " to " +
                                            std::to_string(desc.m_VersionCode) +
                                            " (agni android run never auto-uninstalls or clears app data)"),
                            jsonOutput);
                return 1;
            }
        }
    }

    // Replace in-place WITHOUT -d (downgrade), NEVER uninstall, NEVER pm clear.
    auto instRes = Agni::TryCaptureProcess(
        {k_AdbPath.string(), "-s", devRes->m_Serial, "install", "-r", k_Apk.string()}, 131072, false, 120000);
    if (!instRes || instRes->m_ExitCode != 0 || instRes->m_Out.find("INSTALL_FAILED_") != std::string::npos ||
        instRes->m_Err.find("INSTALL_FAILED_") != std::string::npos)
    {
        const std::string k_Detail = instRes ? (instRes->m_Out + instRes->m_Err) : instRes.error();
        PrintErrors(SingleError("install_failed", "install",
                                "in-place install failed (no auto-uninstall or data clear attempted): " + k_Detail),
                    jsonOutput);
        return 1;
    }

    const std::string k_Component = desc.m_AppId + "/" + desc.m_LauncherActivity;
    auto launchRes = Agni::TryCaptureProcess(
        {k_AdbPath.string(), "-s", devRes->m_Serial, "shell", "am", "start", "-n", k_Component}, 65536, false, 30000);
    if (!launchRes || launchRes->m_ExitCode != 0 || launchRes->m_Out.find("Error:") != std::string::npos ||
        launchRes->m_Err.find("Error:") != std::string::npos)
    {
        const std::string k_Detail = launchRes ? (launchRes->m_Out + launchRes->m_Err) : launchRes.error();
        PrintErrors(SingleError("launch_failed", "am_start", k_Detail), jsonOutput);
        return 1;
    }

    if (jsonOutput)
    {
        using Agni::Protocol::Json;
        auto root = Json::Object();
        root.Set("schema", Json::String(std::string(k_SchemaVersion)));
        root.Set("ok", Json::Boolean(true));
        root.Set("device", Json::String(devRes->m_Serial));
        root.Set("app_id", Json::String(desc.m_AppId));
        root.Set("component", Json::String(k_Component));
        root.Set("apk", Json::String(k_Apk.string()));
        std::cout << root.Dump() << '\n';
    }
    else
    {
        std::cout << "Launched " << k_Component << " on " << devRes->m_Serial << '\n';
    }
    return 0;
}

auto HandleTest(int argc, const char* const* argv) -> int
{
    bool jsonOutput = false;
    std::string explicitSdk;
    std::string explicitSerial;
    std::string instrumentation;
    Fs::path expectedTestsPath;
    Fs::path xmlReportPath;
    Fs::path projectRoot = ".";
    unsigned timeoutMs = k_DefaultTestTimeoutMs;

    for (int i = 0; i < argc; ++i)
    {
        const std::string_view k_Arg = argv[i];
        if (k_Arg == "--format" && i + 1 < argc)
        {
            jsonOutput = (std::string_view(argv[++i]) == "json");
        }
        else if (k_Arg == "--format=json")
        {
            jsonOutput = true;
        }
        else if (HasFlagPrefix(k_Arg, "--sdk"))
        {
            if (auto v = ParseArgValue(argc, argv, i, "--sdk"))
            {
                explicitSdk = *v;
            }
        }
        else if (HasFlagPrefix(k_Arg, "--device"))
        {
            if (auto v = ParseArgValue(argc, argv, i, "--device"))
            {
                explicitSerial = *v;
            }
        }
        else if (HasFlagPrefix(k_Arg, "--instrumentation"))
        {
            if (auto v = ParseArgValue(argc, argv, i, "--instrumentation"))
            {
                instrumentation = *v;
            }
        }
        else if (HasFlagPrefix(k_Arg, "--expected-tests"))
        {
            if (auto v = ParseArgValue(argc, argv, i, "--expected-tests"))
            {
                expectedTestsPath = *v;
            }
        }
        else if (HasFlagPrefix(k_Arg, "--xml-report"))
        {
            if (auto v = ParseArgValue(argc, argv, i, "--xml-report"))
            {
                xmlReportPath = *v;
            }
        }
        else if (HasFlagPrefix(k_Arg, "--timeout-ms"))
        {
            if (auto v = ParseArgValue(argc, argv, i, "--timeout-ms"))
            {
                if (auto parsed = ParsePositiveInt(*v))
                {
                    timeoutMs = static_cast<unsigned>(std::min<int64_t>(*parsed, 3600000));
                }
            }
        }
        else if (HasFlagPrefix(k_Arg, "--project"))
        {
            if (auto v = ParseArgValue(argc, argv, i, "--project"))
            {
                projectRoot = *v;
            }
        }
    }

    auto descRes = LoadAndValidateAndroidProject(projectRoot);
    if (!descRes)
    {
        PrintErrors(descRes.error(), jsonOutput);
        return 1;
    }
    const AndroidDescriptor& desc = *descRes;
    if (instrumentation.empty())
    {
        instrumentation = desc.m_AppId + ".test/androidx.test.runner.AndroidJUnitRunner";
    }

    std::vector<std::string> expectedTests;
    if (!expectedTestsPath.empty())
    {
        auto expRes = LoadExpectedTests(expectedTestsPath);
        if (!expRes)
        {
            PrintErrors(expRes.error(), jsonOutput);
            return 1;
        }
        expectedTests = std::move(*expRes);
    }

    const Fs::path k_SdkRoot = ResolveAndroidSdkRoot(explicitSdk);
    const Fs::path k_AdbPath = ResolveAdbPath(k_SdkRoot);
    auto devRes = SelectTargetDevice(k_AdbPath, explicitSerial, desc.m_MinSdk, {});
    if (!devRes)
    {
        PrintErrors(devRes.error(), jsonOutput);
        return 1;
    }

    const std::string k_RunId = GenerateRunId();
    const std::vector<std::string> k_Cmd = {
        k_AdbPath.string(), "-s",    devRes->m_Serial, "shell", "am", "instrument", "-w", "-r", "-e",
        "agni_run_id",      k_RunId, instrumentation,
    };
    auto res = Agni::TryCaptureProcess(k_Cmd, size_t{4} * 1024 * 1024, false, timeoutMs);

    std::vector<AndroidValidationError> errors;
    ParsedInstrumentStream stream;
    int exitCode = -1;
    if (!res)
    {
        const std::string& errText = res.error();
        if (errText.find("timed out") != std::string::npos)
        {
            errors.push_back({"test_timeout", "deadline", errText});
        }
        else
        {
            errors.push_back({"test_transport_error", "adb", errText});
        }
    }
    else
    {
        exitCode = res->m_ExitCode;
        stream = ParseInstrumentOutput(res->m_Out);
        if (res->m_Truncated)
        {
            errors.push_back({"stream_truncated", "stdout", "instrumentation output exceeded capture limit"});
        }
        if (res->m_Err.find("device offline") != std::string::npos ||
            res->m_Err.find("device not found") != std::string::npos || res->m_Err.find("closed") != std::string::npos)
        {
            errors.push_back({"device_disconnected", "adb", std::string(TrimWhitespace(res->m_Err))});
        }
        if (!stream.m_EndRecordSeen)
        {
            errors.push_back(
                {"missing_end_record", "stream",
                 "instrumentation stream ended without INSTRUMENTATION_CODE end record (truncated or disconnected)"});
        }
        else if (stream.m_InstrumentationCode && *stream.m_InstrumentationCode != -1)
        {
            errors.push_back(
                {"late_nonzero_exit", "instrumentation_code",
                 "instrumentation finished with non-OK code " + std::to_string(*stream.m_InstrumentationCode)});
        }
        if (exitCode != 0)
        {
            errors.push_back({"late_nonzero_exit", "process_exit_code",
                              "adb instrumentation command exited with code " + std::to_string(exitCode)});
        }
        if (!stream.m_DuplicateTests.empty())
        {
            errors.push_back(
                {"duplicate_tests", "results",
                 "duplicate execution reported for " + std::to_string(stream.m_DuplicateTests.size()) + " test(s)"});
        }
    }

    // Reconcile against pre-collected expected test IDs.
    std::vector<std::string> missing;
    const std::set<std::string> k_ExecutedSet(stream.m_ExecutedOrder.begin(), stream.m_ExecutedOrder.end());
    for (const auto& expId : expectedTests)
    {
        if (!k_ExecutedSet.contains(expId))
        {
            missing.push_back(expId);
        }
    }
    if (!missing.empty())
    {
        errors.push_back(
            {"missing_tests", "reconciliation", std::to_string(missing.size()) + " expected test(s) did not complete"});
    }
    if (!stream.m_Failed.empty())
    {
        errors.push_back({"test_failures", "results", std::to_string(stream.m_Failed.size()) + " test(s) failed"});
    }

    // Optional JUnit XML reconciliation.
    size_t xmlCount = 0;
    if (!xmlReportPath.empty())
    {
        auto xmlText = Agni::TryReadWholeFile(xmlReportPath, size_t{4} * 1024 * 1024);
        if (!xmlText)
        {
            errors.push_back({"xml_unreadable", xmlReportPath.string(), xmlText.error()});
        }
        else
        {
            const auto k_XmlTests = ParseXmlTestIds(*xmlText);
            xmlCount = k_XmlTests.size();
            std::set<std::string> xmlSet;
            for (const auto& xmlEntry : k_XmlTests)
            {
                const std::string& id = xmlEntry.first;
                const bool k_XmlFailed = xmlEntry.second;
                xmlSet.insert(id);
                if (!k_ExecutedSet.contains(id))
                {
                    errors.push_back({"xml_mismatch", id, "test present in XML report but missing from stream"});
                }
                else if (k_XmlFailed &&
                         std::find(stream.m_Failed.begin(), stream.m_Failed.end(), id) == stream.m_Failed.end())
                {
                    errors.push_back({"xml_mismatch", id, "test failed in XML report but not marked failed in stream"});
                }
            }
            for (const auto& id : k_ExecutedSet)
            {
                if (!xmlSet.contains(id))
                {
                    errors.push_back({"xml_mismatch", id, "test present in stream but missing from XML report"});
                }
            }
        }
    }

    const bool k_Ok = errors.empty();
    if (jsonOutput)
    {
        using Agni::Protocol::Json;
        auto root = Json::Object();
        root.Set("schema", Json::String(std::string(k_SchemaVersion)));
        root.Set("ok", Json::Boolean(k_Ok));
        root.Set("run_id", Json::String(k_RunId));
        root.Set("device", Json::String(devRes->m_Serial));
        root.Set("instrumentation", Json::String(instrumentation));
        root.Set("end_record_seen", Json::Boolean(stream.m_EndRecordSeen));
        if (stream.m_InstrumentationCode)
        {
            root.Set("instrumentation_code", Json::Number(*stream.m_InstrumentationCode));
        }
        root.Set("process_exit_code", Json::Number(exitCode));
        root.Set("expected_count", Json::Number(static_cast<int64_t>(expectedTests.size())));
        root.Set("executed_count", Json::Number(static_cast<int64_t>(stream.m_ExecutedOrder.size())));
        root.Set("passed_count", Json::Number(static_cast<int64_t>(stream.m_Passed.size())));
        root.Set("failed_count", Json::Number(static_cast<int64_t>(stream.m_Failed.size())));
        root.Set("skipped_count", Json::Number(static_cast<int64_t>(stream.m_Skipped.size())));
        root.Set("xml_count", Json::Number(static_cast<int64_t>(xmlCount)));
        auto missingArr = Json::Array();
        for (const auto& m : missing)
        {
            missingArr.Push(Json::String(m));
        }
        root.Set("missing", std::move(missingArr));
        auto dupArr = Json::Array();
        for (const auto& d : stream.m_DuplicateTests)
        {
            dupArr.Push(Json::String(d));
        }
        root.Set("duplicates", std::move(dupArr));
        auto failArr = Json::Array();
        for (const auto& f : stream.m_Failed)
        {
            failArr.Push(Json::String(f));
        }
        root.Set("failed", std::move(failArr));
        root.Set("errors", ErrorsToJson(errors));
        std::cout << root.Dump() << '\n';
    }
    else
    {
        std::cout << "run_id=" << k_RunId << " passed=" << stream.m_Passed.size()
                  << " failed=" << stream.m_Failed.size() << " missing=" << missing.size() << '\n';
        PrintErrors(errors, false);
    }
    return k_Ok ? 0 : 1;
}

auto HandleLogs(int argc, const char* const* argv) -> int
{
    bool jsonOutput = false;
    std::string explicitSdk;
    std::string explicitNdk;
    std::string explicitSerial;
    std::string packageName;
    Fs::path symbolsDir;
    Fs::path projectRoot = ".";
    size_t maxLines = k_DefaultLogLines;
    size_t maxBytes = k_DefaultLogMaxBytes;
    size_t reacquireAttempts = 3;

    for (int i = 0; i < argc; ++i)
    {
        const std::string_view k_Arg = argv[i];
        if (k_Arg == "--format" && i + 1 < argc)
        {
            jsonOutput = (std::string_view(argv[++i]) == "json");
        }
        else if (k_Arg == "--format=json")
        {
            jsonOutput = true;
        }
        else if (HasFlagPrefix(k_Arg, "--sdk"))
        {
            if (auto v = ParseArgValue(argc, argv, i, "--sdk"))
            {
                explicitSdk = *v;
            }
        }
        else if (HasFlagPrefix(k_Arg, "--android-ndk"))
        {
            if (auto v = ParseArgValue(argc, argv, i, "--android-ndk"))
            {
                explicitNdk = *v;
            }
        }
        else if (HasFlagPrefix(k_Arg, "--device"))
        {
            if (auto v = ParseArgValue(argc, argv, i, "--device"))
            {
                explicitSerial = *v;
            }
        }
        else if (HasFlagPrefix(k_Arg, "--package"))
        {
            if (auto v = ParseArgValue(argc, argv, i, "--package"))
            {
                packageName = *v;
            }
        }
        else if (HasFlagPrefix(k_Arg, "--symbols"))
        {
            if (auto v = ParseArgValue(argc, argv, i, "--symbols"))
            {
                symbolsDir = *v;
            }
        }
        else if (HasFlagPrefix(k_Arg, "--lines"))
        {
            if (auto v = ParseArgValue(argc, argv, i, "--lines"))
            {
                if (auto n = ParsePositiveInt(*v))
                {
                    maxLines = static_cast<size_t>(std::max<int64_t>(1, *n));
                }
            }
        }
        else if (HasFlagPrefix(k_Arg, "--max-bytes"))
        {
            if (auto v = ParseArgValue(argc, argv, i, "--max-bytes"))
            {
                if (auto n = ParsePositiveInt(*v))
                {
                    maxBytes = static_cast<size_t>(std::max<int64_t>(256, *n));
                }
            }
        }
        else if (HasFlagPrefix(k_Arg, "--reacquire-attempts"))
        {
            if (auto v = ParseArgValue(argc, argv, i, "--reacquire-attempts"))
            {
                if (auto n = ParsePositiveInt(*v))
                {
                    reacquireAttempts = static_cast<size_t>(std::max<int64_t>(1, *n));
                }
            }
        }
        else if (HasFlagPrefix(k_Arg, "--project"))
        {
            if (auto v = ParseArgValue(argc, argv, i, "--project"))
            {
                projectRoot = *v;
            }
        }
    }

    if (packageName.empty())
    {
        auto descRes = LoadAndValidateAndroidProject(projectRoot);
        if (!descRes)
        {
            PrintErrors(descRes.error(), jsonOutput);
            return 1;
        }
        packageName = descRes->m_AppId;
    }

    const Fs::path k_SdkRoot = ResolveAndroidSdkRoot(explicitSdk);
    const Fs::path k_AdbPath = ResolveAdbPath(k_SdkRoot);
    auto devRes = SelectTargetDevice(k_AdbPath, explicitSerial, std::nullopt, {});
    if (!devRes)
    {
        PrintErrors(devRes.error(), jsonOutput);
        return 1;
    }

    // Acquire app-scoped PID with reacquisition support across restarts.
    std::string pid;
    size_t acquisitions = 0;
    for (size_t attempt = 0; attempt < reacquireAttempts; ++attempt)
    {
        ++acquisitions;
        auto pidRes = Agni::TryCaptureProcess(
            {k_AdbPath.string(), "-s", devRes->m_Serial, "shell", "pidof", packageName}, 16384, false, 10000);
        if (pidRes && pidRes->m_ExitCode == 0)
        {
            const std::string_view k_Trim = TrimWhitespace(pidRes->m_Out);
            if (!k_Trim.empty())
            {
                const auto k_Space = k_Trim.find(' ');
                pid = std::string(k_Space == std::string_view::npos ? k_Trim : k_Trim.substr(0, k_Space));
                break;
            }
        }
    }
    if (pid.empty())
    {
        PrintErrors(SingleError("app_pid_not_found", "pid",
                                "process not running for package '" + packageName + "' after " +
                                    std::to_string(acquisitions) + " PID acquisition attempt(s)"),
                    jsonOutput);
        return 1;
    }

    auto logRes = Agni::TryCaptureProcess(
        {k_AdbPath.string(), "-s", devRes->m_Serial, "logcat", "-d", "-v", "threadtime", "--pid=" + pid}, maxBytes * 2,
        true, 30000);
    if (!logRes || logRes->m_ExitCode != 0)
    {
        PrintErrors(SingleError("logcat_failed", "logcat", logRes ? logRes->m_Err : logRes.error()), jsonOutput);
        return 1;
    }

    // Bounded backpressure: retain newest lines within both line and byte caps.
    std::vector<std::string> allLines;
    std::istringstream iss(logRes->m_Out);
    std::string line;
    while (std::getline(iss, line))
    {
        allLines.push_back(std::move(line));
    }
    size_t droppedLines = 0;
    size_t droppedBytes = 0;
    size_t startIdx = 0;
    if (allLines.size() > maxLines)
    {
        droppedLines = allLines.size() - maxLines;
        for (size_t i = 0; i < droppedLines; ++i)
        {
            droppedBytes += allLines[i].size() + 1;
        }
        startIdx = droppedLines;
    }
    size_t keptBytes = 0;
    size_t byteStart = allLines.size();
    while (byteStart > startIdx)
    {
        const size_t k_Cost = allLines[byteStart - 1].size() + 1;
        if (keptBytes + k_Cost > maxBytes)
        {
            break;
        }
        keptBytes += k_Cost;
        --byteStart;
    }
    for (size_t i = startIdx; i < byteStart; ++i)
    {
        ++droppedLines;
        droppedBytes += allLines[i].size() + 1;
    }
    std::string filtered;
    bool hasCrash = false;
    for (size_t i = byteStart; i < allLines.size(); ++i)
    {
        if (allLines[i].find("backtrace:") != std::string::npos || allLines[i].find("signal ") != std::string::npos ||
            allLines[i].find("FATAL EXCEPTION") != std::string::npos)
        {
            hasCrash = true;
        }
        filtered += allLines[i];
        filtered.push_back('\n');
    }

    // Symbolize via ndk-stack if crash detected and symbols directory provided.
    std::string symbolized;
    bool didSymbolize = false;
    std::error_code ec;
    if (hasCrash && !symbolsDir.empty() && Fs::is_directory(symbolsDir, ec))
    {
        const Fs::path k_NdkRoot = ResolveNdkRoot(explicitNdk, k_SdkRoot);
        const Fs::path k_NdkStack = k_NdkRoot.empty() ? Fs::path() : (k_NdkRoot / ScriptName("ndk-stack"));
        if (!k_NdkStack.empty() && Fs::is_regular_file(k_NdkStack, ec))
        {
            auto symRes = Agni::TryCaptureProcess({k_NdkStack.string(), "-sym", symbolsDir.string()},
                                                  size_t{1024} * 1024, false, 30000, &filtered);
            if (symRes && symRes->m_ExitCode == 0)
            {
                symbolized = std::move(symRes->m_Out);
                didSymbolize = true;
            }
        }
    }

    if (jsonOutput)
    {
        using Agni::Protocol::Json;
        auto root = Json::Object();
        root.Set("schema", Json::String(std::string(k_SchemaVersion)));
        root.Set("ok", Json::Boolean(true));
        root.Set("device", Json::String(devRes->m_Serial));
        root.Set("package", Json::String(packageName));
        root.Set("pid", Json::String(pid));
        root.Set("pid_acquisitions", Json::Number(static_cast<int64_t>(acquisitions)));
        root.Set("dropped_lines", Json::Number(static_cast<int64_t>(droppedLines)));
        root.Set("dropped_bytes", Json::Number(static_cast<int64_t>(droppedBytes)));
        root.Set("crash_detected", Json::Boolean(hasCrash));
        root.Set("symbolized", Json::Boolean(didSymbolize));
        root.Set("logs", Json::String(filtered));
        if (didSymbolize)
        {
            root.Set("symbolized_trace", Json::String(symbolized));
        }
        std::cout << root.Dump() << '\n';
    }
    else
    {
        if (droppedLines > 0)
        {
            std::cerr << "[backpressure] dropped " << droppedLines << " older line(s) (" << droppedBytes << " bytes)\n";
        }
        std::cout << (didSymbolize ? symbolized : filtered);
    }
    return 0;
}

void PrintAndroidHelp()
{
    std::cout << "Usage: agni android <subcommand> [options]\n"
              << "Subcommands:\n"
              << "  doctor [--format json] [--require-device] [--sdk PATH] [--android-ndk PATH]\n"
              << "  devices [--format json] [--device SERIAL] [--min-sdk N] [--abi ABI]\n"
              << "  build --variant <debug|release> [--abi ABI] [--project DIR] [--format json]\n"
              << "  run --device <serial> [--variant debug|release] [--project DIR] [--apk PATH]\n"
              << "  test --device <serial> --format json [--expected-tests FILE] [--xml-report FILE] [--timeout-ms N]\n"
              << "  logs --device <serial> [--package ID] [--symbols DIR] [--lines N] [--max-bytes N]\n"
              << "  package --aar|--apk|--aab [--release|--debug] [--project DIR] [--format json]\n"
              << "  validate-manifest [--path FILE] [--check-authority] [--format json]\n";
}

} // namespace

auto ParseAndValidateAndroidToml(std::string_view tomlText, std::string_view sourcePath)
    -> std::expected<AndroidDescriptor, std::vector<AndroidValidationError>>
{
    auto parsed = Agni::TryParseToml(tomlText, sourcePath);
    if (!parsed)
    {
        return std::unexpected(SingleError("android_toml_parse", std::string(sourcePath),
                                           "TOML parse error at line " + std::to_string(parsed.error().m_Line) + ": " +
                                               parsed.error().m_Description));
    }

    const toml::table& root = *parsed;
    std::vector<AndroidValidationError> errors;

    // 1. Forbid local SDK paths and signing secrets anywhere in android.toml.
    CheckForbiddenKeysRecursive(root, {}, errors);

    // 2. Reject unknown top-level keys to keep single authority strict.
    const std::vector<std::string_view> k_AllowedTop = {
        "app_id",
        "namespace",
        "name",
        "library_name",
        "version_code",
        "version_name",
        "min_sdk",
        "target_sdk",
        "compile_sdk",
        "abis",
        "host",
        "module_type",
        "native_library",
        "bindings",
        "launcher_activity",
        "enabled_services",
        "template",
        "services",
    };
    RejectUnknownKeys(root, {}, k_AllowedTop, errors);

    AndroidDescriptor desc;

    // app_id
    if (auto v = ReadOptionalString(root, "app_id", "app_id", errors))
    {
        desc.m_AppId = *v;
    }
    if (!IsValidReverseDnsIdentifier(desc.m_AppId))
    {
        errors.push_back(
            {"android_invalid_app_id", "app_id",
             "app_id must be a valid reverse-DNS Java identifier (>=2 dot-separated non-keyword segments)"});
    }

    // namespace
    if (auto v = ReadOptionalString(root, "namespace", "namespace", errors))
    {
        desc.m_Namespace = *v;
    }
    if (!IsValidReverseDnsIdentifier(desc.m_Namespace))
    {
        errors.push_back(
            {"android_invalid_namespace", "namespace", "namespace must be a valid reverse-DNS Java identifier"});
    }

    // name
    if (auto v = ReadOptionalString(root, "name", "name", errors))
    {
        desc.m_Name = *v;
    }
    if (TrimWhitespace(desc.m_Name).empty())
    {
        errors.push_back({"android_invalid_name", "name", "name must be non-empty"});
    }

    // library_name
    if (auto v = ReadOptionalString(root, "library_name", "library_name", errors))
    {
        desc.m_LibraryName = *v;
        if (!IsSafeLibraryName(desc.m_LibraryName))
        {
            errors.push_back(
                {"android_invalid_library_name", "library_name", "library_name must match [A-Za-z][A-Za-z0-9_]{0,63}"});
        }
    }
    else
    {
        desc.m_LibraryName = DeriveLibraryName(desc.m_Name);
    }

    // version_code & version_name
    if (auto v = ReadOptionalInt(root, "version_code", "version_code", errors))
    {
        desc.m_VersionCode = *v;
    }
    if (desc.m_VersionCode < 1 || desc.m_VersionCode > k_MaxVersionCode)
    {
        errors.push_back(
            {"android_invalid_version_code", "version_code", "version_code must be between 1 and 2100000000"});
    }
    if (auto v = ReadOptionalString(root, "version_name", "version_name", errors))
    {
        desc.m_VersionName = *v;
    }
    if (TrimWhitespace(desc.m_VersionName).empty())
    {
        errors.push_back({"android_invalid_version_name", "version_name", "version_name must be non-empty"});
    }

    // SDK levels
    if (auto v = ReadOptionalInt(root, "min_sdk", "min_sdk", errors))
    {
        desc.m_MinSdk = *v;
    }
    else
    {
        errors.push_back({"android_missing_min_sdk", "min_sdk", "min_sdk is required (minimum supported API is 28)"});
    }
    if (desc.m_MinSdk < k_MinSupportedAndroidApi || desc.m_MinSdk > k_MaxSupportedAndroidApi)
    {
        errors.push_back({"android_invalid_min_sdk", "min_sdk", "min_sdk must be in range [28, 37]"});
    }
    desc.m_TargetSdk = ReadOptionalInt(root, "target_sdk", "target_sdk", errors);
    desc.m_CompileSdk = ReadOptionalInt(root, "compile_sdk", "compile_sdk", errors);
    if (desc.m_TargetSdk && *desc.m_TargetSdk < desc.m_MinSdk)
    {
        errors.push_back({"android_invalid_target_sdk", "target_sdk", "target_sdk must be >= min_sdk"});
    }
    if (desc.m_CompileSdk && *desc.m_CompileSdk < (desc.m_TargetSdk ? *desc.m_TargetSdk : desc.m_MinSdk))
    {
        errors.push_back(
            {"android_invalid_compile_sdk", "compile_sdk", "compile_sdk must be >= target_sdk and min_sdk"});
    }

    // abis (non-empty, unique, valid)
    const auto* abisNode = root.get("abis");
    if (!abisNode || !abisNode->is_array())
    {
        errors.push_back({"android_invalid_abis", "abis", "abis must be a non-empty array of Android ABIs"});
    }
    else
    {
        std::set<std::string> seenAbis;
        for (const auto& item : *abisNode->as_array())
        {
            const auto* s = item.as_string();
            if (!s)
            {
                errors.push_back({"android_invalid_abi", "abis", "each ABI must be a string"});
                continue;
            }
            const std::string& abi = s->get();
            if (!Contains(k_SupportedAbis, abi))
            {
                errors.push_back({"android_unsupported_abi", "abis",
                                  "unsupported ABI '" + abi + "' (supported: arm64-v8a, x86_64)"});
                continue;
            }
            if (!seenAbis.insert(abi).second)
            {
                errors.push_back({"android_duplicate_abi", "abis", "duplicate ABI '" + abi + "'"});
                continue;
            }
            desc.m_Abis.push_back(abi);
        }
        if (desc.m_Abis.empty())
        {
            errors.push_back({"android_invalid_abis", "abis", "abis must contain at least one supported ABI"});
        }
    }

    // host
    if (auto v = ReadOptionalString(root, "host", "host", errors))
    {
        desc.m_Host = *v;
    }
    if (desc.m_Host != "kotlin" && desc.m_Host != "veyl")
    {
        errors.push_back({"android_invalid_host", "host", "host must be \"kotlin\" or \"veyl\""});
    }

    // module_type
    if (auto v = ReadOptionalString(root, "module_type", "module_type", errors))
    {
        desc.m_ModuleType = *v;
    }
    else
    {
        desc.m_ModuleType = "app";
    }
    if (desc.m_ModuleType != "app" && desc.m_ModuleType != "library" && desc.m_ModuleType != "hybrid")
    {
        errors.push_back(
            {"android_invalid_module_type", "module_type", "module_type must be \"app\", \"library\", or \"hybrid\""});
    }

    // native_library & bindings
    if (auto v = ReadOptionalString(root, "native_library", "native_library", errors))
    {
        desc.m_NativeLibraryPath = *v;
        ValidateRelativePath(desc.m_NativeLibraryPath, "native_library", errors);
    }
    else
    {
        errors.push_back({"android_missing_native_library", "native_library", "native_library path is required"});
    }

    if (auto v = ReadOptionalString(root, "bindings", "bindings", errors))
    {
        desc.m_BindingsPath = *v;
        ValidateRelativePath(desc.m_BindingsPath, "bindings", errors);
    }
    else if (desc.m_Host == "kotlin")
    {
        errors.push_back({"android_missing_bindings", "bindings", "bindings path is required for host = \"kotlin\""});
    }

    if (auto v = ReadOptionalString(root, "launcher_activity", "launcher_activity", errors))
    {
        desc.m_LauncherActivity = *v;
    }
    else
    {
        desc.m_LauncherActivity = ".MainActivity";
    }

    // enabled_services (allowlist, unique)
    std::set<std::string> seenServices;
    if (const auto* svcNode = root.get("enabled_services"))
    {
        if (!svcNode->is_array())
        {
            errors.push_back({"android_invalid_services", "enabled_services", "enabled_services must be an array"});
        }
        else
        {
            for (const auto& item : *svcNode->as_array())
            {
                const auto* s = item.as_string();
                if (!s)
                {
                    errors.push_back({"android_invalid_service", "enabled_services", "service name must be a string"});
                    continue;
                }
                const std::string& svc = s->get();
                if (!Contains(k_AllowedServices, svc))
                {
                    errors.push_back(
                        {"android_unknown_service", "enabled_services", "unknown platform service '" + svc + "'"});
                    continue;
                }
                if (!seenServices.insert(svc).second)
                {
                    errors.push_back(
                        {"android_duplicate_service", "enabled_services", "duplicate enabled service '" + svc + "'"});
                    continue;
                }
                desc.m_EnabledServices.push_back(svc);
            }
        }
    }

    if (const auto* svcTable = root.get_as<toml::table>("services"))
    {
        if (!desc.m_EnabledServices.empty())
        {
            errors.push_back({"android_authority_conflict", "services",
                              "specify services via either 'enabled_services' or '[services]', not both"});
        }
        for (const auto& [k, v] : *svcTable)
        {
            const std::string k_Name(k.str());
            if (!Contains(k_AllowedServices, k_Name))
            {
                errors.push_back(
                    {"android_unknown_service", "services." + k_Name, "unknown platform service '" + k_Name + "'"});
                continue;
            }
            const auto* b = v.as_boolean();
            if (!b)
            {
                errors.push_back({"android_invalid_type", "services." + k_Name, "expected boolean"});
                continue;
            }
            if (b->get())
            {
                desc.m_EnabledServices.push_back(k_Name);
            }
        }
    }

    // [template] revision metadata
    if (const auto* tpl = root.get_as<toml::table>("template"))
    {
        RejectUnknownKeys(*tpl, "template", {"id", "revision"}, errors);
        if (auto v = ReadOptionalString(*tpl, "id", "template.id", errors))
        {
            desc.m_TemplateId = *v;
        }
        if (auto v = ReadOptionalString(*tpl, "revision", "template.revision", errors))
        {
            desc.m_TemplateRevision = *v;
        }
    }

    if (!errors.empty())
    {
        return std::unexpected(std::move(errors));
    }
    return desc;
}

auto LoadAndValidateAndroidProject(const Fs::path& projectRoot)
    -> std::expected<AndroidDescriptor, std::vector<AndroidValidationError>>
{
    const Fs::path k_AndroidToml = projectRoot / "android.toml";
    auto text = Agni::TryReadWholeFile(k_AndroidToml, k_MaxManifestBytes);
    if (!text)
    {
        return std::unexpected(SingleError("android_manifest_missing", k_AndroidToml.string(), text.error()));
    }
    auto desc = ParseAndValidateAndroidToml(*text, k_AndroidToml.string());
    if (!desc)
    {
        return std::unexpected(std::move(desc.error()));
    }

    // Single authority check: agni.toml must not declare a conflicting [android] table.
    const Fs::path k_AgniToml = projectRoot / "agni.toml";
    std::error_code ec;
    if (Fs::is_regular_file(k_AgniToml, ec))
    {
        if (auto agniText = Agni::TryReadWholeFile(k_AgniToml, k_MaxManifestBytes))
        {
            if (auto agniParsed = Agni::TryParseToml(*agniText, k_AgniToml.string()))
            {
                if (agniParsed->contains("android"))
                {
                    return std::unexpected(
                        SingleError("android_authority_conflict", "agni.toml:[android]",
                                    "single authority violated: android.toml exists alongside [android] in agni.toml"));
                }
            }
        }
    }
    return desc;
}

auto RunAndroidCommand(int argc, const char* const* argv) -> int
{
    if (argc < 3)
    {
        PrintAndroidHelp();
        return 2;
    }
    const std::string_view k_Sub = argv[2];
    const int k_SubArgc = argc - 3;
    const char* const* subArgv = argv + 3;
    if (k_Sub == "--help" || k_Sub == "-h" || k_Sub == "help")
    {
        PrintAndroidHelp();
        return 0;
    }
    if (k_Sub == "doctor")
    {
        return HandleDoctor(k_SubArgc, subArgv);
    }
    if (k_Sub == "devices")
    {
        return HandleDevices(k_SubArgc, subArgv);
    }
    if (k_Sub == "build")
    {
        return HandleBuildOrPackage(k_SubArgc, subArgv, false);
    }
    if (k_Sub == "package")
    {
        return HandleBuildOrPackage(k_SubArgc, subArgv, true);
    }
    if (k_Sub == "run")
    {
        return HandleRun(k_SubArgc, subArgv);
    }
    if (k_Sub == "test")
    {
        return HandleTest(k_SubArgc, subArgv);
    }
    if (k_Sub == "logs")
    {
        return HandleLogs(k_SubArgc, subArgv);
    }
    if (k_Sub == "validate-manifest")
    {
        return HandleValidateManifest(k_SubArgc, subArgv);
    }
    std::cerr << "error[android_unknown_subcommand]: unknown subcommand '" << k_Sub << "'\n";
    PrintAndroidHelp();
    return 2;
}

auto TryRunAndroidNewCommand(int argc, const char* const* argv) -> std::optional<int>
{
    if (argc < 3 || std::string_view(argv[1]) != "new")
    {
        return std::nullopt;
    }
    bool isAndroidTemplate = false;
    std::string templateName;
    for (int i = 2; i < argc; ++i)
    {
        const std::string_view k_Arg = argv[i];
        if (k_Arg == "--template" && i + 1 < argc)
        {
            templateName = argv[++i];
            if (templateName == "android")
            {
                isAndroidTemplate = true;
            }
        }
        else if (k_Arg.starts_with("--template="))
        {
            templateName = std::string(k_Arg.substr(11));
            if (templateName == "android")
            {
                isAndroidTemplate = true;
            }
        }
    }
    if (!isAndroidTemplate)
    {
        return std::nullopt;
    }

    bool preview = false;
    bool update = false;
    bool jsonOutput = false;
    Fs::path destDir;
    TemplateOptions opts;
    std::vector<std::string> customAbis;

    for (int i = 2; i < argc; ++i)
    {
        const std::string_view k_Arg = argv[i];
        if (k_Arg == "--template")
        {
            ++i;
            continue;
        }
        if (k_Arg.starts_with("--template="))
        {
            continue;
        }
        if (k_Arg == "--preview" || k_Arg == "--dry-run")
        {
            preview = true;
        }
        else if (k_Arg == "--update")
        {
            update = true;
        }
        else if (k_Arg == "--format" && i + 1 < argc)
        {
            jsonOutput = (std::string_view(argv[++i]) == "json");
        }
        else if (k_Arg == "--format=json")
        {
            jsonOutput = true;
        }
        else if (HasFlagPrefix(k_Arg, "--app-id"))
        {
            if (auto v = ParseArgValue(argc, argv, i, "--app-id"))
            {
                opts.m_AppId = *v;
            }
        }
        else if (HasFlagPrefix(k_Arg, "--namespace"))
        {
            if (auto v = ParseArgValue(argc, argv, i, "--namespace"))
            {
                opts.m_Namespace = *v;
            }
        }
        else if (HasFlagPrefix(k_Arg, "--name"))
        {
            if (auto v = ParseArgValue(argc, argv, i, "--name"))
            {
                opts.m_Name = *v;
            }
        }
        else if (HasFlagPrefix(k_Arg, "--host"))
        {
            if (auto v = ParseArgValue(argc, argv, i, "--host"))
            {
                opts.m_Host = *v;
            }
        }
        else if (HasFlagPrefix(k_Arg, "--module-type"))
        {
            if (auto v = ParseArgValue(argc, argv, i, "--module-type"))
            {
                opts.m_ModuleType = *v;
            }
        }
        else if (HasFlagPrefix(k_Arg, "--min-sdk"))
        {
            if (auto v = ParseArgValue(argc, argv, i, "--min-sdk"))
            {
                if (auto n = ParsePositiveInt(*v))
                {
                    opts.m_MinSdk = *n;
                }
            }
        }
        else if (HasFlagPrefix(k_Arg, "--abi"))
        {
            if (auto v = ParseArgValue(argc, argv, i, "--abi"))
            {
                customAbis.push_back(*v);
            }
        }
        else if (!k_Arg.starts_with('-') && destDir.empty())
        {
            destDir = std::string(k_Arg);
        }
    }

    if (!customAbis.empty())
    {
        opts.m_Abis = std::move(customAbis);
    }
    if (destDir.empty())
    {
        PrintErrors(SingleError("cli_missing_directory", "directory", "usage: agni new <dir> --template android"),
                    jsonOutput);
        return 2;
    }
    if (!IsValidReverseDnsIdentifier(opts.m_AppId))
    {
        PrintErrors(SingleError("android_invalid_app_id", "--app-id", "invalid reverse-DNS app ID: " + opts.m_AppId),
                    jsonOutput);
        return 2;
    }
    if (opts.m_Host != "kotlin" && opts.m_Host != "veyl")
    {
        PrintErrors(SingleError("android_invalid_host", "--host", "host must be 'kotlin' or 'veyl'"), jsonOutput);
        return 2;
    }
    if (opts.m_ModuleType != "app" && opts.m_ModuleType != "library")
    {
        PrintErrors(
            SingleError("android_invalid_module_type", "--module-type", "module-type must be 'app' or 'library'"),
            jsonOutput);
        return 2;
    }

    const auto k_Files = BuildTemplateFiles(opts);
    const auto k_PriorDigests = LoadTemplateMetadata(destDir);
    std::map<std::string, std::string> newDigests = k_PriorDigests;

    std::vector<std::string> created;
    std::vector<std::string> updated;
    std::vector<std::string> unchanged;
    std::vector<std::string> preservedModified;
    std::string diffReport;

    std::error_code ec;
    for (const auto& tf : k_Files)
    {
        const Fs::path k_Target = destDir / tf.m_RelPath;
        const std::string k_NewHash = Agni::Fingerprint(tf.m_Content);
        if (!Fs::exists(k_Target, ec))
        {
            created.push_back(tf.m_RelPath);
            diffReport += ComputeUnifiedDiff(tf.m_RelPath, {}, tf.m_Content);
            if (!preview)
            {
                Fs::create_directories(k_Target.parent_path(), ec);
                if (auto ok = Agni::TryWriteWholeFile(k_Target, tf.m_Content); !ok)
                {
                    PrintErrors(SingleError("template_write_failed", tf.m_RelPath, ok.error()), jsonOutput);
                    return 1;
                }
                newDigests[tf.m_RelPath] = k_NewHash;
            }
            continue;
        }

        auto existing = Agni::TryReadWholeFile(k_Target, k_MaxManifestBytes);
        const std::string k_OldText = existing ? std::move(*existing) : std::string();
        const std::string k_CurHash = Agni::Fingerprint(k_OldText);

        if (k_CurHash == k_NewHash)
        {
            unchanged.push_back(tf.m_RelPath);
            newDigests[tf.m_RelPath] = k_NewHash;
            continue;
        }

        const auto k_PriorIt = k_PriorDigests.find(tf.m_RelPath);
        const bool k_UserModified = (k_PriorIt == k_PriorDigests.end()) || (k_CurHash != k_PriorIt->second);
        // NEVER overwrite edited host Kotlin sources or any user-modified file!
        if (k_UserModified && (tf.m_IsHostEditable || IsHostKotlinFile(tf.m_RelPath) || update))
        {
            preservedModified.push_back(tf.m_RelPath);
            diffReport += "# PRESERVED (user modified): " + tf.m_RelPath + "\n";
            diffReport += ComputeUnifiedDiff(tf.m_RelPath, k_OldText, tf.m_Content);
            continue;
        }

        if (!update && !preview)
        {
            preservedModified.push_back(tf.m_RelPath);
            continue;
        }

        updated.push_back(tf.m_RelPath);
        diffReport += ComputeUnifiedDiff(tf.m_RelPath, k_OldText, tf.m_Content);
        if (!preview)
        {
            if (auto ok = Agni::TryReplaceFileContents(k_Target, tf.m_Content); !ok)
            {
                PrintErrors(SingleError("template_write_failed", tf.m_RelPath, ok.error()), jsonOutput);
                return 1;
            }
            newDigests[tf.m_RelPath] = k_NewHash;
        }
    }

    if (!preview)
    {
        Fs::create_directories(destDir, ec);
        const std::string k_Meta = BuildTemplateMetadataJson(opts, newDigests);
        if (auto ok = Agni::TryReplaceFileContents(destDir / ".agni-template.json", k_Meta); !ok)
        {
            PrintErrors(SingleError("template_metadata_failed", ".agni-template.json", ok.error()), jsonOutput);
            return 1;
        }
    }

    if (jsonOutput)
    {
        using Agni::Protocol::Json;
        auto root = Json::Object();
        root.Set("schema", Json::String(std::string(k_SchemaVersion)));
        root.Set("ok", Json::Boolean(true));
        root.Set("template_id", Json::String(std::string(k_TemplateId)));
        root.Set("template_revision", Json::String(std::string(k_TemplateRevision)));
        root.Set("directory", Json::String(destDir.string()));
        root.Set("preview", Json::Boolean(preview));
        root.Set("update", Json::Boolean(update));
        const auto k_PushArr = [](Json& obj, std::string key, const std::vector<std::string>& items)
        {
            auto arr = Json::Array();
            for (const auto& s : items)
            {
                arr.Push(Json::String(s));
            }
            obj.Set(std::move(key), std::move(arr));
        };
        k_PushArr(root, "created", created);
        k_PushArr(root, "updated", updated);
        k_PushArr(root, "unchanged", unchanged);
        k_PushArr(root, "preserved_modified", preservedModified);
        if (preview)
        {
            root.Set("diff", Json::String(diffReport));
        }
        std::cout << root.Dump() << '\n';
    }
    else
    {
        if (preview)
        {
            std::cout << diffReport;
        }
        else
        {
            std::cout << "Template " << k_TemplateId << "@" << k_TemplateRevision << " -> " << destDir.string()
                      << " (created=" << created.size() << ", updated=" << updated.size()
                      << ", unchanged=" << unchanged.size() << ", preserved=" << preservedModified.size() << ")\n";
        }
    }
    return 0;
}

} // namespace Agni::Cli
