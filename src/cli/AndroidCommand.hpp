#pragma once

#include <cstdint>
#include <expected>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace Agni::Cli
{

struct AndroidDescriptor
{
    std::string m_AppId;
    std::string m_Namespace;
    std::string m_Name;
    std::string m_LibraryName;
    int64_t m_VersionCode = 0;
    std::string m_VersionName;
    int64_t m_MinSdk = 28;
    std::optional<int64_t> m_TargetSdk;
    std::optional<int64_t> m_CompileSdk;
    std::vector<std::string> m_Abis;
    std::string m_Host;       // "kotlin" | "veyl"
    std::string m_ModuleType; // "app" | "library" | "hybrid"
    std::string m_NativeLibraryPath;
    std::string m_BindingsPath;
    std::string m_LauncherActivity;
    std::vector<std::string> m_EnabledServices;
    std::string m_TemplateId;
    std::string m_TemplateRevision;
};

struct AndroidValidationError
{
    std::string m_Code;
    std::string m_Field;
    std::string m_Message;
};

[[nodiscard]]
auto ParseAndValidateAndroidToml(std::string_view tomlText, std::string_view sourcePath = "android.toml")
    -> std::expected<AndroidDescriptor, std::vector<AndroidValidationError>>;

[[nodiscard]]
auto LoadAndValidateAndroidProject(const std::filesystem::path& projectRoot)
    -> std::expected<AndroidDescriptor, std::vector<AndroidValidationError>>;

[[nodiscard]]
auto RunAndroidCommand(int argc, const char* const* argv) -> int;

[[nodiscard]]
auto TryRunAndroidNewCommand(int argc, const char* const* argv) -> std::optional<int>;

} // namespace Agni::Cli
