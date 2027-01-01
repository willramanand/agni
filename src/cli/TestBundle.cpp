#include "cli/TestBundle.hpp"

#include <algorithm>
#include <cstddef>
#include <expected>
#include <filesystem>
#include <iostream>
#include <iterator>
#include <map>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include "cli/CompilerInputs.hpp"
#include "cli/CompilerTransport.hpp"
#include "cli/ProjectBuild.hpp"
#include "cli/ProjectOptions.hpp"
#include "cli/ProjectReport.hpp"
#include "cli/Relay.hpp"
#include "cli/TestInputs.hpp"
#include "model/Annotation.hpp"
#include "model/Function.hpp"
#include "model/Module.hpp"
#include "model/Type.hpp"
#include "package/Features.hpp"
#include "platform/Environment.hpp"
#include "platform/Files.hpp"
#include "Progress.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"
#include "support/count/ParseCount.hpp"
#include "support/ToolName.hpp"
#include "syntax/Lexer.hpp"
#include "syntax/Parser.hpp"
#include "syntax/Selection.hpp"
#include "syntax/Token.hpp"
#include "Target.hpp"

namespace Agni::Cli
{
namespace
{
namespace Fs = std::filesystem;
struct StagedTestProgram
{
    std::string m_StagedSource;
};

// Analyze a standalone `tests/*.agni` program and, if compatible with
// single-binary test bundling, rewrite it into a self-contained module
// `p<bundle_slot>` exposing `pub fn __agni_prog_main_<bundle_slot>(): i32`.
// Returns nullopt for any file that uses unmangled C exports/externs, `@link`,
// `import c`, `@build::embed_*`, `std::env::args`/`current_exe`, package-local
// module imports, or non-standard `main` signatures so the caller falls back
// transparently to a per-program binary.
auto StageTestProgramForBundle(const Fs::path& file, size_t bundleSlot, const Agni::BuildConfig& cfg,
                               const std::string& importAlias, bool validImportAlias,
                               const std::map<std::string, std::string>& dependencies)
    -> std::optional<StagedTestProgram>
{
    const auto k_Read = Agni::ReadBounded(file, size_t{16} * 1024 * 1024);
    if (k_Read.m_Status != Agni::BoundedRead::Status::Ok)
    {
        return std::nullopt;
    }
    const std::string& text = k_Read.m_Text;
    if (text.find("embed_bytes") != std::string::npos || text.find("embed_text") != std::string::npos)
    {
        return std::nullopt;
    }
    Agni::Source src{file.generic_string(), text, {}};
    std::vector<Agni::Token> tokens;
    Agni::Module mod;
    std::vector<Agni::Span> inactive;
    if (!Agni::TryLex(src, tokens) || !Agni::TryParseDeclOnly(src, tokens, mod) ||
        !Agni::TrySelectTarget(src, mod, cfg, inactive))
    {
        return std::nullopt;
    }

    const auto k_HasLinkAnnotation = [](const std::vector<Agni::BuiltinAnnotation>& anns)
    {
        for (const auto& ann : anns)
        {
            if (ann.m_Space == "link")
            {
                return true;
            }
        }
        return false;
    };

    for (const auto& g : mod.m_Globals)
    {
        if (g.m_CExtern || k_HasLinkAnnotation(g.m_Annotations))
        {
            return std::nullopt;
        }
    }

    bool importsStdEnv = false;
    for (const auto& imp : mod.m_Imports)
    {
        if (!imp.m_CHeader.empty())
        {
            return std::nullopt;
        }
        const size_t k_Sep = imp.m_Path.find_first_of(".:");
        const std::string k_RootSeg = k_Sep == std::string::npos ? imp.m_Path : imp.m_Path.substr(0, k_Sep);
        const bool k_Allowed =
            k_RootSeg == "std" || (validImportAlias && k_RootSeg == importAlias) || dependencies.contains(k_RootSeg);
        if (!k_Allowed)
        {
            return std::nullopt;
        }
        // Bundled test programs share a dispatcher binary that receives
        // `--agni-run-prog=<idx>` as argv[1] and reports the bundle path as
        // argv[0]/current_exe(). `std::env::args()` reads OS argv directly
        // without stripping dispatch flags, so fall back to standalone bins.
        std::vector<std::string_view> segs;
        for (size_t pos = 0; pos < imp.m_Path.size();)
        {
            const size_t k_Next = imp.m_Path.find_first_of(".:", pos);
            if (k_Next == std::string::npos)
            {
                segs.emplace_back(imp.m_Path.data() + pos, imp.m_Path.size() - pos);
                break;
            }
            if (k_Next > pos)
            {
                segs.emplace_back(imp.m_Path.data() + pos, k_Next - pos);
            }
            pos = k_Next + 1;
        }
        if (segs.size() >= 2 && segs[0] == "std" && segs[1] == "env")
        {
            if (segs.size() >= 3 && (segs[2] == "args" || segs[2] == "current_exe"))
            {
                return std::nullopt;
            }
            importsStdEnv = true;
        }
    }

    const Agni::Function* failingMainFn = nullptr;
    const Agni::Function* plainMainFn = nullptr;
    size_t failingMainCount = 0;
    size_t plainMainCount = 0;
    for (const auto& fn : mod.m_Functions)
    {
        if (fn.m_CAbi == Agni::Function::CAbi::Export || fn.m_CAbi == Agni::Function::CAbi::Extern ||
            k_HasLinkAnnotation(fn.m_Annotations))
        {
            return std::nullopt;
        }
        if (fn.m_Receiver || fn.m_MethodType)
        {
            continue;
        }
        if (fn.m_Name == "$main")
        {
            failingMainFn = &fn;
            ++failingMainCount;
        }
        else if (fn.m_Name == "main")
        {
            plainMainFn = &fn;
            ++plainMainCount;
        }
    }

    bool isFailing = false;
    bool isVoidResult = false;
    if (failingMainCount == 1)
    {
        const auto& fn = *failingMainFn;
        if (fn.m_Result.m_Form != Agni::Type::Form::Result || !fn.m_Result.m_Element || !fn.m_Parameters.empty() ||
            !fn.m_Generics.empty() || fn.m_AsyncFunction || fn.m_UnsafeFunction ||
            fn.m_CAbi != Agni::Function::CAbi::None || fn.m_NeverResult)
        {
            return std::nullopt;
        }
        const auto& elem = *fn.m_Result.m_Element;
        if (elem.m_Form == Agni::Type::Form::Named && elem.m_Name == "void")
        {
            isVoidResult = true;
        }
        else if (elem.m_Form == Agni::Type::Form::Named && elem.m_Name == "i32")
        {
            isVoidResult = false;
        }
        else
        {
            return std::nullopt;
        }
        isFailing = true;
    }
    else if (failingMainCount == 0 && plainMainCount == 1)
    {
        const auto& fn = *plainMainFn;
        if (!fn.m_Parameters.empty() || !fn.m_Generics.empty() || fn.m_AsyncFunction || fn.m_UnsafeFunction ||
            fn.m_CAbi != Agni::Function::CAbi::None || fn.m_NeverResult)
        {
            return std::nullopt;
        }
        if (fn.m_Result.m_Form == Agni::Type::Form::Named && fn.m_Result.m_Name == "void")
        {
            isVoidResult = true;
        }
        else if (fn.m_Result.m_Form == Agni::Type::Form::Named && fn.m_Result.m_Name == "i32")
        {
            isVoidResult = false;
        }
        else
        {
            return std::nullopt;
        }
        isFailing = false;
    }
    else
    {
        return std::nullopt;
    }

    const auto k_InInactive = [&](size_t offset)
    {
        for (const auto& sp : inactive)
        {
            if (offset >= sp.m_Start && offset < sp.m_End)
            {
                return true;
            }
        }
        return false;
    };

    if (importsStdEnv)
    {
        for (const auto& tok : tokens)
        {
            if (tok.m_Kind == Agni::Token::Kind::Word && !k_InInactive(tok.m_Span.m_Start) &&
                (tok.m_Text == "args" || tok.m_Text == "current_exe"))
            {
                return std::nullopt;
            }
        }
    }

    std::optional<Agni::Span> moduleDeclSpan;
    std::string origModuleName;
    std::optional<Agni::Span> mainNameSpan;
    size_t mainTokenHits = 0;
    int braceDepth = 0;
    for (size_t i = 0; i < tokens.size(); ++i)
    {
        const auto& tok = tokens[i];
        if (tok.m_Kind == Agni::Token::Kind::Symbol)
        {
            if (tok.m_Text == "{")
            {
                ++braceDepth;
            }
            else if (tok.m_Text == "}")
            {
                if (braceDepth > 0)
                {
                    --braceDepth;
                }
            }
            continue;
        }
        if (braceDepth != 0 || k_InInactive(tok.m_Span.m_Start))
        {
            continue;
        }
        if (!moduleDeclSpan && tok.m_Kind == Agni::Token::Kind::Word && tok.m_Text == "module")
        {
            for (size_t j = i + 1; j < tokens.size(); ++j)
            {
                if (tokens[j].m_Kind == Agni::Token::Kind::Symbol && tokens[j].m_Text == ";")
                {
                    moduleDeclSpan = Agni::Span{tok.m_Span.m_Start, tokens[j].m_Span.m_End};
                    if (j == i + 2 && tokens[i + 1].m_Kind == Agni::Token::Kind::Word)
                    {
                        origModuleName = tokens[i + 1].m_Text;
                    }
                    i = j;
                    break;
                }
            }
            continue;
        }
        if (tok.m_Kind == Agni::Token::Kind::Word && tok.m_Text == "fn" && i + 2 < tokens.size() &&
            tokens[i + 1].m_Kind == Agni::Token::Kind::Word && tokens[i + 1].m_Text == "main" &&
            tokens[i + 2].m_Kind == Agni::Token::Kind::Symbol && tokens[i + 2].m_Text == "(")
        {
            mainNameSpan = tokens[i + 1].m_Span;
            ++mainTokenHits;
        }
    }
    if (mainTokenHits != 1 || !mainNameSpan || mainNameSpan->m_Start > text.size() ||
        mainNameSpan->m_End > text.size() || mainNameSpan->m_Start >= mainNameSpan->m_End)
    {
        return std::nullopt;
    }

    const std::string k_SlotStr = std::to_string(bundleSlot);
    const std::string k_StagedModName = "p" + k_SlotStr;
    std::string modHeader = "module " + k_StagedModName + ";";
    if (isFailing)
    {
        modHeader += " import std::io as __agni_bundle_io;";
    }

    struct ByteEdit
    {
        size_t m_Start;
        size_t m_End;
        std::string m_Replacement;
    };
    std::vector<ByteEdit> edits;
    if (moduleDeclSpan)
    {
        edits.push_back({moduleDeclSpan->m_Start, moduleDeclSpan->m_End, modHeader});
    }
    else
    {
        edits.push_back({0, 0, modHeader + "\n"});
    }
    edits.push_back({mainNameSpan->m_Start, mainNameSpan->m_End, "__agni_orig_main_" + k_SlotStr});

    // If the file declared `module <orig>;` (single identifier != "main") and
    // self-qualifies annotations or items as `@<orig>::...` / `<orig>::...`,
    // rewrite `<orig>` -> `p<slot>`.
    bool origShadowedByImport = false;
    if (!origModuleName.empty() && origModuleName != "main")
    {
        for (const auto& imp : mod.m_Imports)
        {
            if (imp.m_Alias == origModuleName || imp.m_Path == origModuleName)
            {
                origShadowedByImport = true;
                break;
            }
        }
    }
    if (!origModuleName.empty() && origModuleName != "main" && !origShadowedByImport)
    {
        for (size_t i = 0; i + 1 < tokens.size(); ++i)
        {
            const auto& tok = tokens[i];
            if (tok.m_Kind != Agni::Token::Kind::Word || tok.m_Text != origModuleName ||
                k_InInactive(tok.m_Span.m_Start))
            {
                continue;
            }
            if (moduleDeclSpan && tok.m_Span.m_Start >= moduleDeclSpan->m_Start &&
                tok.m_Span.m_End <= moduleDeclSpan->m_End)
            {
                continue;
            }
            if (tokens[i + 1].m_Kind == Agni::Token::Kind::Symbol && tokens[i + 1].m_Text == "::")
            {
                const bool k_PrecededBySep = i > 0 && tokens[i - 1].m_Kind == Agni::Token::Kind::Symbol &&
                                             (tokens[i - 1].m_Text == "::" || tokens[i - 1].m_Text == ".");
                if (!k_PrecededBySep)
                {
                    edits.push_back({tok.m_Span.m_Start, tok.m_Span.m_End, k_StagedModName});
                }
            }
        }
    }

    std::sort(edits.begin(), edits.end(),
              [](const ByteEdit& a, const ByteEdit& b)
              {
                  return a.m_Start < b.m_Start;
              });
    for (size_t i = 1; i < edits.size(); ++i)
    {
        if (edits[i].m_Start < edits[i - 1].m_End)
        {
            return std::nullopt;
        }
    }

    std::string out;
    out.reserve(text.size() + 320);
    size_t cursor = 0;
    for (const auto& edit : edits)
    {
        if (edit.m_Start > text.size() || edit.m_End > text.size() || edit.m_Start < cursor)
        {
            return std::nullopt;
        }
        out.append(text, cursor, edit.m_Start - cursor);
        out.append(edit.m_Replacement);
        cursor = edit.m_End;
    }
    out.append(text, cursor, text.size() - cursor);

    out.append("\npub fn __agni_prog_main_" + k_SlotStr + "(): i32 {\n");
    if (isFailing)
    {
        out.append("    match __agni_orig_main_" + k_SlotStr + "() {\n");
        if (isVoidResult)
        {
            out.append("        ok() => { return 0; },\n");
        }
        else
        {
            out.append("        ok(code) => { return code; },\n");
        }
        out.append("        err(e) => {\n");
        out.append("            discard __agni_bundle_io::eprintln($\"error: {e}\");\n");
        out.append("            return 1;\n");
        out.append("        },\n");
        out.append("    }\n");
    }
    else if (isVoidResult)
    {
        out.append("    __agni_orig_main_" + k_SlotStr + "();\n");
        out.append("    return 0;\n");
    }
    else
    {
        out.append("    return __agni_orig_main_" + k_SlotStr + "();\n");
    }
    out.append("}\n");

    return StagedTestProgram{std::move(out)};
}

struct BundleEntry
{
    size_t m_FileIdx;
    size_t m_Slot;
    std::string m_StagedSource;
};

auto StageBundle(const Fs::path& root, const Fs::path& bundleDir, std::span<const BundleEntry> bundleEntries)
    -> std::expected<Fs::path, Project::Error>
{
    const auto k_InsideBundle = bundleDir.lexically_relative(root);
    if (!k_InsideBundle.empty() && *k_InsideBundle.begin() == ".agni")
    {
        if (const auto k_Ok = Agni::TryRequireNoLinks(root, k_InsideBundle, "test bundle directory"); !k_Ok)
        {
            return std::unexpected(Project::Error("PKG0002", k_Ok.error()));
        }
    }
    std::error_code dirEc;
    Fs::create_directories(bundleDir, dirEc);
    if (dirEc)
    {
        return std::unexpected(Project::Error("PKG0002", "cannot create test bundle directory: " + dirEc.message()));
    }
    for (const auto& entry : bundleEntries)
    {
        if (const auto k_Ok = Agni::Cli::WriteGeneratedFileIfChanged(
                bundleDir / ("p" + std::to_string(entry.m_Slot) + ".agni"), entry.m_StagedSource);
            !k_Ok)
        {
            return std::unexpected(k_Ok.error());
        }
    }
    // Remove stale staged modules from earlier runs with more tests.
    for (Fs::directory_iterator it(bundleDir, dirEc), end; !dirEc && it != end; it.increment(dirEc))
    {
        const std::string k_Fname = it->path().filename().string();
        if (k_Fname.size() > 6 && k_Fname[0] == 'p' && k_Fname.ends_with(".agni"))
        {
            const std::string k_NumStr = k_Fname.substr(1, k_Fname.size() - 6);
            if (const auto k_Parsed = Agni::ParseCount(k_NumStr); k_Parsed && *k_Parsed >= bundleEntries.size())
            {
                std::error_code rmEc;
                Fs::remove(it->path(), rmEc);
            }
        }
    }
    std::string dispatcher;
    dispatcher.reserve(256 + bundleEntries.size() * 96);
    dispatcher += "module main;\n\n";
    dispatcher += "import std::env;\n";
    dispatcher += "import std::io;\n";
    for (const auto& entry : bundleEntries)
    {
        dispatcher += "import p" + std::to_string(entry.m_Slot) + ";\n";
    }
    dispatcher += "\nfn main(): i32 {\n";
    dispatcher += "    let args = env::args();\n";
    dispatcher += "    if (args.len() < 2) {\n";
    dispatcher += "        discard io::eprintln(\"agni test bundle: missing "
                  "--agni-run-prog=<idx>\");\n";
    dispatcher += "        return 2;\n";
    dispatcher += "    }\n";
    dispatcher += "    let arg = args[1].to_string_lossy();\n";
    for (const auto& entry : bundleEntries)
    {
        const std::string k_S = std::to_string(entry.m_Slot);
        dispatcher += "    if (arg == \"--agni-run-prog=";
        dispatcher += k_S;
        dispatcher += "\") { return p";
        dispatcher += k_S;
        dispatcher += "::__agni_prog_main_";
        dispatcher += k_S;
        dispatcher += "(); }\n";
    }
    dispatcher += "    discard io::eprintln(\"agni test bundle: unknown test "
                  "program argument\");\n";
    dispatcher += "    return 2;\n";
    dispatcher += "}\n";
    Fs::path mainCx = bundleDir / "main.agni";
    if (const auto k_Ok = Agni::Cli::WriteGeneratedFileIfChanged(mainCx, dispatcher); !k_Ok)
    {
        return std::unexpected(k_Ok.error());
    }

    return mainCx;
}

} // namespace

auto BuildTestBundle(const ProjectBuild& build, const TestPackage& tests, const Project::FeatureSets& features,
                     const std::filesystem::path& testsDir, std::span<const std::filesystem::path> files,
                     ProjectReport& report) -> std::expected<TestBundle, Project::Error>
{
    const auto k_SepEnv = Agni::TryAgniEnv("SEPARATE_TEST_BINS").value_or(std::nullopt).value_or("");
    const bool k_SeparateTestBins = build.m_Options.m_Test.m_SeparateBins || (!k_SepEnv.empty() && k_SepEnv != "0");
    TestBundle bundle;
    bundle.m_Slots.resize(files.size());
    if (k_SeparateTestBins || build.m_Options.m_Test.m_Coverage || files.size() < 2)
    {
        return bundle;
    }
    const auto& own = build.m_PackageGraph.m_Packages.at(build.m_PackageGraph.m_Entry);
    Agni::BuildConfig testCfg;
    testCfg.m_Target = &build.m_Selected;
    testCfg.m_Profiles = build.m_ProfileChain.empty()
                             ? std::vector<std::string>{build.m_Options.m_Build.m_Release ? "release" : "dev"}
                             : build.m_ProfileChain;
    testCfg.m_FeaturesDeclared = true;
    testCfg.m_TestBuild = true;
    for (const auto& [k_Fname, k_UnusedDeps] : own.m_Features)
    {
        (void)k_UnusedDeps;
        testCfg.m_DeclaredFeatures.push_back(k_Fname);
    }
    if (const auto k_Fit = features.find(own.m_Id); k_Fit != features.end())
    {
        testCfg.m_Features.assign(k_Fit->second.begin(), k_Fit->second.end());
    }
    std::vector<BundleEntry> bundleEntries;
    bundleEntries.reserve(files.size());
    for (size_t idx = 0; idx < files.size(); ++idx)
    {
        const size_t k_Slot = bundleEntries.size();
        if (auto staged = StageTestProgramForBundle(files[idx], k_Slot, testCfg, tests.Alias(), tests.HasAlias(),
                                                    own.m_Dependencies))
        {
            bundleEntries.push_back({idx, k_Slot, std::move(staged->m_StagedSource)});
        }
    }
    if (bundleEntries.size() < 2)
    {
        return bundle;
    }
    const Fs::path k_BundleDir = testsDir / "_agni_test_bundle";
    const auto k_MainCx = StageBundle(build.m_Root, k_BundleDir, bundleEntries);
    if (!k_MainCx)
    {
        return std::unexpected(k_MainCx.error());
    }
    bundle.m_Executable = testsDir / (own.m_Name + "-prog-bundle" + Agni::Cli::k_ExecutableSuffix);
    const auto k_BundleGraph = tests.GraphFor(*k_MainCx, k_BundleDir);
    auto bundleRes = build.Compile({.m_Graph = k_BundleGraph,
                                    .m_ActiveFeatures = features,
                                    .m_Destination = bundle.m_Executable,
                                    .m_SkipRun = true});
    if (!bundleRes)
    {
        return std::unexpected(bundleRes.error());
    }
    const int k_BundleCode = bundleRes->m_ExitCode;
    if (k_BundleCode == 0)
    {
        report.m_Phases.insert(report.m_Phases.end(), std::make_move_iterator(bundleRes->m_Phases.begin()),
                               std::make_move_iterator(bundleRes->m_Phases.end()));
        for (const auto& entry : bundleEntries)
        {
            bundle.m_Slots[entry.m_FileIdx] = entry.m_Slot;
        }
    }
    else
    {
        bundle.m_Executable.clear();
        if (build.m_Transport.m_Verbose)
        {
            const std::lock_guard<std::mutex> k_Lock(build.m_Transport.m_VerboseMu);
            const Agni::Progress::Hold k_QuietProgress;
            std::cerr << '[' << Agni::k_ToolName << "] test bundle build failed (exit " << k_BundleCode
                      << "); falling back to separate test binaries\n";
            if (bundleRes->m_Compiler)
            {
                Agni::Cli::Relay(std::cerr, bundleRes->m_Compiler->m_Out);
                Agni::Cli::Relay(std::cerr, bundleRes->m_Compiler->m_Err);
            }
        }
    }
    return bundle;
}
} // namespace Agni::Cli
