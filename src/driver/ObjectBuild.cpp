#include "driver/ObjectBuild.hpp"

#include <llvm-c/Analysis.h>

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <iostream>
#include <optional>
#include <random>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h> // IWYU pragma: keep
#else
#include <cerrno>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include "backend/llvm/Emit.hpp"
#include "backend/llvm/LlvmApi.hpp"
#include "backend/llvm/Lower.hpp"
#include "backend/llvm/Ownership.hpp"
#include "backend/llvm/Targets.hpp"
#include "backend/x64/EmitX64.hpp"
#include "diagnostics/Diagnostic.hpp"
#include "diagnostics/Recovery.hpp"
#include "driver/Dependencies.hpp"
#include "driver/FilePlan.hpp"
#include "driver/FileRequest.hpp"
#include "driver/FileSession.hpp"
#include "driver/LlvmSession.hpp"
#include "driver/OutputGuard.hpp"
#include "driver/PartitionPlan.hpp"
#include "ir/ArrayPassing.hpp"
#include "lowering/api/ErrorTraces.hpp"
#include "lowering/api/Options.hpp"
#include "model/BodySummaries.hpp"
#include "model/Program.hpp"
#include "model/SummaryStale.hpp"
#include "NativeTools.hpp"
#include "Noop.hpp"
#include "partition/Partition.hpp"
#include "partition/Reachability.hpp"
#include "platform/Environment.hpp"
#include "platform/Files.hpp"
#include "platform/ProcessTuning.hpp"
#include "Progress.hpp"
#include "source/SourceFile.hpp"
#include "Target.hpp"

namespace Agni
{
namespace Fs = std::filesystem;

namespace
{
auto DetailTimingsPathIfEnabled(const FileRequest& request) -> std::optional<Fs::path>
{
    if (request.m_TimingsPath.empty())
    {
        return std::nullopt;
    }
    const auto k_DetailEnv = TryEnvironmentValue("AGNI_INTERNAL_TIMINGS_DETAIL");
    if (!k_DetailEnv || !*k_DetailEnv || **k_DetailEnv != "1")
    {
        return std::nullopt;
    }
    Fs::path detailPath = request.m_TimingsPath;
    detailPath += ".detail.json";
    return detailPath;
}

auto TryWriteExclusiveBytes(const Fs::path& path, std::string_view bytes, bool& alreadyExists)
    -> std::expected<void, std::string>
{
    alreadyExists = false;
#ifdef _WIN32
    HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                              FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (file == INVALID_HANDLE_VALUE)
    {
        const DWORD k_Err = GetLastError();
        alreadyExists = (k_Err == ERROR_FILE_EXISTS || k_Err == ERROR_ALREADY_EXISTS);
        return std::unexpected("cannot stage " + path.string() + " (error " + std::to_string(k_Err) + ")");
    }
    std::size_t total = 0;
    bool written = true;
    while (written && total < bytes.size())
    {
        DWORD chunk = 0;
        const auto k_Request = static_cast<DWORD>(std::min<std::size_t>(bytes.size() - total, 1U << 20U));
        written = WriteFile(file, bytes.data() + total, k_Request, &chunk, nullptr) && chunk != 0;
        total += chunk;
    }
    written = CloseHandle(file) && written;
#else
    int file = -1;
    do
    {
        file = ::open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0666);
    } while (file < 0 && errno == EINTR);
    if (file < 0)
    {
        alreadyExists = (errno == EEXIST);
        return std::unexpected("cannot stage " + path.string() + ": errno " + std::to_string(errno));
    }
    std::size_t total = 0;
    bool written = true;
    while (written && total < bytes.size())
    {
        const auto k_Chunk = ::write(file, bytes.data() + total, bytes.size() - total);
        if (k_Chunk < 0 && errno == EINTR)
        {
            continue;
        }
        written = k_Chunk > 0;
        total += written ? static_cast<std::size_t>(k_Chunk) : 0;
    }
    written = ::close(file) == 0 && written;
#endif
    if (!written)
    {
        std::error_code ignored;
        Fs::remove(path, ignored);
        return std::unexpected("cannot write staged object " + path.string());
    }
    return {};
}

auto UniqueObjectTempPath(const Fs::path& dir, std::string_view name, std::string_view role, std::uint64_t seq,
                          unsigned int salt) -> Fs::path
{
    return dir / ("." + std::string(name) + ".agni-" + std::string(role) + "-" + std::to_string(NativeProcessId()) +
                  "-" + std::to_string(seq) + "-" + std::to_string(salt) + ".tmp");
}

auto TryStageObjectExclusive(const Fs::path& dir, std::string_view name, std::string_view bytes, std::uint64_t seq)
    -> std::expected<Fs::path, std::string>
{
    std::random_device random;
    std::string lastError = "cannot allocate unique staging file for " + (dir / name).string();
    for (std::size_t attempt = 0; attempt < 32; ++attempt)
    {
        Fs::path candidate = UniqueObjectTempPath(dir, name, "obj", seq, random());
        bool alreadyExists = false;
        auto wr = TryWriteExclusiveBytes(candidate, bytes, alreadyExists);
        if (wr)
        {
            return candidate;
        }
        lastError = wr.error();
        if (!alreadyExists)
        {
            break;
        }
    }
    return std::unexpected(lastError);
}

auto TryBackupObjectExclusive(const Fs::path& dst, std::uint64_t seq) -> std::expected<Fs::path, std::string>
{
    std::random_device random;
    const Fs::path k_Dir = dst.parent_path();
    const std::string k_Name = dst.filename().string();
    for (std::size_t attempt = 0; attempt < 32; ++attempt)
    {
        Fs::path backup = UniqueObjectTempPath(k_Dir, k_Name, "objbak", seq, random());
        std::error_code ec;
        Fs::create_hard_link(dst, backup, ec);
        if (!ec)
        {
            return backup;
        }
        if (ec == std::errc::file_exists)
        {
            continue;
        }
        const auto k_Bytes = TryReadWholeFile(dst);
        if (!k_Bytes)
        {
            return std::unexpected("cannot back up " + dst.string() + ": " + k_Bytes.error());
        }
        bool alreadyExists = false;
        if (auto wr = TryWriteExclusiveBytes(backup, *k_Bytes, alreadyExists); wr)
        {
            return backup;
        }
        else if (!alreadyExists)
        {
            return std::unexpected("cannot back up " + dst.string() + ": " + wr.error());
        }
    }
    return std::unexpected("cannot allocate unique backup file for " + dst.string());
}

auto ParseCanonicalCguObjectIndex(std::string_view filename) -> std::optional<std::size_t>
{
    constexpr std::string_view k_Prefix = "cgu-";
    constexpr std::string_view k_Suffix = ".o";
    if (filename.size() <= k_Prefix.size() + k_Suffix.size() || !filename.starts_with(k_Prefix) ||
        !filename.ends_with(k_Suffix))
    {
        return std::nullopt;
    }
    const std::string_view k_Digits =
        filename.substr(k_Prefix.size(), filename.size() - k_Prefix.size() - k_Suffix.size());
    if (k_Digits.empty() || k_Digits.size() > 18 || (k_Digits.size() > 1 && k_Digits.front() == '0'))
    {
        return std::nullopt;
    }
    for (const char k_Ch : k_Digits)
    {
        if (k_Ch < '0' || k_Ch > '9')
        {
            return std::nullopt;
        }
    }
    std::size_t index = 0;
    const auto [k_Ptr, k_Ec] = std::from_chars(k_Digits.data(), k_Digits.data() + k_Digits.size(), index);
    if (k_Ec != std::errc{} || k_Ptr != k_Digits.data() + k_Digits.size())
    {
        return std::nullopt;
    }
    return index;
}

struct StagedObject
{
    Fs::path m_Dst;
    Fs::path m_Staged;
    Fs::path m_Backup;
    bool m_HadPrior = false;
    bool m_BackupOwned = false;
    bool m_Published = false;

    StagedObject(Fs::path dst, Fs::path staged) : m_Dst(std::move(dst)), m_Staged(std::move(staged))
    {
    }
    StagedObject(const StagedObject&) = delete;
    auto operator=(const StagedObject&) -> StagedObject& = delete;
    StagedObject(StagedObject&& other) noexcept
        : m_Dst(std::move(other.m_Dst)), m_Staged(std::move(other.m_Staged)), m_Backup(std::move(other.m_Backup)),
          m_HadPrior(other.m_HadPrior), m_BackupOwned(other.m_BackupOwned), m_Published(other.m_Published)
    {
        other.m_Staged.clear();
        other.m_Backup.clear();
        other.m_BackupOwned = false;
        other.m_Published = true;
    }
    auto operator=(StagedObject&&) -> StagedObject& = delete;
    ~StagedObject()
    {
        std::error_code ignored;
        if (!m_Staged.empty())
        {
            Fs::remove(m_Staged, ignored);
        }
        if (m_BackupOwned && !m_Backup.empty())
        {
            Fs::remove(m_Backup, ignored);
        }
    }
};
} // namespace

auto EmitObjects(FileSession& session, const FilePlan& filePlan, Program& program, const BodySummaries* summaries)
    -> std::expected<int, SummaryStale>
{
    const auto& fileRequest = session.m_FileRequest;
    auto& source = session.m_Source;
    auto& timings = session.m_Timings;
    // H7.0b (D919): `build --emit-obj` lowers and emits every CGU for the
    // selected profile into the `output` directory as `cgu-<i>.o` (COFF / ELF /
    // Mach-O per the triple) and stops: no store, no runtime object, no link, no
    // no-op manifest. The objects reference the runtime (`agni_panic` ..)
    // undefined; linking them is the caller's (H8 owns cross links). Sequential,
    // one LLVM context per CGU.
    const auto k_Fail = [&](std::string code, std::string message) -> int
    {
        RecordFailure(source, Diagnostic{std::move(code), std::move(message), {0, 0}, source.Locate({0, 0})});
        return 1;
    };
    session.m_Active = "code_generation";
    const Lowering::ErrorTraceScope k_ErrorTraceScope(fileRequest.m_ErrorTraces);
    auto plannedCgus = TryPlanPartition(program, fileRequest.m_OptLevel, ReachabilityOptions{});
    if (!plannedCgus)
    {
        if (plannedCgus.error().m_Kind == ReachabilityError::Kind::SummaryStale)
        {
            return std::unexpected(SummaryStale{});
        }
        return k_Fail("E9000", plannedCgus.error().m_Message);
    }
    if (!source.m_Diagnostics.empty())
    {
        return 1;
    }
    const auto k_Cgus = std::move(*plannedCgus);
    const auto k_ParseOptToggle = [](const char* name) -> std::optional<bool>
    {
        const auto k_Env = TryEnvironmentValue(name);
        if (!k_Env || !*k_Env || (*k_Env)->empty())
        {
            return std::nullopt;
        }
        std::string lower = **k_Env;
        for (char& ch : lower)
        {
            ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
        }
        if (lower == "on" || lower == "1" || lower == "true")
        {
            return true;
        }
        if (lower == "off" || lower == "0" || lower == "false")
        {
            return false;
        }
        return std::nullopt;
    };
    const auto k_TraceEnv = TryEnvironmentValue("AGNI_INTERNAL_OPT_TRACE");
    const bool k_OptTrace = k_TraceEnv && *k_TraceEnv && (**k_TraceEnv == "1" || **k_TraceEnv == "true");
    const bool k_HotReload = filePlan.m_HotReload || fileRequest.m_HotReload || fileRequest.HasEmitKind("dylib");
    LoweringOptions::Debug effectiveDebug = fileRequest.m_DebugLevel;
    if (fileRequest.m_Coverage && effectiveDebug == LoweringOptions::Debug::None)
    {
        effectiveDebug = LoweringOptions::Debug::Lines;
    }
    const LoweringOptions k_LoweringOptions{
        .m_Remap = fileRequest.m_Remap,
        .m_FuzzTarget = std::string(),
        .m_TestFilter = {},
        .m_AbiSymbol = {},
        .m_Debug = effectiveDebug,
        .m_TraceResources = fileRequest.m_TraceResources,
        .m_TypeFault = false,
        .m_WidthFault = false,
        .m_VerifyFault = false,
        .m_FatalFault = false,
        .m_AddressSanitizer = false,
        .m_ThreadSanitizer = false,
        .m_UnsafeChecks = filePlan.m_UnsafeChecks,
        .m_Test = false,
        .m_Bench = false,
        .m_DllExport = k_HotReload && std::string_view(filePlan.m_Selected->m_Os) == "windows",
        .m_Optimize = filePlan.m_Optimize,
        .m_OptTrace = k_OptTrace,
        .m_UseCpuDetectCall = fileRequest.m_OptLevel <= 1 && std::string_view(filePlan.m_Selected->m_Os) == "windows",
        .m_Coverage = fileRequest.m_Coverage,
        .m_HotReload = k_HotReload,
        .m_OptBounds = k_ParseOptToggle("AGNI_INTERNAL_OPT_BOUNDS"),
        .m_OptAggregate = k_ParseOptToggle("AGNI_INTERNAL_OPT_AGGREGATE"),
        .m_OptInduction = k_ParseOptToggle("AGNI_INTERNAL_OPT_INDUCTION"),
        .m_OptRangeProof = k_ParseOptToggle("AGNI_INTERNAL_OPT_RANGE_PROOF"),
        .m_OptAttrs = k_ParseOptToggle("AGNI_INTERNAL_OPT_ATTRS"),
        .m_OptAsync = k_ParseOptToggle("AGNI_INTERNAL_OPT_ASYNC")};
    OutputGuard outputGuard(fileRequest, filePlan.m_SourcePlan.get(), program);
    const auto k_DetailPath = DetailTimingsPathIfEnabled(fileRequest);
    const auto k_CheckObjectTarget = [&](const Fs::path& objPath) -> std::expected<void, std::string>
    {
        if (outputGuard.Protects(objPath))
        {
            return std::unexpected("object output must not overwrite an input source: " + objPath.string());
        }
        if (!fileRequest.m_TimingsPath.empty() && SamePath(objPath, fileRequest.m_TimingsPath))
        {
            return std::unexpected("object output and timings destinations must differ: " + objPath.string());
        }
        if (k_DetailPath && SamePath(objPath, *k_DetailPath))
        {
            return std::unexpected("object output and timings detail destinations must differ: " + objPath.string());
        }
        if (!fileRequest.m_EmitDepsPath.empty() && SamePath(objPath, fileRequest.m_EmitDepsPath))
        {
            return std::unexpected("object output and depfile destinations must differ: " + objPath.string());
        }
        std::error_code stEc;
        const auto k_St = Fs::symlink_status(objPath, stEc);
        if (!stEc && Fs::is_directory(k_St))
        {
            return std::unexpected("object output path is a directory: " + objPath.string());
        }
        return {};
    };
    {
        std::error_code outStEc;
        const auto k_OutSt = Fs::symlink_status(fileRequest.m_Output, outStEc);
        if (!outStEc && Fs::exists(k_OutSt) && !Fs::is_directory(k_OutSt))
        {
            return k_Fail("E9000", "cannot create output directory " + fileRequest.m_Output.string() +
                                       ": path exists and is not a directory");
        }
    }
    for (std::size_t cgu = 0; cgu < k_Cgus.m_Cgus.size(); ++cgu)
    {
        const Fs::path k_ObjPath = fileRequest.m_Output / ("cgu-" + std::to_string(cgu) + ".o");
        if (const auto k_Ok = k_CheckObjectTarget(k_ObjPath); !k_Ok)
        {
            return k_Fail("E0005", k_Ok.error());
        }
    }
    std::error_code dirEc;
    Fs::create_directories(fileRequest.m_Output, dirEc);
    if (dirEc)
    {
        return k_Fail("E9000",
                      "cannot create output directory " + fileRequest.m_Output.string() + ": " + dirEc.message());
    }
    SettleLoweringMemos(program);
    const bool k_AllowFastObj = filePlan.m_BackendKey == "fast" && !fileRequest.m_Coverage && !k_HotReload;
    // Same backend choice as the linking build, which sends every CGU through
    // LLVM under the sink check: the emitted objects stay byte-identical to the
    // stored ones.
    const auto k_SinkCheckEnv = TryEnvironmentValue("AGNI_INTERNAL_SINK_CHECK");
    const bool k_CheckSinksObj = k_SinkCheckEnv && *k_SinkCheckEnv == std::optional<std::string>("1");
    std::optional<LlvmFatalScope> emitObjFatal;
    bool llvmReady = false;
    const auto k_EnsureLlvmReady = [&]() -> bool
    {
        if (llvmReady)
        {
            return true;
        }
        const auto k_ApiRes = TryGetLlvmApi();
        if (!k_ApiRes)
        {
            RecordFailure(source, Diagnostic{"E9000", k_ApiRes.error(), {0, 0}, source.Locate({0, 0})});
            return false;
        }
        emitObjFatal.emplace(**k_ApiRes);
        if (!InitializeLlvmTarget(filePlan.m_Triple))
        {
            RecordFailure(source, Diagnostic{"E9001",
                                             "LLVM object generation failed: no LLVM target "
                                             "for " +
                                                 std::string(filePlan.m_Triple),
                                             {0, 0},
                                             source.Locate({0, 0})});
            return false;
        }
        llvmReady = true;
        return true;
    };
    std::vector<StagedObject> stagedObjects;
    stagedObjects.reserve(k_Cgus.m_Cgus.size());
    const Progress::Scope k_CodegenStage(Progress::Stage::Codegen, k_Cgus.m_Cgus.size());
    for (std::size_t cgu = 0; cgu < k_Cgus.m_Cgus.size(); ++cgu)
    {
        const Progress::Step k_Step(nullptr);
        const std::string k_ObjName = "cgu-" + std::to_string(cgu) + ".o";
        const Fs::path k_ObjPath = fileRequest.m_Output / k_ObjName;
        if (k_AllowFastObj && FastX64Eligible(*filePlan.m_Selected, fileRequest.m_OptLevel, k_LoweringOptions,
                                              k_Cgus.m_Cgus[cgu], false, filePlan.m_ThinLto, k_CheckSinksObj))
        {
            auto fast = EmitCguFastX64(program, k_Cgus, cgu, k_LoweringOptions);
            if (!fast.m_Supported && fast.m_Failure != Lowering::LowerFailureKind::None)
            {
                if (fast.m_Failure == Lowering::LowerFailureKind::SummaryStale)
                {
                    return std::unexpected(SummaryStale{});
                }
                if (fast.m_Failure == Lowering::LowerFailureKind::Diagnostic && fast.m_Diagnostic)
                {
                    const auto& d = *fast.m_Diagnostic;
                    const Source& locSrc = d.m_Source ? *d.m_Source : source;
                    RecordFailure(source, Diagnostic{d.m_Code, d.m_Message, d.m_Span, locSrc.Locate(d.m_Span)});
                    return 1;
                }
                return k_Fail("E9000", fast.m_FallbackReason);
            }
            if (fast.m_Supported)
            {
                auto staged = TryStageObjectExclusive(fileRequest.m_Output, k_ObjName, fast.m_Object, cgu);
                if (!staged)
                {
                    return k_Fail("E9000", staged.error());
                }
                stagedObjects.emplace_back(k_ObjPath, std::move(*staged));
                timings.m_Counters.m_FunctionsLowered += fast.m_Counts.m_Functions;
                timings.m_Counters.m_IrInstructions += fast.m_Counts.m_Instructions;
                ++timings.m_Counters.m_CgusBuilt;
                ++timings.m_Counters.m_FastCgus;
                continue;
            }
        }
        if (!k_EnsureLlvmReady())
        {
            return 1;
        }
        const auto k_ApiRes = TryGetLlvmApi();
        if (!k_ApiRes)
        {
            return k_Fail("E9000", k_ApiRes.error());
        }
        LlvmModule built(**k_ApiRes);
        Lowering::LowerFailureKind failure = Lowering::LowerFailureKind::None;
        Lowering::LowerDiagnostic diag;
        auto lowered =
            LowerToLlvm(program, k_Cgus, cgu, k_LoweringOptions, built.m_Context, false, nullptr, &failure, &diag);
        if (!lowered)
        {
            if (failure == Lowering::LowerFailureKind::SummaryStale)
            {
                return std::unexpected(SummaryStale{});
            }
            if (failure == Lowering::LowerFailureKind::Diagnostic)
            {
                const Source& locSrc = diag.m_Source ? *diag.m_Source : source;
                RecordFailure(source, Diagnostic{diag.m_Code, diag.m_Message, diag.m_Span, locSrc.Locate(diag.m_Span)});
                return 1;
            }
            return k_Fail("E9000", lowered.error());
        }
        built.m_Module = *lowered;
        char* message = nullptr;
        if (built.m_Api.m_LlvmVerifyModule(built.m_Module, LLVMReturnStatusAction, &message))
        {
            return k_Fail("E9000", "internal compiler error: LLVM rejected the generated IR: " +
                                       TakeLlvmMessage(built.m_Api, message, "no diagnostic") + "; please report");
        }
        if (message)
        {
            built.m_Api.m_LlvmDisposeMessage(message);
        }
        const auto k_Emitted = EmitObject(built.m_Module,
                                          {filePlan.m_Triple,
                                           filePlan.m_Optimize,
                                           true,
                                           k_CheckSinksObj,
                                           false,
                                           false,
                                           false,
                                           LlvmTargetCpu(filePlan.m_Build),
                                           LlvmTargetFeatures(filePlan.m_Build),
                                           fileRequest.m_OptLevel,
                                           filePlan.m_ThinLto,
                                           false,
                                           false,
                                           false,
                                           false,
                                           false,
                                           PgoMode::Off,
                                           {},
                                           {},
                                           TargetCodeModel::Default,
                                           fileRequest.m_Coverage},
                                          DriverLlvmPool());
        if (!k_Emitted.m_Error.empty())
        {
            return k_Fail("E9001", "LLVM object generation failed: " + k_Emitted.m_Error);
        }
        auto staged = TryStageObjectExclusive(fileRequest.m_Output, k_ObjName, k_Emitted.m_Object, cgu);
        if (!staged)
        {
            return k_Fail("E9000", staged.error());
        }
        stagedObjects.emplace_back(k_ObjPath, std::move(*staged));
        ++timings.m_Counters.m_CgusBuilt;
        ++timings.m_Counters.m_LlvmCgus;
    }
    // Back up the prior generation before committing any object so a mid-publish
    // failure restores the previous directory state intact.
    for (std::size_t i = 0; i < stagedObjects.size(); ++i)
    {
        auto& item = stagedObjects[i];
        std::error_code stEc;
        const auto k_St = Fs::symlink_status(item.m_Dst, stEc);
        if (stEc && stEc != std::errc::no_such_file_or_directory)
        {
            return k_Fail("E9000", "cannot inspect object destination " + item.m_Dst.string() + ": " + stEc.message());
        }
        if (!stEc && Fs::is_directory(k_St))
        {
            return k_Fail("E0005", "object output path is a directory: " + item.m_Dst.string());
        }
        if (!stEc && Fs::exists(k_St))
        {
            auto backup = TryBackupObjectExclusive(item.m_Dst, i);
            if (!backup)
            {
                return k_Fail("E9000", backup.error());
            }
            item.m_Backup = std::move(*backup);
            item.m_HadPrior = true;
            item.m_BackupOwned = true;
        }
    }
    for (std::size_t i = 0; i < stagedObjects.size(); ++i)
    {
        auto& item = stagedObjects[i];
        const Fs::path k_StagedPath = item.m_Staged;
        item.m_Staged.clear();
        if (auto pub = TryPublishFile(k_StagedPath, item.m_Dst); !pub)
        {
            std::string errorMessage = pub.error();
            for (std::size_t rollbackIdx = i; rollbackIdx > 0; --rollbackIdx)
            {
                auto& prev = stagedObjects[rollbackIdx - 1];
                if (!prev.m_Published)
                {
                    continue;
                }
                if (prev.m_HadPrior)
                {
                    const Fs::path k_BackupPath = prev.m_Backup;
                    prev.m_Backup.clear();
                    prev.m_BackupOwned = false;
                    if (auto restore = TryPublishFile(k_BackupPath, prev.m_Dst); !restore)
                    {
                        errorMessage += "; rollback failed for " + prev.m_Dst.string() + ": " + restore.error();
                    }
                }
                else
                {
                    std::error_code rmEc;
                    Fs::remove(prev.m_Dst, rmEc);
                }
                prev.m_Published = false;
            }
            return k_Fail("E9000", errorMessage);
        }
        item.m_Published = true;
    }
    stagedObjects.clear();
    // Retire superseded `cgu-<n>.o` products only after the new generation is
    // fully published; unrelated files and non-canonical names stay untouched.
    {
        std::error_code iterEc;
        std::vector<Fs::path> staleObjects;
        for (Fs::directory_iterator it(fileRequest.m_Output, iterEc), end; !iterEc && it != end; it.increment(iterEc))
        {
            const Fs::path k_EntryPath = it->path();
            const auto k_Index = ParseCanonicalCguObjectIndex(k_EntryPath.filename().string());
            if (!k_Index || *k_Index < k_Cgus.m_Cgus.size())
            {
                continue;
            }
            std::error_code stEc;
            const auto k_St = Fs::symlink_status(k_EntryPath, stEc);
            if (stEc || k_St.type() != Fs::file_type::regular)
            {
                continue;
            }
            if (outputGuard.Protects(k_EntryPath) ||
                (!fileRequest.m_TimingsPath.empty() && SamePath(k_EntryPath, fileRequest.m_TimingsPath)) ||
                (k_DetailPath && SamePath(k_EntryPath, *k_DetailPath)) ||
                (!fileRequest.m_EmitDepsPath.empty() && SamePath(k_EntryPath, fileRequest.m_EmitDepsPath)))
            {
                continue;
            }
            staleObjects.push_back(k_EntryPath);
        }
        for (const auto& stale : staleObjects)
        {
            std::error_code rmEc;
            Fs::remove(stale, rmEc);
        }
    }
    session.m_Checks["code_generation"] = "passed";
    if (!fileRequest.m_TimingsPath.empty())
    {
        timings.m_Counters.m_InstanceVerdictHits = program.m_InstanceVerdictCheckerHits;
        timings.m_Counters.m_InstanceVerdictMisses = program.m_InstanceVerdictCheckerMisses;
        timings.m_Counters.m_SplitSurfaceCutoffs = summaries ? summaries->m_SplitSurfaceCutoffs : 0;
        timings.m_Counters.m_SplitSurfaceInvalidations = summaries ? summaries->m_SplitSurfaceInvalidations : 0;
        timings.m_Counters.m_SummaryViewEdges = program.m_SummaryViewEdges;
        const bool k_LlvmLoaded = NativeTools::IsLlvmMapped();
        if (auto wr = TryWriteWholeFile(fileRequest.m_TimingsPath, timings.Json(k_LlvmLoaded)); !wr)
        {
            return k_Fail("E9000", wr.error());
        }
        if (auto wr = timings.WriteCompanionDetail(fileRequest.m_TimingsPath, k_LlvmLoaded); !wr)
        {
            return k_Fail("E9000", wr.error());
        }
    }
    if (!fileRequest.m_EmitDepsPath.empty())
    {
        if (auto dep = WriteDepfile(fileRequest, fileRequest.m_Output.string(),
                                    CollectDependencies(fileRequest, program, session.m_Models != nullptr, {}));
            !dep)
        {
            return k_Fail("E9000", dep.error());
        }
    }
    Progress::Stop();
    source.Report(fileRequest.m_Json, session.m_Checks, "build", fileRequest.m_Target, std::cout, std::cerr, false,
                  fileRequest.m_Version);
    if (!fileRequest.m_Json)
    {
        std::cout << "Emitted " << k_Cgus.m_Cgus.size() << " object(s) to " << fileRequest.m_Output.string() << '\n';
    }
    return 0;
}
} // namespace Agni
