#include "driver/CheckCache.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <map>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "backend/llvm/Targets.hpp"
#include "base/concurrency/WorkerLimits.hpp"
#include "base/concurrency/WorkerPool.hpp"
#include "base/Digest.hpp"
#include "base/FileMetadata.hpp"
#include "cache/CheckManifest.hpp"
#include "cache/InputManifest.hpp"
#include "cache/KeyFile.hpp"
#include "cache/Manifest.hpp"
#include "cache/Products.hpp"
#include "cache/StatIndex.hpp"
#include "driver/Dependencies.hpp"
#include "model/Program.hpp"
#include "model/Unit.hpp"
#include "platform/Environment.hpp"
#include "platform/Files.hpp"
#include "source/FilesystemProbe.hpp"
#include "source/PackagePlan.hpp"
#include "source/ShippedStd.hpp"
#include "source/SourceFile.hpp"
#include "source/SourceLimits.hpp"
#include "support/Fingerprint.hpp"
#include "Target.hpp"

namespace Agni
{
namespace
{
namespace Fs = std::filesystem;

constexpr std::string_view k_CheckCacheNamespace = "check-cache-1";
constexpr std::string_view k_CheckManifestFilename = "check-manifest";
constexpr std::string_view k_CheckMissBucket = "check_miss_reason";

auto AsciiLower(std::string_view text) -> std::string
{
    std::string out;
    out.reserve(text.size());
    for (const char k_Char : text)
    {
        const auto k_Byte = static_cast<unsigned char>(k_Char);
        out.push_back((k_Byte >= 'A' && k_Byte <= 'Z') ? static_cast<char>(k_Byte + ('a' - 'A')) : k_Char);
    }
    return out;
}

auto SetReason(std::string* reasonOut, std::string_view reason) -> bool
{
    if (reasonOut)
    {
        *reasonOut = std::string(reason);
    }
    return false;
}

auto TryCheckManifestLinks(const Fs::path& cacheRoot, const Fs::path& slot) -> std::expected<void, std::string>
{
    if (const auto k_SlotOk = TryCheckCacheLinks(cacheRoot, slot); !k_SlotOk)
    {
        return k_SlotOk;
    }
    auto root = cacheRoot.lexically_normal();
    if (!root.has_filename() && root.has_relative_path())
    {
        root = root.parent_path();
    }
    const Fs::path k_Leaf = slot / k_CheckManifestFilename;
    if (root.is_relative())
    {
        return TryRequireNoLinks({}, root / k_Leaf, "check cache manifest");
    }
    if (root.has_relative_path())
    {
        return TryRequireNoLinks(root.parent_path(), root.filename() / k_Leaf, "check cache manifest");
    }
    return TryRequireNoLinks(root, k_Leaf, "check cache manifest");
}

auto CheckInputFileSizeLimit(std::string_view path) -> uint64_t
{
    if (path.ends_with(".agni"))
    {
        return SourceSizeLimit();
    }
    return std::min<uint64_t>(k_ObjectSizeLimit, std::max<uint64_t>(SourceSizeLimit(), EmbedSizeLimit()));
}

auto EnvFieldValue(const char* name) -> std::string
{
    return TryEnvironmentValue(name).value_or(std::nullopt).value_or("\x01unset");
}

auto BuildCheckContextFields(const CheckCacheRequest& request, StatIndex* statIndex)
    -> std::optional<std::vector<std::string>>
{
    if (!request.m_Noop.m_Target)
    {
        return std::nullopt;
    }
    auto fields = TryNoopContextFields(request.m_Noop, statIndex);
    if (!fields || fields->empty())
    {
        return std::nullopt;
    }
    const std::string k_EffectiveCpu =
        ResolveEffectiveCpuAndFeatures(*request.m_Noop.m_Target, request.m_Noop.m_Cpu, request.m_Noop.m_TargetFeatures,
                                       request.m_Noop.m_Sanitize)
            .first;
    if (k_EffectiveCpu == "native")
    {
        std::string resolvedCpu;
        std::string resolvedFeatures;
        ReadLlvmHostCpu(resolvedCpu, resolvedFeatures);
        if (resolvedCpu.empty() && resolvedFeatures.empty())
        {
            return std::nullopt;
        }
        if (resolvedCpu.empty())
        {
            resolvedCpu = DefaultTargetCpu(*request.m_Noop.m_Target);
        }
        fields->emplace_back("check_resolved_cpu=" + resolvedCpu);
        fields->emplace_back("check_resolved_features=" + resolvedFeatures);
    }
    fields->emplace_back("check_namespace=check-cache-1");
    fields->emplace_back("check_target_name=" + request.m_TargetName);
    fields->emplace_back("check_std_root=" + ShippedStdRoot().string());
    fields->emplace_back("check_std_root_flag=" + request.m_StdRoot.lexically_normal().string());
    for (const char* name : {"AGNI_INTERNAL_EMBED_DIR_LIMIT", "AGNI_INTERNAL_EMBED_DIR_MAX_FILES",
                             "AGNI_INTERNAL_BORROW_DENSE", "AGNI_INTERNAL_BORROW_SMALL", "AGNI_INTERNAL_BORROW_SHARE"})
    {
        fields->emplace_back(std::string(name) + "=" + EnvFieldValue(name));
    }
    return fields;
}

auto BuildCheckPolicyFields(const CheckCacheRequest& request) -> std::vector<std::string>
{
    const std::string k_PreviewPromises =
        TryAgniEnv("PREVIEW_CAPABILITY_PROMISES").value_or(std::nullopt).value_or("\x01unset");
    return {
        "check_lang=" + std::string(LanguageModeName(request.m_LanguageMode)),
        "check_deny_warnings=" + std::string(request.m_DenyWarnings ? "1" : "0"),
        "check_strict=" + std::string(request.m_StrictBuild ? "1" : "0"),
        "check_lint=" + std::string(request.m_LintCheck ? "1" : "0"),
        "check_doc=" + std::string(request.m_DocCheck ? "1" : "0"),
        "check_conventions=" + std::string(request.m_CheckConventions ? "1" : "0"),
        "check_doc_command=" + std::string(request.m_DocCommand ? "1" : "0"),
        "check_unsafe=" + request.m_Noop.m_UnsafeChecks,
        "check_conditions=" + request.m_Noop.m_Conditions,
        "check_borrow_work_scale=" + std::to_string(request.m_Noop.m_BorrowWorkScale),
        "check_error_limit=" + std::to_string(ErrorLimit()),
        "check_preview_capability_promises=" + k_PreviewPromises,
    };
}

auto ElapsedMicros(std::chrono::steady_clock::time_point start) -> uint64_t
{
    const auto k_Now = std::chrono::steady_clock::now();
    if (k_Now <= start)
    {
        return 0;
    }
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(k_Now - start).count());
}
} // namespace

auto ParseCheckCacheMode() -> CheckCacheMode
{
    const auto k_Env = TryEnvironmentValue("AGNI_INTERNAL_CHECK_CACHE").value_or(std::nullopt);
    if (!k_Env || k_Env->empty())
    {
        return CheckCacheMode::Use;
    }
    const std::string k_Mode = AsciiLower(*k_Env);
    if (k_Mode == "off")
    {
        return CheckCacheMode::Off;
    }
    if (k_Mode == "observe")
    {
        return CheckCacheMode::Observe;
    }
    if (k_Mode == "verify")
    {
        return CheckCacheMode::Verify;
    }
    if (k_Mode == "use")
    {
        return CheckCacheMode::Use;
    }
    return CheckCacheMode::Off;
}

auto CheckCacheAllowed(const CheckCacheRequest& request, std::string* reasonOut) -> bool
{
    if (ParseCheckCacheMode() == CheckCacheMode::Off)
    {
        return SetReason(reasonOut, "disabled_off");
    }
    if (request.m_NoIncremental || IncrementalDisabledByEnvironment())
    {
        return SetReason(reasonOut, "no_incremental");
    }
    const auto k_VerifyEnv = TryEnvironmentValue("AGNI_INTERNAL_VERIFY_INCREMENTAL").value_or(std::nullopt);
    if (request.m_VerifyIncremental || k_VerifyEnv == std::optional<std::string>("1"))
    {
        return SetReason(reasonOut, "verify_incremental");
    }
    if (request.m_LintCheck)
    {
        return SetReason(reasonOut, "lint_mode");
    }
    if (request.m_DocCheck || request.m_CheckConventions || request.m_DocCommand)
    {
        return SetReason(reasonOut, "doc_mode");
    }
    if (request.m_HasModels)
    {
        return SetReason(reasonOut, "models_mode");
    }
    if (request.m_HasLayout)
    {
        return SetReason(reasonOut, "layout_mode");
    }
    if (request.m_HasPanicGate)
    {
        return SetReason(reasonOut, "panic_gate");
    }
    if (request.m_HasEmitDeps)
    {
        return SetReason(reasonOut, "emit_deps");
    }
    if (request.m_HasTestModules)
    {
        return SetReason(reasonOut, "test_modules");
    }
    if (request.m_StrictBuild)
    {
        return SetReason(reasonOut, "strict_mode");
    }
    if (request.m_Noop.m_CacheRoot.empty())
    {
        return SetReason(reasonOut, "no_cache_root");
    }
    const auto k_Recheck = TryEnvironmentValue("AGNI_INTERNAL_RECHECK_INSTANCES").value_or(std::nullopt).value_or("");
    const auto k_SparseFault =
        TryEnvironmentValue("AGNI_INTERNAL_BORROW_SPARSE_FAULT").value_or(std::nullopt).value_or("");
    const auto k_PrefetchFault =
        TryEnvironmentValue("AGNI_INTERNAL_PREFETCH_FAULT").value_or(std::nullopt).value_or("");
    const auto k_Crosscheck =
        TryEnvironmentValue("AGNI_INTERNAL_SPARSE_CROSSCHECK").value_or(std::nullopt).value_or("");
    const auto k_Liveness = TryEnvironmentValue("AGNI_INTERNAL_LIVENESS_WORK").value_or(std::nullopt).value_or("");
    const auto k_CloseCheck = TryEnvironmentValue("AGNI_INTERNAL_CLOSE_CHECK").value_or(std::nullopt).value_or("");
    const auto k_TypeScan = TryEnvironmentValue("AGNI_INTERNAL_TYPE_SCAN").value_or(std::nullopt).value_or("");
    if (TryEnvironmentValue("AGNI_INTERNAL_BORROW_FACTS").value_or(std::nullopt) ||
        TryEnvironmentValue("AGNI_INTERNAL_BORROW_LOG").value_or(std::nullopt) || !k_SparseFault.empty() ||
        !k_PrefetchFault.empty() || k_Crosscheck == "1" || k_Liveness == "1" || k_CloseCheck == "1" ||
        k_TypeScan == "1" || TryEnvironmentValue("AGNI_INTERNAL_IR_FAULT").value_or(std::nullopt) ||
        TryEnvironmentValue("AGNI_INTERNAL_IR_FAULT_CGU").value_or(std::nullopt) ||
        TryEnvironmentValue("AGNI_INTERNAL_CACHE_FAULT").value_or(std::nullopt) || k_Recheck == "1" ||
        k_Recheck == "fault")
    {
        return SetReason(reasonOut, "disabled_off");
    }
    if (!request.m_Noop.m_Target || request.m_Noop.m_Toolchain.m_Compiler.empty())
    {
        return SetReason(reasonOut, "context_mismatch");
    }
    if (reasonOut)
    {
        reasonOut->clear();
    }
    return true;
}

auto CheckCacheSlot(const CheckCacheRequest& request) -> Fs::path
{
    std::string key = "agni-check-slot-1\n";
    key += request.m_Noop.m_SourcePath;
    key += '\n';
    key += request.m_Noop.m_ModuleRoot.lexically_normal().string();
    key += '\n';
    if (request.m_Noop.m_Target)
    {
        key += request.m_Noop.m_Target->m_LlvmTriple;
    }
    key += "\nlang=";
    key += LanguageModeName(request.m_LanguageMode);
    key += "\ncond=";
    key += request.m_Noop.m_Conditions;
    key += "\ndeny_warnings=";
    key += request.m_DenyWarnings ? "1" : "0";
    key += "\nunsafe=";
    key += request.m_Noop.m_UnsafeChecks;
    key += "\nscale=";
    key += std::to_string(request.m_Noop.m_BorrowWorkScale);
    key += "\ntarget_name=";
    key += request.m_TargetName;
    if (!request.m_StdRoot.empty())
    {
        key += "\nstd_root=";
        key += request.m_StdRoot.lexically_normal().string();
    }
    if (request.m_Noop.m_SourcePlan)
    {
        key += "\nplan=";
        key += request.m_Noop.m_SourcePlan->m_Identity;
    }
    return Fs::path(k_CheckCacheNamespace) / Fingerprint(key);
}

auto CheckManifestFile(const CheckCacheRequest& request) -> Fs::path
{
    const Fs::path k_Relative = CheckCacheSlot(request) / k_CheckManifestFilename;
    std::error_code ec;
    const auto k_Abs = Fs::absolute(request.m_Noop.m_CacheRoot / k_Relative, ec);
    return ec ? (request.m_Noop.m_CacheRoot / k_Relative) : k_Abs;
}

auto RenderCleanCheckOutput(const CheckCacheRequest& request) -> std::pair<std::string, std::string>
{
    const std::map<std::string, std::string> k_CleanChecks = {
        {"syntax", "passed"}, {"types", "passed"}, {"ownership", "passed"}};
    const Source k_CleanSource{request.m_Noop.m_SourcePath, "", {}};
    std::ostringstream out;
    std::ostringstream err;
    k_CleanSource.Report(request.m_Json, k_CleanChecks, "check", request.m_TargetName, out, err, request.m_DenyWarnings,
                         request.m_DiagnosticVersion);
    return {out.str(), err.str()};
}

auto ProbeCheckCache(const CheckCacheRequest& request, Timings& timings) -> CheckCacheProbeResult
{
    const auto k_Start = std::chrono::steady_clock::now();
    CheckCacheProbeResult result;
    result.m_Mode = ParseCheckCacheMode();
    ++timings.m_CheckProbeAttempts;

    const auto k_Note = [&](std::string_view message)
    {
        if (request.m_ExplainCache)
        {
            result.m_Explain += "[check-cache] ";
            result.m_Explain += message;
            result.m_Explain += '\n';
        }
    };
    const auto k_FinishMiss = [&](std::string_view reason, std::string_view message) -> CheckCacheProbeResult
    {
        result.m_MissReason = std::string(reason);
        timings.RecordReason(k_CheckMissBucket, reason);
        k_Note(message);
        timings.m_CheckValidationUs += ElapsedMicros(k_Start);
        return std::move(result);
    };

    std::string allowReason;
    if (!CheckCacheAllowed(request, &allowReason))
    {
        return k_FinishMiss(allowReason, "check cache skipped: " + allowReason);
    }
    result.m_Eligible = true;

    auto loadedSecret = LoadOrCreateCacheSecret();
    if (!loadedSecret)
    {
        return k_FinishMiss("no_cache_root", "check cache secret failed: " + loadedSecret.error());
    }
    result.m_Secret = *loadedSecret;
    const auto& secret = *result.m_Secret;

    const Fs::path k_Slot = CheckCacheSlot(request);
    if (const auto k_LinksOk = TryCheckManifestLinks(request.m_Noop.m_CacheRoot, k_Slot); !k_LinksOk)
    {
        return k_FinishMiss("no_cache_root", "check cache link check failed: " + k_LinksOk.error());
    }

    const Fs::path k_ManifestPath = CheckManifestFile(request);
    auto recorded = ReadCheckManifest(secret, k_ManifestPath, CheckManifestSizeBound());
    if (!recorded || !recorded->m_CompleteSuccess || recorded->m_Files.empty())
    {
        std::error_code ec;
        const bool k_Exists = Fs::exists(k_ManifestPath, ec) && !ec;
        return k_FinishMiss("manifest_absent", k_Exists ? "check manifest unreadable or invalid" : "no check manifest");
    }

    std::error_code statEc;
    const auto k_StatIndexPath = Fs::absolute(request.m_Noop.m_CacheRoot / "stat-index.v1", statEc);
    if (statEc)
    {
        return k_FinishMiss("no_cache_root", "cannot resolve stat index path: " + statEc.message());
    }
    const bool k_BypassStat = StatIndexBypassed() || result.m_Mode == CheckCacheMode::Verify;
    StatIndex statIndex(secret, k_StatIndexPath, k_BypassStat);
    struct SaveStatIndex
    {
        const StatIndex& m_Index;
        ~SaveStatIndex()
        {
            m_Index.Save();
        }
    } const k_SaveStatIndex{statIndex};

    const auto k_ContextFields = BuildCheckContextFields(request, &statIndex);
    if (!k_ContextFields || !DigestEqual(recorded->m_Context, CheckContextDigest(secret, *k_ContextFields)))
    {
        return k_FinishMiss("context_mismatch", "check request context changed");
    }
    const auto k_PolicyFields = BuildCheckPolicyFields(request);
    if (!DigestEqual(recorded->m_Policy, CheckPolicyDigest(secret, k_PolicyFields)))
    {
        return k_FinishMiss("policy_mismatch", "check policy changed");
    }

    size_t entryIdx = recorded->m_Files.size();
    for (size_t i = 0; i < recorded->m_Files.size(); ++i)
    {
        if (recorded->m_Files[i].m_Path == request.m_Noop.m_SourcePath)
        {
            entryIdx = i;
            break;
        }
    }
    if (entryIdx == recorded->m_Files.size())
    {
        return k_FinishMiss("file_changed", "entry source missing from check manifest");
    }

    uint64_t bytesRead = 0;
    const auto& entryFile = recorded->m_Files[entryIdx];
    bool entryMatched = false;
    std::optional<FileStatMeta> entryStatBefore;
    if (const auto k_CachedEntry =
            statIndex.CachedProductDigest(request.m_Noop.m_SourcePath, SourceSizeLimit(), &entryStatBefore))
    {
        if (k_CachedEntry->m_Size == entryFile.m_Size && DigestEqual(k_CachedEntry->m_Digest, entryFile.m_Digest))
        {
            entryMatched = true;
        }
    }
    if (!entryMatched)
    {
        auto entryRead = ReadBounded(request.m_Noop.m_SourcePath, SourceSizeLimit());
        if (entryRead.m_Status == BoundedRead::Status::Ok)
        {
            bytesRead += entryRead.m_Text.size();
        }
        const bool k_Ok = entryRead.m_Status == BoundedRead::Status::Ok &&
                          entryFile.m_Size == entryRead.m_Text.size() &&
                          DigestEqual(entryFile.m_Digest, ProductDigest(secret, entryRead.m_Text));
        if (entryRead.m_Status == BoundedRead::Status::Ok)
        {
            if (k_Ok)
            {
                statIndex.SeedIfClean(request.m_Noop.m_SourcePath, entryStatBefore, entryRead.m_Text,
                                      entryFile.m_Digest);
            }
            result.m_EntryRead = std::move(entryRead);
        }
        if (!k_Ok)
        {
            timings.m_CheckInputBytesRead += bytesRead;
            return k_FinishMiss("file_changed",
                                "entry source changed or exceeded limit: " + request.m_Noop.m_SourcePath);
        }
    }

    const size_t k_OtherFileCount = recorded->m_Files.size() - 1;
    const size_t k_ItemCount = k_OtherFileCount + recorded->m_Probes.size();
    std::atomic<bool> unchanged{true};
    std::atomic<uint64_t> otherBytesRead{0};
    std::mutex mismatchMu;
    size_t firstMismatch = k_ItemCount;
    std::string mismatchKind;
    std::string mismatchMessage;

    if (k_ItemCount > 0)
    {
        const size_t k_Workers =
            request.m_Noop.m_Jobs ? std::min(request.m_Noop.m_Jobs, k_ItemCount) : DefaultWorkers(k_ItemCount);
        RunPool(k_Workers, k_ItemCount,
                [&](size_t item)
                {
                    bool equal = false;
                    if (item < k_OtherFileCount)
                    {
                        const size_t k_FileIdx = item < entryIdx ? item : item + 1;
                        const auto& file = recorded->m_Files[k_FileIdx];
                        uint64_t fileStreamed = 0;
                        const auto k_Now = statIndex.ProductDigestOf(file.m_Path, CheckInputFileSizeLimit(file.m_Path),
                                                                     nullptr, &fileStreamed);
                        if (fileStreamed > 0)
                        {
                            otherBytesRead.fetch_add(fileStreamed, std::memory_order_relaxed);
                        }
                        equal = k_Now && k_Now->m_Size == file.m_Size && DigestEqual(k_Now->m_Digest, file.m_Digest);
                        if (!equal)
                        {
                            const std::lock_guard<std::mutex> k_Lock(mismatchMu);
                            if (item < firstMismatch)
                            {
                                firstMismatch = item;
                                mismatchKind = "file_changed";
                                mismatchMessage = "source or embedded file changed or exceeded limit: " + file.m_Path;
                            }
                        }
                    }
                    else
                    {
                        const auto& probe = recorded->m_Probes[item - k_OtherFileCount];
                        equal = EvaluateProbe(probe) == probe.m_Result;
                        if (!equal)
                        {
                            const std::lock_guard<std::mutex> k_Lock(mismatchMu);
                            if (item < firstMismatch)
                            {
                                firstMismatch = item;
                                mismatchKind = "probe_changed";
                                mismatchMessage = "probe changed: " + probe.m_Path;
                            }
                        }
                    }
                    if (!equal)
                    {
                        unchanged.store(false, std::memory_order_relaxed);
                    }
                    return equal;
                });
    }

    timings.m_CheckInputBytesRead += bytesRead + otherBytesRead.load(std::memory_order_relaxed);
    if (!unchanged.load(std::memory_order_relaxed))
    {
        return k_FinishMiss(mismatchKind.empty() ? std::string_view("file_changed") : std::string_view(mismatchKind),
                            mismatchMessage.empty() ? "input validation failed" : mismatchMessage);
    }

    if (!request.m_Noop.m_TimingsPath.empty())
    {
        const Fs::path& dest = request.m_Noop.m_TimingsPath;
        bool conflict = false;
        std::string conflictMessage;
        if (!request.m_Noop.m_SourcePlanPath.empty() && SamePath(dest, request.m_Noop.m_SourcePlanPath))
        {
            conflict = true;
            conflictMessage = "timings path conflicts with source plan: " + dest.string();
        }
        if (!conflict && request.m_Noop.m_SourcePlan)
        {
            for (const auto& [k_Id, k_Package] : request.m_Noop.m_SourcePlan->m_Packages)
            {
                (void)k_Id;
                if (!k_Package.m_Entry.empty() && SamePath(dest, k_Package.m_Entry))
                {
                    conflict = true;
                    conflictMessage = "timings path conflicts with package entry: " + dest.string();
                    break;
                }
            }
        }
        if (!conflict)
        {
            std::error_code absent;
            const auto k_DestSize = Fs::file_size(dest, absent);
            if (!absent)
            {
                for (const auto& file : recorded->m_Files)
                {
                    if (file.m_Size == k_DestSize && SamePath(dest, file.m_Path))
                    {
                        conflict = true;
                        conflictMessage = "timings path conflicts with check input: " + dest.string();
                        break;
                    }
                }
            }
            else
            {
                std::error_code existsEc;
                if (Fs::exists(dest, existsEc) || existsEc)
                {
                    conflict = true;
                    conflictMessage = "timings path is not a regular file: " + dest.string();
                }
            }
        }
        if (conflict)
        {
            return k_FinishMiss("context_mismatch", conflictMessage);
        }
    }

    const size_t k_VerifiedFiles = recorded->m_Files.size();
    auto [stdoutText, stderrText] = RenderCleanCheckOutput(request);
    result.m_Hit = CheckCacheHit{std::move(*recorded), std::move(stdoutText), std::move(stderrText)};
    ++timings.m_CheckExactHits;
    k_Note("exact hit (" + std::to_string(k_VerifiedFiles) + " inputs verified)");
    timings.m_CheckValidationUs += ElapsedMicros(k_Start);
    return result;
}

auto PublishCheckCache(const CheckCacheRequest& request, const Program& program, const Source& source,
                       std::optional<Digest>& secret, Timings& timings) -> bool
{
    if (ParseCheckCacheMode() == CheckCacheMode::Off)
    {
        return false;
    }
    if (!source.m_Diagnostics.empty() || !source.m_Warnings.empty())
    {
        return false;
    }
    if (!CheckCacheAllowed(request, nullptr))
    {
        return false;
    }
    if (!secret)
    {
        auto loaded = LoadOrCreateCacheSecret();
        if (!loaded)
        {
            return false;
        }
        secret = *loaded;
    }
    const auto& key = *secret;

    const Fs::path k_Slot = CheckCacheSlot(request);
    if (!TryCheckManifestLinks(request.m_Noop.m_CacheRoot, k_Slot))
    {
        return false;
    }
    if (program.m_Units.empty())
    {
        return false;
    }

    std::vector<InputFile> collected;
    for (const auto& unit : program.m_Units)
    {
        if (!unit || !unit->m_Source)
        {
            return false;
        }
        const auto& unitText = unit->m_Source->m_Text;
        collected.push_back({unit->m_Source->m_Path, unitText.size(), ProductDigest(key, unitText)});
        for (const auto& embedded : unit->m_Embedded)
        {
            collected.push_back({embedded.m_Path, embedded.m_Bytes.size(), ProductDigest(key, embedded.m_Bytes)});
        }
    }

    std::sort(collected.begin(), collected.end(),
              [](const InputFile& left, const InputFile& right)
              {
                  return left.m_Path < right.m_Path;
              });

    std::vector<InputFile> files;
    files.reserve(collected.size());
    for (auto& item : collected)
    {
        if (!files.empty() && files.back().m_Path == item.m_Path)
        {
            if (files.back().m_Size != item.m_Size || !DigestEqual(files.back().m_Digest, item.m_Digest))
            {
                timings.RecordReason(k_CheckMissBucket, "unstable_input");
                return false;
            }
            continue;
        }
        files.push_back(std::move(item));
    }

    const bool k_HasEntry = std::any_of(files.begin(), files.end(),
                                        [&](const InputFile& file)
                                        {
                                            return file.m_Path == request.m_Noop.m_SourcePath;
                                        });
    if (!k_HasEntry)
    {
        timings.RecordReason(k_CheckMissBucket, "unstable_input");
        return false;
    }

    std::vector<InputProbe> probes = UniqueInputProbes(program);
    const size_t k_ItemCount = files.size() + probes.size();
    std::atomic<bool> stable{true};
    std::atomic<uint64_t> bytesRead{0};
    const size_t k_Workers =
        request.m_Noop.m_Jobs ? std::min(request.m_Noop.m_Jobs, k_ItemCount) : DefaultWorkers(k_ItemCount);
    RunPool(k_Workers, k_ItemCount,
            [&](size_t item)
            {
                bool ok = false;
                if (item < files.size())
                {
                    const auto& file = files[item];
                    const auto k_Disk = FileProductDigest(key, file.m_Path, CheckInputFileSizeLimit(file.m_Path));
                    if (k_Disk)
                    {
                        bytesRead.fetch_add(k_Disk->m_Size, std::memory_order_relaxed);
                        ok = k_Disk->m_Size == file.m_Size && DigestEqual(k_Disk->m_Digest, file.m_Digest);
                    }
                }
                else
                {
                    const auto& probe = probes[item - files.size()];
                    ok = EvaluateProbe(probe) == probe.m_Result;
                }
                if (!ok)
                {
                    stable.store(false, std::memory_order_relaxed);
                }
                return ok;
            });
    timings.m_CheckInputBytesRead += bytesRead.load(std::memory_order_relaxed);
    if (!stable.load(std::memory_order_relaxed))
    {
        timings.RecordReason(k_CheckMissBucket, "unstable_input");
        return false;
    }

    const auto k_ContextFields = BuildCheckContextFields(request, nullptr);
    if (!k_ContextFields)
    {
        return false;
    }
    const auto k_PolicyFields = BuildCheckPolicyFields(request);

    CheckManifest manifest;
    manifest.m_Context = CheckContextDigest(key, *k_ContextFields);
    manifest.m_Policy = CheckPolicyDigest(key, k_PolicyFields);
    manifest.m_CompleteSuccess = true;
    manifest.m_Files = std::move(files);
    manifest.m_Probes = std::move(probes);

    const auto k_Formatted = FormatCheckManifest(key, manifest, CheckManifestSizeBound());
    if (!k_Formatted)
    {
        return false;
    }

    const Fs::path k_ManifestPath = CheckManifestFile(request);
    std::error_code dirEc;
    Fs::create_directories(k_ManifestPath.parent_path(), dirEc);
    if (dirEc)
    {
        return false;
    }
    return TryReplaceFileContents(k_ManifestPath, *k_Formatted).has_value();
}
} // namespace Agni
