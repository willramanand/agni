#include "driver/EmitBatch.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <expected>
#include <filesystem>
#include <iostream>
#include <iterator>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "backend/IrFailure.hpp"
#include "backend/llvm/Emit.hpp"
#include "backend/llvm/LlvmApi.hpp"
#include "backend/llvm/OptReport.hpp"
#include "backend/llvm/SinkCheck.hpp"
#include "backend/llvm/Targets.hpp"
#include "backend/x64/EmitX64.hpp"
#include "base/concurrency/AdmissionBudget.hpp"
#include "base/concurrency/WorkerLimits.hpp"
#include "base/concurrency/WorkerPool.hpp"
#include "cache/CguKeys.hpp"
#include "cache/Products.hpp"
#include "config.hpp"
#include "diagnostics/Diagnostic.hpp"
#include "diagnostics/Recovery.hpp"
#include "driver/CguArtifacts.hpp"
#include "driver/Dependencies.hpp"
#include "driver/EmitSourceMap.hpp"
#include "driver/EmitUnit.hpp"
#include "driver/FilePlan.hpp"
#include "driver/FileRequest.hpp"
#include "driver/FileSession.hpp"
#include "driver/IrFaultPlan.hpp"
#include "driver/LlvmSession.hpp"
#include "driver/OutputGuard.hpp"
#include "driver/OutputPlan.hpp"
#include "driver/PartitionPlan.hpp"
#include "ffi/CHeader.hpp"
#include "ir/ArrayPassing.hpp"
#include "lowering/api/Emit.hpp"
#include "lowering/api/ErrorTraces.hpp"
#include "lowering/api/Options.hpp"
#include "lowering/TextEmission.hpp"
#include "model/Function.hpp"
#include "model/Interface.hpp"
#include "model/Program.hpp"
#include "model/SummaryStale.hpp"
#include "NativeTools.hpp"
#include "Noop.hpp"
#include "partition/CrossUnitCost.hpp"
#include "partition/Partition.hpp"
#include "partition/QueryIndex.hpp"
#include "partition/Reachability.hpp"
#include "platform/Crash.hpp"
#include "platform/Environment.hpp"
#include "platform/Files.hpp"
#include "Progress.hpp"
#include "source/SourceFile.hpp"
#include "StageTimer.hpp"
#include "support/count/ParseCount.hpp"
#include "support/json_escape/JsonEscape.hpp"
#include "Target.hpp"

namespace Agni
{
namespace
{
auto MakeCrashEnvelope(FileSession& session, IrFault fault) -> CrashEnvelope
{
    const auto& fileRequest = session.m_FileRequest;
    auto& source = session.m_Source;
    const auto& active = session.m_Active;
    const auto& checks = session.m_Checks;
    // D24: from here to the object, an LLVM fatal error or a crash ends the
    // process with this E9001 report, formatted now so the handlers only write
    // it.
    const auto k_ReportText = [&](const std::string& message)
    {
        auto failed = checks;
        failed[active] = "failed";
        source.m_Diagnostics.push_back({"E9001", message, {0, 0}, std::nullopt});
        std::ostringstream text;
        source.Report(fileRequest.m_Json, failed, "build", fileRequest.m_Target, text, text, false,
                      fileRequest.m_Version);
        source.m_Diagnostics.pop_back();
        return text.str();
    };
    CrashEnvelope envelope;
    envelope.m_Fd = fileRequest.m_Json ? 1 : 2;
    envelope.m_Json = fileRequest.m_Json;
    envelope.m_RefaultForTest = fault == IrFault::LlvmFatalRefault;
    envelope.m_Crash = k_ReportText("internal compiler error: compiler crashed during code generation; "
                                    "please report");
    const std::string k_ReasonMark = "@agni-llvm-reason@";
    const auto k_Fatal = k_ReportText("internal compiler error: LLVM failed: " + k_ReasonMark + "; please report");
    const auto k_ReasonAt = k_Fatal.find(k_ReasonMark);
    envelope.m_FatalPrefix = k_Fatal.substr(0, k_ReasonAt);
    envelope.m_FatalSuffix = k_Fatal.substr(k_ReasonAt + k_ReasonMark.size());

    return envelope;
}

auto CguWeight(const FileRequest& fileRequest, const Partition& cgus, std::size_t cguIndex) -> std::uint64_t
{
    std::uint64_t weight = 0;
    for (const auto& entry : cgus.m_Cgus[cguIndex].m_Fns)
    {
        const Function& f = *entry.m_Function;
        if ((f.m_Test && !fileRequest.m_TestBuild) ||
            (f.m_Bench && !fileRequest.m_BenchBuild && !fileRequest.m_TestBuild) ||
            f.m_CAbi == Function::CAbi::Extern || f.m_Builtin)
        {
            continue;
        }
        const std::uint64_t k_Span =
            f.m_Span.m_End > f.m_Span.m_Start ? static_cast<std::uint64_t>(f.m_Span.m_End - f.m_Span.m_Start) : 0;
        weight += k_Span + 64;
    }
    return weight;
}

auto IsDirectoryTarget(const std::filesystem::path& target) -> bool
{
    const std::string k_Str = target.string();
    if (!k_Str.empty() && (k_Str.back() == '/' || k_Str.back() == '\\'))
    {
        return true;
    }
    std::error_code ec;
    return std::filesystem::is_directory(target, ec) && !ec;
}

auto DetailTimingsPathIfEnabled(const FileRequest& request) -> std::optional<std::filesystem::path>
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
    std::filesystem::path detailPath = request.m_TimingsPath;
    detailPath += ".detail.json";
    return detailPath;
}

auto PreflightPlannedOutputs(const std::vector<std::filesystem::path>& plannedPaths, OutputGuard& outputGuard,
                             const FileRequest& request, std::string_view label,
                             const std::vector<std::filesystem::path>& extraBlocked = {}, bool checkOptReport = true)
    -> std::expected<void, std::string>
{
    namespace Fs = std::filesystem;
    const auto k_DetailPath = DetailTimingsPathIfEnabled(request);
    for (std::size_t i = 0; i < plannedPaths.size(); ++i)
    {
        const auto& path = plannedPaths[i];
        if (path.empty())
        {
            continue;
        }
        if (outputGuard.Protects(path))
        {
            return std::unexpected(std::string(label) + " must not overwrite an input source: " + path.string());
        }
        if (!request.m_Output.empty() && SamePath(path, request.m_Output))
        {
            return std::unexpected(std::string(label) + " and output destinations must differ: " + path.string());
        }
        if (!request.m_TimingsPath.empty() && SamePath(path, request.m_TimingsPath))
        {
            return std::unexpected(std::string(label) + " and timings destinations must differ: " + path.string());
        }
        if (k_DetailPath && SamePath(path, *k_DetailPath))
        {
            return std::unexpected(std::string(label) +
                                   " and timings detail destinations must differ: " + path.string());
        }
        if (!request.m_EmitDepsPath.empty() && SamePath(path, request.m_EmitDepsPath))
        {
            return std::unexpected(std::string(label) + " and depfile destinations must differ: " + path.string());
        }
        if (!request.m_HeaderPath.empty() && SamePath(path, request.m_HeaderPath))
        {
            return std::unexpected(std::string(label) +
                                   " and emitted header destinations must differ: " + path.string());
        }
        if (checkOptReport && !request.m_OptimizationReportPath.empty() &&
            SamePath(path, request.m_OptimizationReportPath))
        {
            return std::unexpected(std::string(label) +
                                   " and optimization report destinations must differ: " + path.string());
        }
        for (const auto& blocked : extraBlocked)
        {
            if (!blocked.empty() && SamePath(path, blocked))
            {
                return std::unexpected(std::string(label) +
                                       " destination conflicts with another output: " + path.string());
            }
        }
        for (std::size_t j = 0; j < i; ++j)
        {
            if (!plannedPaths[j].empty() && SamePath(path, plannedPaths[j]))
            {
                return std::unexpected(std::string(label) +
                                       " destination collides with another planned artifact: " + path.string());
            }
        }
        std::error_code stEc;
        const auto k_St = Fs::symlink_status(path, stEc);
        if (!stEc && Fs::is_directory(k_St))
        {
            return std::unexpected(std::string(label) + " path is a directory: " + path.string());
        }
    }
    return {};
}

struct PlannedArtifactWrite
{
    std::filesystem::path m_Path;
    std::string m_Content;
};

auto PlanArtifactOutputs(const std::filesystem::path& target, std::size_t cguCount,
                         const std::vector<CguOutcome>& outcomes, bool isAsm) -> std::vector<PlannedArtifactWrite>
{
    namespace Fs = std::filesystem;
    std::vector<PlannedArtifactWrite> planned;
    if (target.empty() || cguCount == 0)
    {
        return planned;
    }
    const std::string_view k_Ext = isAsm ? ".s" : ".ll";
    const bool k_IsDir = IsDirectoryTarget(target);
    if (k_IsDir)
    {
        for (std::size_t cgu = 0; cgu < cguCount; ++cgu)
        {
            const std::string& content = isAsm ? outcomes[cgu].m_Assembly : outcomes[cgu].m_OptIr;
            if (content.empty())
            {
                continue;
            }
            planned.push_back({target / ("cgu-" + std::to_string(cgu) + std::string(k_Ext)), content});
        }
        return planned;
    }
    if (cguCount == 1)
    {
        const std::string& content = isAsm ? outcomes[0].m_Assembly : outcomes[0].m_OptIr;
        planned.push_back({target, content});
        return planned;
    }
    std::string combined;
    const Fs::path k_Stem = target.parent_path() / target.stem();
    for (std::size_t cgu = 0; cgu < cguCount; ++cgu)
    {
        const std::string& content = isAsm ? outcomes[cgu].m_Assembly : outcomes[cgu].m_OptIr;
        if (content.empty())
        {
            continue;
        }
        Fs::path cguPath = k_Stem;
        cguPath += ".cgu-" + std::to_string(cgu) + std::string(k_Ext);
        planned.push_back({cguPath, content});
        combined += "; === CGU " + std::to_string(cgu) + " ===\n";
        combined += content;
        if (combined.back() != '\n')
        {
            combined += '\n';
        }
    }
    planned.push_back({target, std::move(combined)});
    return planned;
}

auto WritePlannedArtifactOutputs(const std::vector<PlannedArtifactWrite>& planned,
                                 std::vector<std::string>& writtenPaths) -> std::expected<void, std::string>
{
    namespace Fs = std::filesystem;
    for (const auto& item : planned)
    {
        const Fs::path k_Parent = item.m_Path.parent_path();
        if (!k_Parent.empty())
        {
            std::error_code ec;
            Fs::create_directories(k_Parent, ec);
            if (ec)
            {
                return std::unexpected("cannot create output directory " + k_Parent.string() + ": " + ec.message());
            }
        }
        if (auto wr = TryWriteWholeFile(item.m_Path, item.m_Content); !wr)
        {
            return std::unexpected(wr.error());
        }
        writtenPaths.push_back(item.m_Path.string());
    }
    return {};
}

auto EmitStemFor(const FileRequest& req) -> std::string
{
    if (!req.m_Output.empty())
    {
        return req.m_Output.stem().string();
    }
    return req.m_Input.stem().string();
}

auto EmitBaseDirFor(const FileRequest& req) -> std::filesystem::path
{
    if (!req.m_EmitDir.empty())
    {
        return req.m_EmitDir;
    }
    if (!req.m_Output.empty())
    {
        const auto k_Parent = req.m_Output.parent_path();
        if (!k_Parent.empty())
        {
            return k_Parent;
        }
    }
    return std::filesystem::current_path();
}

auto ObjectExtFor(const FilePlan& filePlan) -> std::string_view
{
    return (filePlan.m_Selected && std::string_view(filePlan.m_Selected->m_Os) == "windows") ? ".obj" : ".o";
}

auto ParseOptToggleEnv(const char* name) -> std::optional<bool>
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
}
} // namespace

auto WriteHotReloadSidecar(const FileRequest& fileRequest, const FilePlan& filePlan, const Program& program)
    -> std::expected<void, std::string>
{
    namespace Fs = std::filesystem;
    const auto k_Exports = CollectHotReloadExports(program);
    std::string json;
    json += "{\"schema_version\":\"1.0\",\"abi_version\":1,\"library\":";
    Support::AppendJsonString(json, fileRequest.m_Output.generic_string());
    json += ",\"target\":";
    Support::AppendJsonString(json, filePlan.m_Selected ? std::string_view(filePlan.m_Selected->m_Name)
                                                        : std::string_view(fileRequest.m_Target));
    json += ",\"exports\":[";
    for (std::size_t i = 0; i < k_Exports.size(); ++i)
    {
        if (i != 0)
        {
            json.push_back(',');
        }
        Support::AppendJsonString(json, k_Exports[i]);
    }
    json += "]}\n";

    const Fs::path k_Sidecar =
        fileRequest.m_Output.parent_path() / (fileRequest.m_Output.stem().string() + ".hotreload.json");
    std::vector<Fs::path> plannedPaths{k_Sidecar};
    std::optional<Fs::path> emitSidecar;
    if (!fileRequest.m_EmitDir.empty())
    {
        const Fs::path k_EmitSidecar =
            fileRequest.m_EmitDir / (fileRequest.m_Output.stem().string() + ".hotreload.json");
        if (!SamePath(k_Sidecar, k_EmitSidecar))
        {
            emitSidecar = k_EmitSidecar;
            plannedPaths.push_back(k_EmitSidecar);
        }
    }
    OutputGuard outputGuard(fileRequest, filePlan.m_SourcePlan.get(), program);
    if (const auto k_Ok = PreflightPlannedOutputs(plannedPaths, outputGuard, fileRequest, "hot-reload sidecar"); !k_Ok)
    {
        return std::unexpected(k_Ok.error());
    }
    if (auto wr = TryWriteWholeFile(k_Sidecar, json); !wr)
    {
        return std::unexpected(wr.error());
    }
    if (emitSidecar)
    {
        std::error_code ec;
        Fs::create_directories(fileRequest.m_EmitDir, ec);
        if (ec)
        {
            return std::unexpected("cannot create --emit-dir " + fileRequest.m_EmitDir.string() + ": " + ec.message());
        }
        if (auto wr = TryWriteWholeFile(*emitSidecar, json); !wr)
        {
            return std::unexpected(wr.error());
        }
    }
    return {};
}

auto PublishRequestedEmitArtifacts(FileSession& session, const FilePlan& filePlan, const Program& program,
                                   const Partition& cgus, const LoweringOptions& loweringOptions,
                                   const std::vector<CguOutcome>& outcomes) -> std::expected<bool, SummaryStale>
{
    namespace Fs = std::filesystem;
    const auto& fileRequest = session.m_FileRequest;
    auto& source = session.m_Source;
    const auto k_Fail = [&](const std::string& message) -> bool
    {
        RecordFailure(source, Diagnostic{"E9000", message, {0, 0}, source.Locate({0, 0})});
        return false;
    };

    const bool k_WantMir = fileRequest.HasEmitKind("mir");
    const bool k_WantLlvmIr = fileRequest.HasEmitKind("llvm-ir");
    const bool k_WantAsm = fileRequest.HasEmitKind("asm");
    const bool k_WantObj = fileRequest.HasEmitKind("obj");
    if (!k_WantMir && !k_WantLlvmIr && !k_WantAsm && !k_WantObj)
    {
        return true;
    }

    const std::size_t k_CguCount = cgus.m_Cgus.size();
    const std::string k_Stem = EmitStemFor(fileRequest);
    const Fs::path k_OutDir = EmitBaseDirFor(fileRequest);
    const bool k_NeedDir =
        !fileRequest.m_EmitDir.empty() || k_WantObj || (!fileRequest.m_EmitStdout && !fileRequest.m_Json);

    std::vector<EmitArtifactBlocks> jsonArtifacts;
    std::string mirText;
    std::string llvmIrText;
    std::string asmText;
    struct PlannedEmitRef
    {
        Fs::path m_Path;
        const std::string* m_Bytes = nullptr;
    };
    std::vector<PlannedEmitRef> plannedObjects;

    const auto k_AppendText = [](std::string& dst, const std::string& chunk, std::size_t cgu, std::size_t count)
    {
        if (count > 1)
        {
            dst += "; === CGU " + std::to_string(cgu) + " ===\n";
        }
        dst += chunk;
        if (!dst.empty() && dst.back() != '\n')
        {
            dst.push_back('\n');
        }
    };

    for (const auto& kind : fileRequest.m_EmitKinds)
    {
        if (kind == "mir")
        {
            std::vector<EmitSourceBlock> blocks;
            for (std::size_t cgu = 0; cgu < k_CguCount; ++cgu)
            {
                auto res = Lowering::EmitMirWithSourceMap(program, cgus, cgu, loweringOptions);
                if (!res.Ok())
                {
                    if (res.SummaryStale())
                    {
                        return std::unexpected(SummaryStale{});
                    }
                    if (res.HasDiagnostic() && res.m_Diagnostic)
                    {
                        const auto& d = *res.m_Diagnostic;
                        const Source& locSrc = d.m_Source ? *d.m_Source : source;
                        RecordFailure(source, Diagnostic{d.m_Code, d.m_Message, d.m_Span, locSrc.Locate(d.m_Span)});
                        return false;
                    }
                    return k_Fail(res.m_Message.empty() ? "MIR emission failed" : res.m_Message);
                }
                k_AppendText(mirText, res.m_Text, cgu, k_CguCount);
                for (auto& b : res.m_Blocks)
                {
                    blocks.push_back(
                        {std::move(b.m_File), b.m_Line, b.m_Col, std::move(b.m_Symbol), std::move(b.m_Text)});
                }
            }
            if (fileRequest.m_Json)
            {
                jsonArtifacts.push_back({"mir", std::move(blocks)});
            }
        }
        else if (kind == "llvm-ir")
        {
            std::vector<EmitSourceBlock> blocks;
            for (std::size_t cgu = 0; cgu < k_CguCount && cgu < outcomes.size(); ++cgu)
            {
                k_AppendText(llvmIrText, outcomes[cgu].m_OptIr, cgu, k_CguCount);
                if (fileRequest.m_Json)
                {
                    auto cguBlocks = ParseLlvmIrSourceMapBlocks(outcomes[cgu].m_OptIr);
                    blocks.insert(blocks.end(), std::make_move_iterator(cguBlocks.begin()),
                                  std::make_move_iterator(cguBlocks.end()));
                }
            }
            if (fileRequest.m_Json)
            {
                jsonArtifacts.push_back({"llvm-ir", std::move(blocks)});
            }
        }
        else if (kind == "asm")
        {
            std::vector<EmitSourceBlock> blocks;
            for (std::size_t cgu = 0; cgu < k_CguCount && cgu < outcomes.size(); ++cgu)
            {
                k_AppendText(asmText, outcomes[cgu].m_Assembly, cgu, k_CguCount);
                if (fileRequest.m_Json)
                {
                    auto cguBlocks = ParseAsmSourceMapBlocks(outcomes[cgu].m_Assembly);
                    blocks.insert(blocks.end(), std::make_move_iterator(cguBlocks.begin()),
                                  std::make_move_iterator(cguBlocks.end()));
                }
            }
            if (fileRequest.m_Json)
            {
                jsonArtifacts.push_back({"asm", std::move(blocks)});
            }
        }
        else if (kind == "obj")
        {
            const std::string_view k_Ext = ObjectExtFor(filePlan);
            if (k_CguCount == 1 && !outcomes.empty() && !outcomes[0].m_Object.empty())
            {
                plannedObjects.push_back({k_OutDir / (k_Stem + std::string(k_Ext)), &outcomes[0].m_Object});
            }
            else
            {
                for (std::size_t cgu = 0; cgu < k_CguCount && cgu < outcomes.size(); ++cgu)
                {
                    if (outcomes[cgu].m_Object.empty())
                    {
                        continue;
                    }
                    plannedObjects.push_back({k_OutDir / (k_Stem + ".cgu-" + std::to_string(cgu) + std::string(k_Ext)),
                                              &outcomes[cgu].m_Object});
                }
            }
        }
    }

    // Preflight the COMPLETE planned artifact set before creating directories
    // or writing any file so a late conflict leaves zero earlier outputs modified.
    std::vector<Fs::path> plannedPaths;
    plannedPaths.reserve(plannedObjects.size() + 4);
    for (const auto& obj : plannedObjects)
    {
        plannedPaths.push_back(obj.m_Path);
    }
    const bool k_EmitSourceMapJson = fileRequest.m_Json && !jsonArtifacts.empty();
    const bool k_WriteSourceMapFile = k_EmitSourceMapJson && !fileRequest.m_EmitDir.empty();
    const Fs::path k_JsonPath = k_OutDir / (k_Stem + ".json");
    if (k_WriteSourceMapFile)
    {
        plannedPaths.push_back(k_JsonPath);
    }
    std::vector<PlannedEmitRef> plannedTextFiles;
    if (!k_EmitSourceMapJson && !fileRequest.m_EmitStdout)
    {
        for (const auto& kind : fileRequest.m_EmitKinds)
        {
            if (kind == "mir")
            {
                const Fs::path k_Path = k_OutDir / (k_Stem + ".mir");
                plannedPaths.push_back(k_Path);
                plannedTextFiles.push_back({k_Path, &mirText});
            }
            else if (kind == "llvm-ir")
            {
                const Fs::path k_Path = k_OutDir / (k_Stem + ".ll");
                plannedPaths.push_back(k_Path);
                plannedTextFiles.push_back({k_Path, &llvmIrText});
            }
            else if (kind == "asm")
            {
                const Fs::path k_Path = k_OutDir / (k_Stem + ".s");
                plannedPaths.push_back(k_Path);
                plannedTextFiles.push_back({k_Path, &asmText});
            }
        }
    }
    if (!plannedPaths.empty())
    {
        OutputGuard outputGuard(fileRequest, filePlan.m_SourcePlan.get(), program);
        if (const auto k_Ok = PreflightPlannedOutputs(plannedPaths, outputGuard, fileRequest, "emit artifact"); !k_Ok)
        {
            return k_Fail(k_Ok.error());
        }
    }
    if (k_NeedDir && !k_OutDir.empty() && !plannedPaths.empty())
    {
        std::error_code dirEc;
        Fs::create_directories(k_OutDir, dirEc);
        if (dirEc)
        {
            return k_Fail("cannot create emit directory " + k_OutDir.string() + ": " + dirEc.message());
        }
    }
    for (const auto& obj : plannedObjects)
    {
        if (auto wr = TryWriteWholeFile(obj.m_Path, *obj.m_Bytes); !wr)
        {
            return k_Fail(wr.error());
        }
    }

    if (k_EmitSourceMapJson)
    {
        const std::string k_Json =
            jsonArtifacts.size() == 1
                ? FormatEmitSourceMapJson(jsonArtifacts[0].m_Kind, fileRequest.m_Target, fileRequest.m_OptLevel,
                                          jsonArtifacts[0].m_Blocks)
                : FormatMultiEmitSourceMapJson(fileRequest.m_Target, fileRequest.m_OptLevel, jsonArtifacts);
        if (k_WriteSourceMapFile)
        {
            if (auto wr = TryWriteWholeFile(k_JsonPath, k_Json); !wr)
            {
                return k_Fail(wr.error());
            }
        }
        std::cout.write(k_Json.data(), static_cast<std::streamsize>(k_Json.size()));
        std::cout.flush();
        return true;
    }

    if (fileRequest.m_EmitStdout)
    {
        const std::size_t k_TextCount = (k_WantMir ? std::size_t{1} : std::size_t{0}) +
                                        (k_WantLlvmIr ? std::size_t{1} : std::size_t{0}) +
                                        (k_WantAsm ? std::size_t{1} : std::size_t{0});
        for (const auto& kind : fileRequest.m_EmitKinds)
        {
            const std::string* content = nullptr;
            if (kind == "mir")
            {
                content = &mirText;
            }
            else if (kind == "llvm-ir")
            {
                content = &llvmIrText;
            }
            else if (kind == "asm")
            {
                content = &asmText;
            }
            if (!content)
            {
                continue;
            }
            if (k_TextCount > 1)
            {
                std::cout << "; === " << kind << " ===\n";
            }
            std::cout.write(content->data(), static_cast<std::streamsize>(content->size()));
            if (!content->empty() && content->back() != '\n')
            {
                std::cout.put('\n');
            }
        }
        std::cout.flush();
        return true;
    }

    for (const auto& textFile : plannedTextFiles)
    {
        if (auto wr = TryWriteWholeFile(textFile.m_Path, *textFile.m_Bytes); !wr)
        {
            return k_Fail(wr.error());
        }
    }
    return true;
}

auto EmitCheckArtifacts(FileSession& session, const FilePlan& filePlan, Program& program)
    -> std::expected<int, SummaryStale>
{
    const auto& fileRequest = session.m_FileRequest;
    auto& source = session.m_Source;
    auto& timings = session.m_Timings;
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
    const bool k_WantsLlvmIr = fileRequest.HasEmitKind("llvm-ir");
    const bool k_WantsAsm = fileRequest.HasEmitKind("asm");
    const bool k_WantsObj = fileRequest.HasEmitKind("obj");
    const bool k_WantsMir = fileRequest.HasEmitKind("mir");
    const bool k_NeedLlvm = k_WantsLlvmIr || k_WantsAsm || k_WantsObj;
    const bool k_WantsSourceMapJson = fileRequest.m_Json && (k_WantsMir || k_WantsLlvmIr || k_WantsAsm);

    LoweringOptions::Debug effectiveDebug = fileRequest.m_DebugLevel;
    if ((fileRequest.m_Coverage || (k_WantsSourceMapJson && (k_WantsLlvmIr || k_WantsAsm))) &&
        effectiveDebug == LoweringOptions::Debug::None)
    {
        effectiveDebug = LoweringOptions::Debug::Lines;
    }
    const auto k_TraceEnv = TryEnvironmentValue("AGNI_INTERNAL_OPT_TRACE");
    const bool k_OptTrace = k_TraceEnv && *k_TraceEnv && (**k_TraceEnv == "1" || **k_TraceEnv == "true");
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
        .m_AddressSanitizer = filePlan.m_AddressSanitizer,
        .m_ThreadSanitizer = filePlan.m_ThreadSanitizer,
        .m_UnsafeChecks = filePlan.m_UnsafeChecks,
        .m_Test = false,
        .m_Bench = false,
        .m_DllExport = false,
        .m_Optimize = filePlan.m_Optimize,
        .m_OptTrace = k_OptTrace,
        .m_UseCpuDetectCall = fileRequest.m_OptLevel <= 1 && std::string_view(filePlan.m_Selected->m_Os) == "windows",
        .m_Coverage = fileRequest.m_Coverage,
        .m_HotReload = filePlan.m_HotReload,
        .m_OptBounds = ParseOptToggleEnv("AGNI_INTERNAL_OPT_BOUNDS"),
        .m_OptAggregate = ParseOptToggleEnv("AGNI_INTERNAL_OPT_AGGREGATE"),
        .m_OptInduction = ParseOptToggleEnv("AGNI_INTERNAL_OPT_INDUCTION"),
        .m_OptRangeProof = ParseOptToggleEnv("AGNI_INTERNAL_OPT_RANGE_PROOF"),
        .m_OptAttrs = ParseOptToggleEnv("AGNI_INTERNAL_OPT_ATTRS"),
        .m_OptAsync = ParseOptToggleEnv("AGNI_INTERNAL_OPT_ASYNC")};

    SettleLoweringMemos(program);
    std::vector<CguOutcome> outcomes(k_Cgus.m_Cgus.size());
    if (k_NeedLlvm)
    {
        const auto k_ApiRes = TryGetLlvmApi();
        if (!k_ApiRes)
        {
            return k_Fail("E9000", k_ApiRes.error());
        }
        const LlvmFatalScope k_FatalScope(**k_ApiRes);
        if (!InitializeLlvmTarget(filePlan.m_Triple))
        {
            return k_Fail("E9001",
                          "LLVM object generation failed: no LLVM target for " + std::string(filePlan.m_Triple));
        }
        const IrFaultPlan k_FaultPlan;
        const std::filesystem::path k_EmptyPath;
        const Digest k_EmptySecret{};
        const UnitEmission k_Emission{fileRequest, filePlan,      k_FaultPlan, program,       k_Cgus,
                                      k_EmptyPath, k_EmptyPath,   k_EmptyPath, k_EmptySecret, false,
                                      0,           k_WantsLlvmIr, k_WantsObj};
        for (std::size_t cgu = 0; cgu < k_Cgus.m_Cgus.size(); ++cgu)
        {
            (void)k_Emission.EmitLlvm(cgu, k_LoweringOptions, false, outcomes[cgu]);
            if (outcomes[cgu].m_SummaryStale)
            {
                return std::unexpected(SummaryStale{});
            }
            if (const auto& diag = outcomes[cgu].m_Diagnostic)
            {
                const Source& locSrc = diag->m_Source ? *diag->m_Source : source;
                RecordFailure(source,
                              Diagnostic{diag->m_Code, diag->m_Message, diag->m_Span, locSrc.Locate(diag->m_Span)});
                return 1;
            }
            if (const auto& internalError = outcomes[cgu].m_InternalError)
            {
                return k_Fail("E9000", *internalError);
            }
            if (!outcomes[cgu].m_VerifyError.empty())
            {
                return k_Fail("E9000", "internal compiler error: LLVM rejected the generated IR: " +
                                           outcomes[cgu].m_VerifyError + "; please report");
            }
            if (!outcomes[cgu].m_EmitError.empty())
            {
                return k_Fail("E9001", "LLVM object generation failed: " + outcomes[cgu].m_EmitError);
            }
            timings.m_Stages["llvm_ir"] += outcomes[cgu].m_LlvmIrMs;
            timings.m_Stages["object_generation"] += outcomes[cgu].m_ObjectGenerationMs;
            timings.m_Stages["llvm_passes"] += outcomes[cgu].m_LlvmPassesMs;
            timings.m_Stages["llvm_mc_emit"] += outcomes[cgu].m_LlvmMcEmitMs;
            timings.m_Counters.m_FunctionsLowered += outcomes[cgu].m_Counts.m_Functions;
            timings.m_Counters.m_IrInstructions += outcomes[cgu].m_Counts.m_Instructions;
            ++timings.m_Counters.m_CgusBuilt;
            ++timings.m_Counters.m_LlvmCgus;
        }
    }
    const auto k_Pub = PublishRequestedEmitArtifacts(session, filePlan, program, k_Cgus, k_LoweringOptions, outcomes);
    if (!k_Pub)
    {
        return std::unexpected(k_Pub.error());
    }
    if (!*k_Pub)
    {
        return 1;
    }
    session.m_Checks["code_generation"] = "passed";
    if (!fileRequest.m_TimingsPath.empty())
    {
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
        if (auto dep = WriteDepfile(fileRequest, fileRequest.m_EmitDepsPath.string(),
                                    CollectDependencies(fileRequest, program, session.m_Models != nullptr, {}));
            !dep)
        {
            return k_Fail("E9000", dep.error());
        }
    }
    Progress::Stop();
    if (!(fileRequest.m_EmitStdout && !fileRequest.m_Json) && !k_WantsSourceMapJson)
    {
        source.Report(fileRequest.m_Json, session.m_Checks, "check", fileRequest.m_Target, std::cout, std::cerr,
                      fileRequest.m_DenyWarnings, fileRequest.m_Version);
    }
    else if (!source.m_Warnings.empty())
    {
        source.Report(false, session.m_Checks, "check", fileRequest.m_Target, std::cerr, std::cerr,
                      fileRequest.m_DenyWarnings, fileRequest.m_Version);
    }
    return 0;
}

auto EmissionBatch::Run(FileSession& session, std::optional<Progress::Scope>& codegenStage) const
    -> std::expected<void, SummaryStale>
{
    const auto& fileRequest = session.m_FileRequest;
    auto& source = session.m_Source;
    auto& timings = session.m_Timings;
    const auto k_Fault = m_FaultPlan.Mode();
    const auto k_CguCount = m_Cgus.m_Cgus.size();
    const bool k_Copying = m_Cgus.m_CrossUnitInline;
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
    const bool k_WantsMirEmit = fileRequest.HasEmitKind("mir");
    const bool k_WantsLlvmIrEmit = fileRequest.HasEmitKind("llvm-ir");
    const bool k_WantsAsmEmit = fileRequest.HasEmitKind("asm");
    const bool k_WantsObjEmit = fileRequest.HasEmitKind("obj");
    const bool k_WantsEmitSourceMapJson = fileRequest.m_Json && (k_WantsMirEmit || k_WantsLlvmIrEmit || k_WantsAsmEmit);
    const bool k_HotReload = m_FilePlan.m_HotReload || fileRequest.m_HotReload || fileRequest.HasEmitKind("dylib");
    LoweringOptions::Debug effectiveDebug = fileRequest.m_DebugLevel;
    if ((fileRequest.m_Coverage || (k_WantsEmitSourceMapJson && (k_WantsLlvmIrEmit || k_WantsAsmEmit))) &&
        effectiveDebug == LoweringOptions::Debug::None)
    {
        effectiveDebug = LoweringOptions::Debug::Lines;
    }
    const LoweringOptions k_LoweringOptions{
        .m_Remap = fileRequest.m_Remap,
        .m_FuzzTarget =
            m_FilePlan.m_Fuzzer ? FuzzTargetFunction(m_Program, fileRequest.m_FuzzTarget)->m_LinkName : std::string(),
        .m_TestFilter = fileRequest.m_TestFilter,
        .m_AbiSymbol = m_LibraryHeader.m_AbiSymbol,
        .m_Debug = effectiveDebug,
        .m_TraceResources = fileRequest.m_TraceResources,
        .m_TypeFault = k_Fault == IrFault::Type,
        .m_WidthFault = k_Fault == IrFault::Width,
        .m_VerifyFault = k_Fault == IrFault::Verify,
        .m_FatalFault = LlvmFatalFault(k_Fault),
        .m_AddressSanitizer = m_FilePlan.m_AddressSanitizer,
        .m_ThreadSanitizer = m_FilePlan.m_ThreadSanitizer,
        .m_UnsafeChecks = m_FilePlan.m_UnsafeChecks,
        .m_Test = fileRequest.m_TestBuild,
        .m_Bench = fileRequest.m_BenchBuild,
        .m_DllExport =
            (fileRequest.m_LibraryKind == "shared" || fileRequest.m_LibraryKind == "reloadable" || k_HotReload) &&
            std::string_view(m_FilePlan.m_Selected->m_Os) == "windows",
        .m_Optimize = m_FilePlan.m_Optimize,
        .m_OptTrace = k_OptTrace,
        .m_UseCpuDetectCall = fileRequest.m_OptLevel <= 1 && std::string_view(m_FilePlan.m_Selected->m_Os) == "windows",
        .m_Coverage = fileRequest.m_Coverage,
        .m_HotReload = k_HotReload,
        .m_OptBounds = k_ParseOptToggle("AGNI_INTERNAL_OPT_BOUNDS"),
        .m_OptAggregate = k_ParseOptToggle("AGNI_INTERNAL_OPT_AGGREGATE"),
        .m_OptInduction = k_ParseOptToggle("AGNI_INTERNAL_OPT_INDUCTION"),
        .m_OptRangeProof = k_ParseOptToggle("AGNI_INTERNAL_OPT_RANGE_PROOF"),
        .m_OptAttrs = k_ParseOptToggle("AGNI_INTERNAL_OPT_ATTRS"),
        .m_OptAsync = k_ParseOptToggle("AGNI_INTERNAL_OPT_ASYNC")};
    const auto k_SinkCheckEnv = TryEnvironmentValue("AGNI_INTERNAL_SINK_CHECK");
    const bool k_CheckSinksEnabled = k_SinkCheckEnv && *k_SinkCheckEnv == std::optional<std::string>("1");
    const std::filesystem::path& optIrTarget = fileRequest.m_EmitOptIrPath;
    const bool k_CaptureOptIr = !optIrTarget.empty() || k_WantsLlvmIrEmit;
    const bool k_ForceLlvm = fileRequest.WantsOptInspection() || m_FilePlan.m_PgoMode != PgoMode::Off ||
                             k_WantsLlvmIrEmit || k_WantsAsmEmit || fileRequest.m_Coverage || k_HotReload;
    // A module LLVM rejects is a compiler bug (E9000): reported with a bounded
    // excerpt, its text (TextSink: the built module discards local names) kept,
    // bounded, as the slot's one failed-module.ll.
    const auto k_Reject = [&](const std::string& diagnostic, const std::string& text)
    {
        const auto k_Dump = FailedIrPath(m_Cache);
        std::string saved;
        if (auto wr = TryWriteWholeFile(m_StagedIr, text); !wr)
        {
            saved = "; IR not saved: " + wr.error();
        }
        else if (auto pub = TryPublishFile(m_StagedIr, k_Dump); !pub)
        {
            saved = "; IR not saved: " + pub.error();
        }
        else
        {
            saved = "; IR saved to " + k_Dump.string();
        }
        const auto k_Excerpt = IrErrorExcerpt(diagnostic, m_StagedIr.string(), k_Dump.filename().string());
        RecordFailure(source, Diagnostic{"E9000",
                                         "internal compiler error: LLVM rejected the generated IR: " +
                                             (k_Excerpt.empty() ? std::string("no diagnostic") : k_Excerpt) + saved +
                                             "; please report",
                                         {0, 0},
                                         source.Locate({0, 0})});
    };
    auto envelope = MakeCrashEnvelope(session, k_Fault);
    // Nothing to build (every object reused, the executable stale or missing), OR
    // every missed CGU handled by fast_x64: LLVM-C.dll is loaded lazily ONLY when
    // at least one CGU requires LLVM!
    std::optional<CrashGuard> crashGuard;
    std::optional<LlvmFatalScope> fatalScope;
    if (!m_Artifacts.m_Misses.empty())
    {
        const StageScope k_Setup("lowering_setup");
        crashGuard.emplace(std::move(envelope));
        SettleLoweringMemos(m_Program);
    }
    // Test-only: AGNI_INTERNAL_IR_FAULT_CGU=k moves the llvm-fatal / llvm-crash /
    // llvm-abort fault into CGU k (an index past the last injects nothing).
    // Default: llvm-fatal in the entry CGU, crash and abort in CGU 0.
    std::size_t crashCgu = 0;
    std::size_t fatalCgu = static_cast<std::size_t>(std::find_if(m_Cgus.m_Cgus.begin(), m_Cgus.m_Cgus.end(),
                                                                 [](const Cgu& unit)
                                                                 {
                                                                     return unit.m_Entry;
                                                                 }) -
                                                    m_Cgus.m_Cgus.begin());
    if (const auto k_ChosenEnv = TryEnvironmentValue("AGNI_INTERNAL_IR_FAULT_CGU"); k_ChosenEnv && *k_ChosenEnv)
    {
        if (const auto k_Index = Agni::ParseCount(**k_ChosenEnv))
        {
            crashCgu = fatalCgu = *k_Index;
        }
    }
    std::vector<CguOutcome> outcomes(k_CguCount);
    const auto k_OptionsFor = [&](std::size_t cgu)
    {
        auto options = k_LoweringOptions;
        options.m_FatalFault = LlvmFatalFault(k_Fault) && cgu == fatalCgu;
        return options;
    };
    const UnitEmission k_Emission{fileRequest, m_FilePlan,     m_FaultPlan,   m_Program, m_Cgus,
                                  m_Staging,   m_StagedIr,     m_StagedIrs,   m_Secret,  k_CheckSinksEnabled,
                                  crashCgu,    k_CaptureOptIr, k_WantsObjEmit};
    const auto k_BuildCgu = [&](std::size_t cgu, bool runSlowSpin)
    {
        return k_Emission.EmitLlvm(cgu, k_OptionsFor(cgu), runSlowSpin, outcomes[cgu]);
    };
    codegenStage.emplace(Progress::Stage::Codegen, m_Artifacts.m_Misses.size());
    Progress::Add(Progress::g_State.m_Cached, k_CguCount - m_Artifacts.m_Misses.size());
    if (!m_Artifacts.m_Misses.empty())
    {
        // R10.3: schedule missed CGUs in Longest Processing Time first (LPT) order
        // across all opt levels so heavy instance shards or large modules never
        // tail the pool.
        std::vector<std::uint64_t> missWeights(m_Cgus.m_Cgus.size(), 0);
        for (const std::size_t k_Cgu : m_Artifacts.m_Misses)
        {
            missWeights[k_Cgu] = CguWeight(fileRequest, m_Cgus, k_Cgu);
        }
        std::stable_sort(m_Artifacts.m_Misses.begin(), m_Artifacts.m_Misses.end(),
                         [&](std::size_t a, std::size_t b)
                         {
                             return missWeights[a] > missWeights[b];
                         });

        // Phase 5A: partition missed CGUs into fast_x64 candidates vs LLVM CGUs.
        // Run fast_x64 first without touching LLVM-C.dll; any CGU that hits an
        // unsupported construct seamlessly joins `llvm_misses`.
        const bool k_AllowFast = m_FilePlan.m_BackendKey == "fast" && k_Fault == IrFault::None && !k_ForceLlvm;
        std::vector<std::size_t> fastCandidates;
        std::vector<std::size_t> llvmMisses;
        for (const std::size_t k_Cgu : m_Artifacts.m_Misses)
        {
            if (k_AllowFast && FastX64Eligible(*m_FilePlan.m_Selected, fileRequest.m_OptLevel, k_OptionsFor(k_Cgu),
                                               m_Cgus.m_Cgus[k_Cgu], fileRequest.m_EmitLlvm, m_FilePlan.m_ThinLto,
                                               k_CheckSinksEnabled))
            {
                fastCandidates.push_back(k_Cgu);
            }
            else
            {
                llvmMisses.push_back(k_Cgu);
            }
        }
        bool slowSpinDone = false;
        timings.Measure(
            "cgu_codegen",
            [&]
            {
                if (!fastCandidates.empty())
                {
                    const std::size_t k_FastWorkers =
                        DefaultCodegenWorkers(fastCandidates.size(), fileRequest.m_OptLevel, fileRequest.m_Jobs);
                    RunPoolEx(
                        k_FastWorkers, fastCandidates.size(),
                        PoolRunOptions{"codegen_fast", ResourceClass::FastCodegen, true, false, 1, 4, true, nullptr},
                        [&](std::size_t idx)
                        {
                            const std::size_t k_Cgu = fastCandidates[idx];
                            auto& outcome = outcomes[k_Cgu];
                            const auto k_Started = std::chrono::steady_clock::now();
                            auto res = EmitCguFastX64(m_Program, m_Cgus, k_Cgu, k_OptionsFor(k_Cgu));
                            if (!res.m_Supported && res.m_Failure != Lowering::LowerFailureKind::None)
                            {
                                if (res.m_Failure == Lowering::LowerFailureKind::SummaryStale)
                                {
                                    outcome.m_SummaryStale = true;
                                    return false;
                                }
                                if (res.m_Failure == Lowering::LowerFailureKind::Diagnostic && res.m_Diagnostic)
                                {
                                    outcome.m_Diagnostic = std::move(res.m_Diagnostic);
                                    return false;
                                }
                                outcome.m_InternalError = std::move(res.m_FallbackReason);
                                return false;
                            }
                            if (res.m_Supported)
                            {
                                double spinMs = 0.0;
                                if (k_Cgu == m_Artifacts.m_Misses.front())
                                {
                                    const auto k_SpinStarted = std::chrono::steady_clock::now();
                                    RunSlowIrHook();
                                    spinMs = ElapsedMs(k_SpinStarted);
                                }
                                const Progress::Step k_Step(nullptr);
                                if (auto wr = TryWriteWholeFile(m_Staging / ObjectName(k_Cgu), res.m_Object); !wr)
                                {
                                    outcome.m_InternalError = wr.error();
                                    return false;
                                }
                                if (k_WantsObjEmit)
                                {
                                    outcome.m_Object = res.m_Object;
                                }
                                outcome.m_Digest = ProductDigest(m_Secret, res.m_Object);
                                outcome.m_Size = res.m_Object.size();
                                outcome.m_Counts = std::move(res.m_Counts);
                                outcome.m_LlvmIrMs = res.m_LoweringMs + spinMs;
                                outcome.m_ObjectGenerationMs = res.m_EmitMs;
                                outcome.m_FastX64Ms = ElapsedMs(k_Started);
                                outcome.m_FastUsed = true;
                                outcome.m_Ran = true;
                            }
                            else
                            {
                                outcome.m_FastFallbackReason = std::move(res.m_FallbackReason);
                            }
                            return true;
                        });
                    bool fastFailed = false;
                    for (const unsigned long long k_Cgu : fastCandidates)
                    {
                        if (outcomes[k_Cgu].m_SummaryStale || outcomes[k_Cgu].m_Diagnostic.has_value() ||
                            outcomes[k_Cgu].m_InternalError.has_value())
                        {
                            // Do not fall back to LLVM on a stale summary or internal lowering
                            // error.
                            fastFailed = true;
                        }
                        else if (!outcomes[k_Cgu].m_FastUsed)
                        {
                            llvmMisses.push_back(k_Cgu);
                        }
                        else if (k_Cgu == m_Artifacts.m_Misses.front())
                        {
                            slowSpinDone = true;
                        }
                    }
                    if (fastFailed)
                    {
                        llvmMisses.clear();
                    }
                }
                if (!llvmMisses.empty())
                {
                    // Lazy LLVM-C.dll load + target setup ONLY when needed!
                    {
                        const StageScope k_LlvmSetup("cgu_codegen.llvm_setup");
                        const auto k_ApiRes = TryGetLlvmApi();
                        if (!k_ApiRes)
                        {
                            RecordFailure(source, Diagnostic{"E9000", k_ApiRes.error(), {0, 0}, source.Locate({0, 0})});
                            return;
                        }
                        fatalScope.emplace(**k_ApiRes);
                        InitializeLlvmTarget(m_FilePlan.m_Triple);
                        if (m_FilePlan.m_Fuzzer)
                        {
                            // D81: the `sancov-module` options are process-global cl::opts.
                            InitializeFuzzerCoverage();
                        }
                    }
                    std::stable_sort(llvmMisses.begin(), llvmMisses.end(),
                                     [&](std::size_t a, std::size_t b)
                                     {
                                         return missWeights[a] > missWeights[b];
                                     });
                    const std::size_t k_Workers =
                        DefaultCodegenWorkers(llvmMisses.size(), fileRequest.m_OptLevel, fileRequest.m_Jobs);
                    if (k_Workers > 1)
                    {
                        WarmLlvmParallelEmit({m_FilePlan.m_Triple,
                                              m_FilePlan.m_Optimize,
                                              true,
                                              false,
                                              m_FilePlan.m_AddressSanitizer,
                                              m_FilePlan.m_Fuzzer,
                                              m_FilePlan.m_ThreadSanitizer,
                                              LlvmTargetCpu(m_FilePlan.m_Build),
                                              LlvmTargetFeatures(m_FilePlan.m_Build),
                                              fileRequest.m_OptLevel,
                                              m_FilePlan.m_ThinLto,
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
                    }
                    // Codegen lowers recursive AST/ConstEval/Borrow/Type graphs sized for
                    // the 256 MiB frontend stack (matching `-j 1`); use RunPoolEx with
                    // m_FrontendStack = true so parallel `-j N` builds never overflow an
                    // 8 MiB worker stack while participating in cooperative admission.
                    RunPoolEx(
                        k_Workers, llvmMisses.size(),
                        PoolRunOptions{"codegen_llvm", ResourceClass::LlvmCodegen, true, false, 1, 1, false, nullptr},
                        [&](std::size_t idx)
                        {
                            const std::size_t k_Cgu = llvmMisses[idx];
                            const Progress::Step k_Step(nullptr);
                            return k_BuildCgu(k_Cgu, !slowSpinDone && idx == 0);
                        });
                }
            });
        // Report stale summaries and internal errors before scheduled outcome
        // checks so skipped LLVM/pool CGUs (!outcome.ran) never mask an earlier or
        // later failure.
        if (!source.m_Diagnostics.empty())
        {
            return {};
        }
        for (const std::size_t k_Cgu : m_Artifacts.m_Misses)
        {
            if (outcomes[k_Cgu].m_SummaryStale)
            {
                return std::unexpected(SummaryStale{});
            }
        }
        for (const std::size_t k_Cgu : m_Artifacts.m_Misses)
        {
            if (const auto& diag = outcomes[k_Cgu].m_Diagnostic)
            {
                const auto& d = *diag;
                const Source& locSrc = d.m_Source ? *d.m_Source : source;
                RecordFailure(source, Diagnostic{d.m_Code, d.m_Message, d.m_Span, locSrc.Locate(d.m_Span)});
                return {};
            }
        }
        for (const std::size_t k_Cgu : m_Artifacts.m_Misses)
        {
            if (const auto& internalError = outcomes[k_Cgu].m_InternalError)
            {
                RecordFailure(source, Diagnostic{"E9000", *internalError, {0, 0}, source.Locate({0, 0})});
                return {};
            }
        }
        std::vector<std::size_t> copyKeyMisses;
        if (k_Copying)
        {
            copyKeyMisses.reserve(m_Artifacts.m_Misses.size());
        }
        for (const unsigned long long k_Cgu : m_Artifacts.m_Misses)
        {
            const auto& outcome = outcomes[k_Cgu];
            timings.m_Stages["llvm_ir"] += outcome.m_LlvmIrMs;
            timings.m_Stages["object_generation"] += outcome.m_ObjectGenerationMs;
            timings.m_Stages["llvm_passes"] += outcome.m_LlvmPassesMs;
            timings.m_Stages["llvm_mc_emit"] += outcome.m_LlvmMcEmitMs;
            if (outcome.m_FastX64Ms > 0)
            {
                timings.m_Stages["fast_x64"] += outcome.m_FastX64Ms;
            }
            if (k_CheckSinksEnabled)
            {
                timings.m_Stages["sink_check"] += outcome.m_SinkCheckMs;
            }
            timings.m_Counters.m_FunctionsLowered += outcome.m_Counts.m_Functions;
            timings.m_Counters.m_IrInstructions += outcome.m_Counts.m_Instructions;
            if (!outcome.m_ParseError.empty())
            {
                k_Reject(outcome.m_ParseError, outcome.m_FaultedText);
                return {};
            }
            if (!outcome.m_VerifyError.empty())
            {
                auto text = LlvmIr(m_Program, m_Cgus, k_Cgu, k_OptionsFor(k_Cgu));
                if (!text.Ok())
                {
                    if (text.SummaryStale())
                    {
                        return std::unexpected(SummaryStale{});
                    }
                    if (text.HasDiagnostic() && text.m_Diagnostic)
                    {
                        const auto& d = *text.m_Diagnostic;
                        const Source& locSrc = d.m_Source ? *d.m_Source : source;
                        RecordFailure(source, Diagnostic{d.m_Code, d.m_Message, d.m_Span, locSrc.Locate(d.m_Span)});
                        return {};
                    }
                    RecordFailure(source, Diagnostic{"E9000", text.m_Message, {0, 0}, source.Locate({0, 0})});
                    return {};
                }
                k_Reject("error: " + outcome.m_VerifyError, text.m_Text);
                return {};
            }
            if (!outcome.m_SinkMismatch.empty())
            {
                // A disagreement is a compiler bug whatever its class; a class the
                // audit already knows is named so it never reads as a new one.
                const auto k_Known = KnownSinkDifference(outcome.m_SinkMismatch);
                std::string message = "internal compiler error: IR sinks disagree: ";
                if (!k_Known.empty())
                {
                    message += "known " + k_Known + ": ";
                }
                message += outcome.m_SinkMismatch;
                message += "; please report";
                RecordFailure(source, Diagnostic{"E9000", std::move(message), {0, 0}, source.Locate({0, 0})});
                return {};
            }
            if (!outcome.m_EmitError.empty())
            {
                fatalScope.reset();
                crashGuard.reset();
                RecordFailure(source, Diagnostic{"E9001",
                                                 "LLVM object generation failed: " + outcome.m_EmitError,
                                                 {0, 0},
                                                 source.Locate({0, 0})});
                return {};
            }
            if (!outcome.m_Ran)
            {
                // Unreachable: a CGU is skipped only above a failed one, reported
                // above.
                RecordFailure(source, Diagnostic{"E9000",
                                                 "internal compiler error: CGU " + std::to_string(k_Cgu) +
                                                     " was not built; please report",
                                                 {0, 0},
                                                 source.Locate({0, 0})});
                return {};
            }
            m_Artifacts.m_Digests[k_Cgu] = outcome.m_Digest;
            m_Artifacts.m_Sizes[k_Cgu] = outcome.m_Size;
            m_Artifacts.m_Objects[k_Cgu] = m_Staging / ObjectName(k_Cgu);
            ++timings.m_Counters.m_CgusBuilt;
            if (outcome.m_FastUsed)
            {
                ++timings.m_Counters.m_FastCgus;
            }
            else
            {
                ++timings.m_Counters.m_LlvmCgus;
            }
            if (k_Copying)
            {
                m_Artifacts.m_Callees[k_Cgu].emplace(outcome.m_Counts.m_CrossUnitCallees);
                copyKeyMisses.push_back(static_cast<std::size_t>(k_Cgu));
            }
        }
        if (k_Copying && !copyKeyMisses.empty())
        {
            const StageScope k_CopyScope("cgu_codegen.copy_keys");
            const std::size_t k_CopyWorkers = fileRequest.m_Jobs ? std::min(fileRequest.m_Jobs, copyKeyMisses.size())
                                                                 : DefaultWorkers(copyKeyMisses.size());
            if (const auto k_Precomputed = PrecomputeInterfaceSurfaces(m_Program, k_CopyWorkers); !k_Precomputed)
            {
                std::fprintf(stderr, "internal error: %s\n", k_Precomputed.error().c_str());
                std::fflush(stderr);
                std::abort();
            }
            for (std::size_t u = 0; u < m_Program.m_Units.size(); ++u)
            {
                (void)m_UnitInput(u);
            }
            if (k_CopyWorkers <= 1 || copyKeyMisses.size() < 4)
            {
                CopyKeyMemo copyMemo;
                for (const std::size_t k_Cgu : copyKeyMisses)
                {
                    const auto& callees = m_Artifacts.m_Callees[k_Cgu];
                    if (!callees.has_value())
                    {
                        continue;
                    }
                    const std::size_t k_CguUnit =
                        (m_Cgus.m_Cgus[k_Cgu].m_WholeProgram || m_Cgus.m_Cgus[k_Cgu].m_Instances)
                            ? SIZE_MAX
                            : m_Cgus.m_Cgus[k_Cgu].m_Unit;
                    m_Artifacts.m_Keys[k_Cgu] = CopyKey(m_Secret, m_Artifacts.m_BaseKeys[k_Cgu], m_Program, m_Cgus,
                                                        *callees, m_UnitInput, k_CguUnit, copyMemo);
                }
            }
            else
            {
                const std::size_t k_ChunkCount = std::min(k_CopyWorkers, copyKeyMisses.size());
                RunPool(k_ChunkCount, k_ChunkCount,
                        [&](std::size_t w)
                        {
                            const std::size_t k_Begin = (copyKeyMisses.size() * w) / k_ChunkCount;
                            const std::size_t k_End = (copyKeyMisses.size() * (w + 1)) / k_ChunkCount;
                            CopyKeyMemo copyMemo;
                            for (std::size_t idx = k_Begin; idx < k_End; ++idx)
                            {
                                const std::size_t k_Cgu = copyKeyMisses[idx];
                                const auto& callees = m_Artifacts.m_Callees[k_Cgu];
                                if (!callees.has_value())
                                {
                                    continue;
                                }
                                const std::size_t k_CguUnit =
                                    (m_Cgus.m_Cgus[k_Cgu].m_WholeProgram || m_Cgus.m_Cgus[k_Cgu].m_Instances)
                                        ? SIZE_MAX
                                        : m_Cgus.m_Cgus[k_Cgu].m_Unit;
                                m_Artifacts.m_Keys[k_Cgu] = CopyKey(m_Secret, m_Artifacts.m_BaseKeys[k_Cgu], m_Program,
                                                                    m_Cgus, *callees, m_UnitInput, k_CguUnit, copyMemo);
                            }
                            return true;
                        });
            }
        }
        if (fileRequest.m_ExplainCache)
        {
            const Progress::Hold k_Quiet;
            std::cerr << "[cache] codegen backend=" << m_FilePlan.m_BackendKey
                      << " fast_cgus=" << timings.m_Counters.m_FastCgus
                      << " llvm_cgus=" << timings.m_Counters.m_LlvmCgus
                      << " llvm_loaded=" << (NativeTools::IsLlvmMapped() ? "1" : "0") << '\n';
            for (const std::size_t k_Cgu : m_Artifacts.m_Misses)
            {
                if (!outcomes[k_Cgu].m_FastFallbackReason.empty())
                {
                    std::cerr << "[cache] cgu " << k_Cgu
                              << " fast_x64 fallback -> llvm: " << outcomes[k_Cgu].m_FastFallbackReason << '\n';
                }
            }
        }
    }
    if (m_Cgus.m_QueryIndex)
    {
        const auto k_Snap = m_Cgus.m_QueryIndex->Snapshot();
        auto& lq = timings.m_LoweringQueries;
        lq.m_Mode = k_Snap.m_Mode;
        lq.m_Functions = k_Snap.m_Functions;
        lq.m_Edges = k_Snap.m_Edges;
        lq.m_InlineCallerQueries = k_Snap.m_InlineCallerQueries;
        lq.m_ClosureSpecQueries = k_Snap.m_ClosureSpecQueries;
        lq.m_InlineAstWalksAvoided = k_Snap.m_InlineAstWalksAvoided;
        lq.m_ClosureAstWalksAvoided = k_Snap.m_ClosureAstWalksAvoided;
        lq.m_FallbackQueries = k_Snap.m_FallbackQueries;
        lq.m_BuildMs = k_Snap.m_BuildMs;
    }
    std::shared_ptr<const CrossUnitCostShadow> localCostShadow;
    const CrossUnitCostShadow* activeCostShadow = m_Cgus.m_CostShadow.get();
    if (!activeCostShadow && (!fileRequest.m_OptimizationReportPath.empty() || fileRequest.m_ExplainInlining))
    {
        localCostShadow = BuildCrossUnitCostShadow(m_Cgus);
        activeCostShadow = localCostShadow.get();
    }
    if (activeCostShadow)
    {
        const auto& sum = activeCostShadow->m_Summary;
        auto& cu = timings.m_CrossUnitCost;
        cu.m_Active = sum.m_Active;
        cu.m_Evaluated = sum.m_Evaluated;
        cu.m_Agreed = sum.m_Agreed;
        cu.m_ByteOnlyAccepts = sum.m_ByteOnlyAccepts;
        cu.m_StructuralOnlyAccepts = sum.m_StructuralOnlyAccepts;
        cu.m_CombinedAccepts = sum.m_CombinedAccepts;
        cu.m_AvgScore = sum.m_AvgScore;
        cu.m_ComputeMs = sum.m_ComputeMs;
    }
    if (fileRequest.WantsOptInspection() || !optIrTarget.empty())
    {
        OptReportPayload payload;
        payload.m_CompilerVersion = AGNI_COMPILER_VERSION;
        payload.m_LlvmVersion = AGNI_LLVM_VERSION;
        if (NativeTools::IsLlvmMapped())
        {
            if (const auto k_ApiRes = TryGetLlvmApi(); k_ApiRes && (*k_ApiRes)->m_LlvmGetVersion)
            {
                unsigned maj = 0;
                unsigned min = 0;
                unsigned pat = 0;
                (*k_ApiRes)->m_LlvmGetVersion(&maj, &min, &pat);
                payload.m_LlvmVersion = std::to_string(maj) + '.' + std::to_string(min) + '.' + std::to_string(pat);
            }
        }
        payload.m_TargetTriple = m_FilePlan.m_Triple ? std::string(m_FilePlan.m_Triple) : std::string();
        payload.m_Cpu = LlvmTargetCpu(m_FilePlan.m_Build);
        payload.m_Features = LlvmTargetFeatures(m_FilePlan.m_Build);
        payload.m_OptLevel = fileRequest.m_OptLevel;
        payload.m_Optimize = m_FilePlan.m_Optimize;
        payload.m_LtoMode = m_FilePlan.m_LtoKey.empty() ? std::string("off") : m_FilePlan.m_LtoKey;
        payload.m_ProfileProvenance =
            m_FilePlan.m_PgoMode == PgoMode::Generate ? std::string("pgo-generate")
            : m_FilePlan.m_PgoMode == PgoMode::Use
                ? ("pgo-" + m_FilePlan.m_PgoKey)
                : (fileRequest.m_Profile.empty() ? (fileRequest.m_Release ? "release" : "dev") : fileRequest.m_Profile);
        payload.m_ExplainInlining = fileRequest.m_ExplainInlining;
        payload.m_ExplainVectorization = fileRequest.m_ExplainVectorization;
        const auto k_PlannedAsm = !fileRequest.m_EmitAsmPath.empty()
                                      ? PlanArtifactOutputs(fileRequest.m_EmitAsmPath, k_CguCount, outcomes, true)
                                      : std::vector<PlannedArtifactWrite>{};
        const auto k_PlannedOptIr = !optIrTarget.empty() ? PlanArtifactOutputs(optIrTarget, k_CguCount, outcomes, false)
                                                         : std::vector<PlannedArtifactWrite>{};
        const bool k_WantsOptReport = fileRequest.WantsOptInspection() && !fileRequest.m_OptimizationReportPath.empty();
        // Preflight every planned asm, opt-IR and optimization report path
        // before creating directories or writing any artifact.
        {
            std::vector<std::filesystem::path> allPlanned;
            allPlanned.reserve(k_PlannedAsm.size() + k_PlannedOptIr.size() + 1);
            for (const auto& item : k_PlannedAsm)
            {
                allPlanned.push_back(item.m_Path);
            }
            for (const auto& item : k_PlannedOptIr)
            {
                allPlanned.push_back(item.m_Path);
            }
            if (k_WantsOptReport)
            {
                allPlanned.push_back(fileRequest.m_OptimizationReportPath);
            }
            if (!allPlanned.empty())
            {
                OutputGuard outputGuard(fileRequest, m_FilePlan.m_SourcePlan.get(), m_Program);
                if (const auto k_Ok = PreflightPlannedOutputs(allPlanned, outputGuard, fileRequest,
                                                              "optimization artifact", {}, false);
                    !k_Ok)
                {
                    fatalScope.reset();
                    crashGuard.reset();
                    RecordFailure(source, Diagnostic{"E0005", k_Ok.error(), {0, 0}, source.Locate({0, 0})});
                    return {};
                }
            }
        }
        if (!k_PlannedAsm.empty())
        {
            if (auto wr = WritePlannedArtifactOutputs(k_PlannedAsm, payload.m_AsmOutputs); !wr)
            {
                fatalScope.reset();
                crashGuard.reset();
                RecordFailure(source, Diagnostic{"E9000", wr.error(), {0, 0}, source.Locate({0, 0})});
                return {};
            }
        }
        if (!k_PlannedOptIr.empty())
        {
            if (auto wr = WritePlannedArtifactOutputs(k_PlannedOptIr, payload.m_OptIrOutputs); !wr)
            {
                fatalScope.reset();
                crashGuard.reset();
                RecordFailure(source, Diagnostic{"E9000", wr.error(), {0, 0}, source.Locate({0, 0})});
                return {};
            }
        }
        if (fileRequest.WantsOptInspection())
        {
            if (m_Cgus.m_QueryIndex)
            {
                const auto k_Snap = m_Cgus.m_QueryIndex->Snapshot();
                AgniOptDecision queryDecision;
                queryDecision.m_Stage = "lowering_query";
                queryDecision.m_Pass = "query_index";
                queryDecision.m_Decision = k_Snap.m_Mode;
                queryDecision.m_Evidence = "functions=" + std::to_string(k_Snap.m_Functions) +
                                           " edges=" + std::to_string(k_Snap.m_Edges) +
                                           " inline_walks_avoided=" + std::to_string(k_Snap.m_InlineAstWalksAvoided) +
                                           " closure_walks_avoided=" + std::to_string(k_Snap.m_ClosureAstWalksAvoided) +
                                           " fallback=" + std::to_string(k_Snap.m_FallbackQueries);
                payload.m_AgniDecisions.push_back(std::move(queryDecision));
            }
            if (activeCostShadow)
            {
                for (const auto& entry : activeCostShadow->m_Entries)
                {
                    AgniOptDecision costDecision;
                    costDecision.m_Stage = "cross_unit_cost";
                    costDecision.m_Pass = "cross_unit_inline";
                    costDecision.m_Function = entry.m_LinkName;
                    costDecision.m_Decision = entry.m_BytePolicyAccepts ? "byte_accept" : "byte_reject";
                    costDecision.m_Evidence =
                        "structural_accept=" + std::string(entry.m_StructuralPolicyAccepts ? "true" : "false") +
                        " combined_accept=" + std::string(entry.m_CombinedPolicyAccepts ? "true" : "false") +
                        " bytes=" + std::to_string(entry.m_SourceBytes) +
                        " score=" + std::to_string(entry.m_Score.m_TotalScore) +
                        " benefit=" + std::to_string(entry.m_Score.m_BenefitScore);
                    costDecision.m_CostEstimate = static_cast<int64_t>(entry.m_Score.m_TotalScore);
                    payload.m_AgniDecisions.push_back(std::move(costDecision));
                }
            }
            bool anyRemarksAvailable = false;
            for (std::size_t cgu = 0; cgu < k_CguCount; ++cgu)
            {
                const auto& outcome = outcomes[cgu];
                AgniOptDecision backendDecision;
                backendDecision.m_Stage = "cgu_backend";
                backendDecision.m_Pass = outcome.m_FastUsed ? "fast_x64" : "llvm";
                backendDecision.m_Function = "cgu-" + std::to_string(cgu);
                backendDecision.m_Decision = outcome.m_FastUsed ? "selected_fast" : "selected_llvm";
                backendDecision.m_Evidence =
                    m_FilePlan.m_PgoMode != PgoMode::Off
                        ? std::string("forced_pgo")
                        : (fileRequest.WantsOptInspection() ? std::string("forced_opt_inspection")
                                                            : outcome.m_FastFallbackReason);
                payload.m_AgniDecisions.push_back(std::move(backendDecision));
                if (outcome.m_RemarksAvailable)
                {
                    anyRemarksAvailable = true;
                }
                for (const auto& remark : outcome.m_OptRemarks)
                {
                    payload.m_LlvmRemarks.push_back(remark);
                }
            }
            payload.m_LlvmRemarksAvailable = anyRemarksAvailable;
            if (!m_FilePlan.m_Optimize)
            {
                payload.m_LlvmRemarksStatus = "unavailable_at_o0";
            }
            else if (anyRemarksAvailable)
            {
                payload.m_LlvmRemarksStatus = "captured";
            }
            else if (!fileRequest.m_ExplainInlining && !fileRequest.m_ExplainVectorization &&
                     fileRequest.m_OptimizationReportPath.empty())
            {
                payload.m_LlvmRemarksStatus = "not_requested";
            }
            else
            {
                payload.m_LlvmRemarksStatus = "unavailable";
            }
            if (!fileRequest.m_OptimizationReportPath.empty())
            {
                std::error_code dirEc;
                const auto k_ReportParent = fileRequest.m_OptimizationReportPath.parent_path();
                if (!k_ReportParent.empty())
                {
                    std::filesystem::create_directories(k_ReportParent, dirEc);
                    if (dirEc)
                    {
                        fatalScope.reset();
                        crashGuard.reset();
                        RecordFailure(source, Diagnostic{"E9000",
                                                         "cannot create optimization report directory " +
                                                             k_ReportParent.string() + ": " + dirEc.message(),
                                                         {0, 0},
                                                         source.Locate({0, 0})});
                        return {};
                    }
                }
                if (auto wr =
                        TryWriteWholeFile(fileRequest.m_OptimizationReportPath, FormatOptimizationReportJson(payload));
                    !wr)
                {
                    fatalScope.reset();
                    crashGuard.reset();
                    RecordFailure(source, Diagnostic{"E9000", wr.error(), {0, 0}, source.Locate({0, 0})});
                    return {};
                }
            }
            if ((fileRequest.m_ExplainInlining || fileRequest.m_ExplainVectorization) &&
                fileRequest.m_OptimizationReportPath.empty() && !fileRequest.m_Json)
            {
                const Progress::Hold k_Quiet;
                std::cerr << FormatOptimizationExplainText(payload);
            }
        }
    }
    if (!fileRequest.m_EmitKinds.empty())
    {
        const auto k_Pub =
            PublishRequestedEmitArtifacts(session, m_FilePlan, m_Program, m_Cgus, k_LoweringOptions, outcomes);
        if (!k_Pub)
        {
            fatalScope.reset();
            crashGuard.reset();
            return std::unexpected(k_Pub.error());
        }
        if (!*k_Pub)
        {
            fatalScope.reset();
            crashGuard.reset();
            return {};
        }
    }
    fatalScope.reset();
    crashGuard.reset();
    return {};
}
} // namespace Agni
