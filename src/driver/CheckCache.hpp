#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "base/Digest.hpp"
#include "cache/CheckManifest.hpp"
#include "diagnostics/Diagnostic.hpp"
#include "model/LanguageMode.hpp"
#include "Noop.hpp"
#include "platform/Files.hpp"

namespace Agni
{
struct Program;
struct Source;

enum class CheckCacheMode : uint8_t
{
    Off,
    Observe,
    Verify,
    Use
};

struct CheckCacheRequest
{
    NoopRequest m_Noop;
    LanguageMode m_LanguageMode = LanguageMode::Legacy;
    bool m_DenyWarnings = false;
    bool m_StrictBuild = false;
    bool m_LintCheck = false;
    bool m_DocCheck = false;
    bool m_CheckConventions = false;
    bool m_DocCommand = false;
    bool m_HasModels = false;
    bool m_HasLayout = false;
    bool m_HasPanicGate = false;
    bool m_HasEmitDeps = false;
    bool m_HasTestModules = false;
    bool m_NoIncremental = false;
    bool m_VerifyIncremental = false;
    bool m_ExplainCache = false;
    bool m_Json = false;
    std::string m_TargetName;
    DiagnosticVersion m_DiagnosticVersion = DiagnosticVersion::V11;
    std::filesystem::path m_StdRoot;
};

struct CheckCacheHit
{
    CheckManifest m_Manifest;
    std::string m_Stdout;
    std::string m_Stderr;
};

struct CheckCacheProbeResult
{
    CheckCacheMode m_Mode = CheckCacheMode::Use;
    std::optional<CheckCacheHit> m_Hit;
    std::optional<Digest> m_Secret;
    std::optional<BoundedRead> m_EntryRead;
    std::string m_Explain;
    std::string m_MissReason;
    bool m_Eligible = false;
};

auto ParseCheckCacheMode() -> CheckCacheMode;
auto CheckCacheAllowed(const CheckCacheRequest& request, std::string* reasonOut = nullptr) -> bool;
auto CheckCacheSlot(const CheckCacheRequest& request) -> std::filesystem::path;
auto CheckManifestFile(const CheckCacheRequest& request) -> std::filesystem::path;
auto ProbeCheckCache(const CheckCacheRequest& request, Timings& timings) -> CheckCacheProbeResult;
auto PublishCheckCache(const CheckCacheRequest& request, const Program& program, const Source& source,
                       std::optional<Digest>& secret, Timings& timings) -> bool;
auto RenderCleanCheckOutput(const CheckCacheRequest& request) -> std::pair<std::string, std::string>;
} // namespace Agni
