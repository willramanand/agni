#include "cli/InspectCommand.hpp"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <iostream>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <system_error>
#include <tuple>
#include <utility>
#include <vector>

#include "Target.hpp"
#include "NativeTools.hpp"
#include "borrow/Check.hpp"
#include "borrow/Facts.hpp"
#include "diagnostics/Recovery.hpp"
#include "doc/Check.hpp"
#include "doc/DocComment.hpp"
#include "doc/Model.hpp"
#include "driver/LayoutReport.hpp"
#include "driver/ModuleSession.hpp"
#include "lsp/Documents.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Display.hpp"
#include "model/Function.hpp"
#include "model/LanguageMode.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "model/WideDecimal.hpp"
#include "modules/SourcePlan.hpp"
#include "package/Features.hpp"
#include "platform/Files.hpp"
#include "query/LanguageSelect.hpp"
#include "query/ProjectQuery.hpp"
#include "query/QueryTypes.hpp"
#include "query/SymbolExtract.hpp"
#include "query/SymbolModel.hpp"
#include "query/SymbolSearch.hpp"
#include "sema/CheckProgram.hpp"
#include "source/SourceFile.hpp"
#include "source/SourceLimits.hpp"
#include "source/Span.hpp"
#include "support/json_escape/JsonEscape.hpp"
#include "syntax/Lexer.hpp"
#include "syntax/Parser.hpp"
#include "syntax/PathSpans.hpp"
#include "syntax/Token.hpp"
#include "syntax/Trivia.hpp"

namespace Agni::Cli
{
namespace
{

namespace Fs = std::filesystem;

enum class InspectMode : uint8_t
{
    Symbol,
    Layout,
    Ownership,
};

struct InspectArgs
{
    bool m_Help = false;
    Query::OutputFormat m_Format = Query::OutputFormat::Text;
    InspectMode m_Mode = InspectMode::Symbol;
    std::optional<std::string> m_LayoutTarget;
    std::optional<std::string> m_OwnershipFile;
    std::vector<std::string> m_Positionals;
    std::optional<std::string> m_ManifestPath;
    std::optional<std::string> m_Target;
    std::optional<std::string> m_ModuleRoot;
    std::optional<std::string> m_StdRoot;
    std::optional<std::string> m_Profile;
    bool m_Release = false;
    std::vector<std::string> m_Features;
    bool m_AllFeatures = false;
    bool m_NoDefaultFeatures = false;
    std::optional<std::string> m_Language;
};

struct LoadedProgram
{
    std::unique_ptr<Source> m_EntrySource;
    std::unique_ptr<SourcePlan> m_Plan;
    std::unique_ptr<ResolutionIndex> m_Resolutions;
    std::optional<Program> m_Program;
    BorrowFacts m_Facts;
    LanguageMode m_LanguageMode = k_DefaultLanguageMode;
    std::string m_TargetName;
    std::string m_Error;
};

struct SpanJsonInfo
{
    std::string m_File;
    size_t m_StartLine = 1;
    size_t m_StartCol = 1;
    size_t m_EndLine = 1;
    size_t m_EndCol = 1;
    size_t m_StartByte = 0;
    size_t m_EndByte = 0;
};

struct FieldContract
{
    std::string m_Name;
    std::string m_Type;
    std::string m_Visibility; // "pub" | "private"
};

struct VariantContract
{
    std::string m_Name;
    std::vector<std::string> m_PayloadTypes;
    std::string m_Discriminant;
};

struct SymbolContract
{
    std::string m_Kind;
    std::string m_Symbol;
    std::string m_Signature;
    std::vector<FieldContract> m_Fields;
    std::vector<VariantContract> m_Variants;
    bool m_IsCopy = false;
    std::optional<std::string> m_Fails;
    std::string m_Visibility = "private";
    std::string m_ImportPath;
    std::optional<std::string> m_Doc;
    SpanJsonInfo m_Span;
};

struct OwnershipEvent
{
    size_t m_Line = 1;
    size_t m_Col = 1;
    size_t m_EndLine = 1;
    size_t m_EndCol = 1;
    std::string m_Symbol;
    std::string m_Kind; // "shared_borrow" | "mut_borrow" | "move" | "heap_alloc" | "drop"
    std::string m_Detail;
    std::optional<std::string> m_Reason;
};

struct PositionSpec
{
    std::string m_File;
    size_t m_Line = 0;
    size_t m_Col = 0;
};

auto ParsePositiveSize(std::string_view text) -> std::optional<size_t>
{
    if (text.empty() || text.front() == '-' || text.front() == '+')
    {
        return std::nullopt;
    }
    size_t value = 0;
    const char* const k_Begin = text.data();
    const char* const k_End = text.data() + text.size();
    const auto [k_Ptr, k_Ec] = std::from_chars(k_Begin, k_End, value);
    if (k_Ec != std::errc{} || k_Ptr != k_End || value == 0)
    {
        return std::nullopt;
    }
    return value;
}

auto ParsePositionSpec(std::string_view spec) -> std::optional<PositionSpec>
{
    const size_t k_LastColon = spec.rfind(':');
    if (k_LastColon == std::string_view::npos || k_LastColon == 0)
    {
        return std::nullopt;
    }
    const size_t k_PrevColon = spec.rfind(':', k_LastColon - 1);
    if (k_PrevColon == std::string_view::npos || k_PrevColon == 0)
    {
        return std::nullopt;
    }
    const std::string_view k_File = spec.substr(0, k_PrevColon);
    const std::string_view k_LineStr = spec.substr(k_PrevColon + 1, k_LastColon - k_PrevColon - 1);
    const std::string_view k_ColStr = spec.substr(k_LastColon + 1);
    if (k_File.empty())
    {
        return std::nullopt;
    }
    // Reject bare Windows drive letter ("C") as a file path.
    if (k_File.size() == 1 && std::isalpha(static_cast<unsigned char>(k_File[0])) != 0)
    {
        return std::nullopt;
    }
    const auto k_Line = ParsePositiveSize(k_LineStr);
    const auto k_Col = ParsePositiveSize(k_ColStr);
    if (!k_Line || !k_Col)
    {
        return std::nullopt;
    }
    return PositionSpec{std::string(k_File), *k_Line, *k_Col};
}

auto NormalizeSlash(std::string path) -> std::string
{
    std::replace(path.begin(), path.end(), '\\', '/');
    return path;
}

auto CanonicalPathKey(const Fs::path& path) -> std::string
{
    std::error_code ec;
    Fs::path norm = Fs::weakly_canonical(path, ec);
    if (ec)
    {
        norm = path.lexically_normal();
    }
    std::string text = NormalizeSlash(norm.generic_string());
#ifdef _WIN32
    std::transform(text.begin(), text.end(), text.begin(),
                   [](unsigned char c)
                   {
                       return static_cast<char>(std::tolower(c));
                   });
#endif
    return text;
}

auto SameFile(const std::string& a, const std::string& b) -> bool
{
    if (a == b)
    {
        return true;
    }
    return CanonicalPathKey(Fs::path(a)) == CanonicalPathKey(Fs::path(b));
}

auto IsExistingFile(std::string_view pathText) -> bool
{
    if (pathText.empty())
    {
        return false;
    }
    std::error_code ec;
    const Fs::path k_P(pathText);
    return Fs::is_regular_file(k_P, ec) && !ec;
}

auto ReadFlagValue(int argc, char* const* argv, int& index, std::string_view flag, std::optional<std::string>& out,
                   std::string& errorMessage) -> bool
{
    const std::string_view k_Arg(argv[index]);
    std::string_view value;
    if (k_Arg == flag)
    {
        if (index + 1 >= argc || argv[index + 1] == nullptr)
        {
            errorMessage = "missing value for " + std::string(flag);
            return false;
        }
        value = std::string_view(argv[++index]);
    }
    else if (k_Arg.starts_with(flag) && k_Arg.size() > flag.size() && k_Arg[flag.size()] == '=')
    {
        value = k_Arg.substr(flag.size() + 1);
    }
    else
    {
        return false;
    }
    if (out.has_value())
    {
        errorMessage = "duplicate flag " + std::string(flag);
        return false;
    }
    out = std::string(value);
    return true;
}

auto AppendFeatures(int argc, char* const* argv, int& index, std::vector<std::string>& out, std::string& errorMessage)
    -> bool
{
    const std::string_view k_Arg(argv[index]);
    std::string_view value;
    if (k_Arg == "--features")
    {
        if (index + 1 >= argc || argv[index + 1] == nullptr)
        {
            errorMessage = "missing value for --features";
            return false;
        }
        value = std::string_view(argv[++index]);
    }
    else if (k_Arg.starts_with("--features="))
    {
        value = k_Arg.substr(std::string_view("--features=").size());
    }
    else
    {
        return false;
    }
    if (value.empty())
    {
        errorMessage = "invalid --features value (must be non-empty)";
        return false;
    }
    size_t pos = 0;
    while (pos <= value.size())
    {
        const size_t k_Comma = value.find(',', pos);
        const size_t k_End = (k_Comma == std::string_view::npos) ? value.size() : k_Comma;
        const std::string_view k_Item = value.substr(pos, k_End - pos);
        if (k_Item.empty())
        {
            errorMessage = "invalid --features value (empty feature name)";
            return false;
        }
        out.emplace_back(k_Item);
        if (k_Comma == std::string_view::npos)
        {
            break;
        }
        pos = k_Comma + 1;
    }
    return true;
}

auto MatchesFlag(std::string_view arg, std::string_view flag) -> bool
{
    return arg == flag || (arg.starts_with(flag) && arg.size() > flag.size() && arg[flag.size()] == '=');
}

auto ParseArgs(int argc, char* const* argv, InspectArgs& out, std::string& errorMessage) -> bool
{
    std::optional<std::string> formatStr;
    for (int i = 2; i < argc; ++i)
    {
        const std::string_view k_Arg(argv[i] ? argv[i] : "");
        if (k_Arg == "--help" || k_Arg == "-h")
        {
            out.m_Help = true;
            return true;
        }
        if (k_Arg == "--json")
        {
            out.m_Format = Query::OutputFormat::Json;
            continue;
        }
        if (k_Arg == "--release")
        {
            out.m_Release = true;
            continue;
        }
        if (k_Arg == "--all-features")
        {
            out.m_AllFeatures = true;
            continue;
        }
        if (k_Arg == "--no-default-features")
        {
            out.m_NoDefaultFeatures = true;
            continue;
        }
        if (MatchesFlag(k_Arg, "--format"))
        {
            if (!ReadFlagValue(argc, argv, i, "--format", formatStr, errorMessage) || !formatStr.has_value())
            {
                return false;
            }
            const std::string_view k_FormatVal = *formatStr;
            if (k_FormatVal == "json")
            {
                out.m_Format = Query::OutputFormat::Json;
            }
            else if (k_FormatVal == "text")
            {
                out.m_Format = Query::OutputFormat::Text;
            }
            else
            {
                errorMessage = "invalid --format value: " + std::string(k_FormatVal) + " (expected json|text)";
                return false;
            }
            continue;
        }
        if (MatchesFlag(k_Arg, "--layout"))
        {
            if (out.m_OwnershipFile.has_value())
            {
                errorMessage = "--layout and --ownership are mutually exclusive";
                return false;
            }
            if (!ReadFlagValue(argc, argv, i, "--layout", out.m_LayoutTarget, errorMessage))
            {
                return false;
            }
            out.m_Mode = InspectMode::Layout;
            continue;
        }
        if (MatchesFlag(k_Arg, "--ownership"))
        {
            if (out.m_LayoutTarget.has_value())
            {
                errorMessage = "--layout and --ownership are mutually exclusive";
                return false;
            }
            if (!ReadFlagValue(argc, argv, i, "--ownership", out.m_OwnershipFile, errorMessage))
            {
                return false;
            }
            out.m_Mode = InspectMode::Ownership;
            continue;
        }
        if (MatchesFlag(k_Arg, "--manifest-path"))
        {
            if (!ReadFlagValue(argc, argv, i, "--manifest-path", out.m_ManifestPath, errorMessage))
            {
                return false;
            }
            continue;
        }
        if (MatchesFlag(k_Arg, "--target"))
        {
            if (!ReadFlagValue(argc, argv, i, "--target", out.m_Target, errorMessage))
            {
                return false;
            }
            continue;
        }
        if (MatchesFlag(k_Arg, "--module-root"))
        {
            if (!ReadFlagValue(argc, argv, i, "--module-root", out.m_ModuleRoot, errorMessage))
            {
                return false;
            }
            continue;
        }
        if (MatchesFlag(k_Arg, "--std-root"))
        {
            if (!ReadFlagValue(argc, argv, i, "--std-root", out.m_StdRoot, errorMessage))
            {
                return false;
            }
            continue;
        }
        if (MatchesFlag(k_Arg, "--profile"))
        {
            if (!ReadFlagValue(argc, argv, i, "--profile", out.m_Profile, errorMessage))
            {
                return false;
            }
            continue;
        }
        if (MatchesFlag(k_Arg, "--features"))
        {
            if (!AppendFeatures(argc, argv, i, out.m_Features, errorMessage))
            {
                return false;
            }
            continue;
        }
        if (MatchesFlag(k_Arg, "--language"))
        {
            if (!ReadFlagValue(argc, argv, i, "--language", out.m_Language, errorMessage) ||
                !out.m_Language.has_value())
            {
                return false;
            }
            const std::string_view k_LangVal = *out.m_Language;
            if (k_LangVal != "legacy" && k_LangVal != "2026")
            {
                errorMessage = "invalid --language value: " + std::string(k_LangVal) + " (expected legacy|2026)";
                return false;
            }
            continue;
        }
        if (k_Arg.starts_with('-') && k_Arg != "-")
        {
            errorMessage = "unknown flag: " + std::string(k_Arg);
            return false;
        }
        out.m_Positionals.emplace_back(k_Arg);
    }
    return true;
}

void PrintUsage()
{
    std::cout << "usage:\n"
                 "  agni inspect <pkg::Symbol | file:line:col> [options]\n"
                 "  agni inspect --layout <Type | file> [file] [options]\n"
                 "  agni inspect --ownership <file> [options]\n"
                 "options:\n"
                 "  --format json|text | --json\n"
                 "  --manifest-path PATH  --target PROFILE  --module-root DIR  --std-root DIR\n"
                 "  --profile P  --release  --features F1,F2  --all-features  --no-default-features\n"
                 "  --language legacy|2026\n";
}

auto EmitCliError(Query::OutputFormat format, std::string_view code, std::string_view message, int exitCode) -> int
{
    if (format == Query::OutputFormat::Json)
    {
        std::cout << "{\"schema_version\":\"1.0\",\"error\":{\"code\":" << Support::JsonString(code)
                  << ",\"message\":" << Support::JsonString(message) << "}}\n";
    }
    else
    {
        std::cerr << "error[" << code << "]: " << message << "\n";
    }
    return exitCode;
}

auto ResolveTargetPtr(const InspectArgs& args, std::string& errorMessage) -> const TargetDescription*
{
    if (!args.m_Target.has_value())
    {
        return &ResolveDefaultTarget(NativeTools::BundledDefaultProfile());
    }
    const TargetDescription* found = FindTarget(*args.m_Target);
    if (!found)
    {
        errorMessage = "unknown target profile: " + *args.m_Target;
    }
    return found;
}

auto ResolveLanguageModeValue(const InspectArgs& args) -> LanguageMode
{
    if (args.m_Language.has_value())
    {
        return *args.m_Language == "legacy" ? LanguageMode::Legacy : LanguageMode::Beta2026;
    }
    return k_DefaultLanguageMode;
}

auto MakeProjectOptions(const InspectArgs& args) -> Query::ProjectQueryOptions
{
    Query::ProjectQueryOptions opts;
    opts.m_ManifestPath = args.m_ManifestPath;
    opts.m_Language = args.m_Language;
    opts.m_Target = args.m_Target;
    opts.m_Profile = args.m_Profile;
    opts.m_Release = args.m_Release;
    opts.m_Features = args.m_Features;
    opts.m_AllFeatures = args.m_AllFeatures;
    opts.m_NoDefaultFeatures = args.m_NoDefaultFeatures;
    return opts;
}

auto MakeBuildConfig(const InspectArgs& args, const TargetDescription* target, const std::vector<std::string>& profiles)
    -> BuildConfig
{
    BuildConfig cfg;
    cfg.m_Target = target;
    if (!profiles.empty())
    {
        cfg.m_Profiles = profiles;
    }
    else if (args.m_Profile.has_value())
    {
        cfg.m_Profiles = {*args.m_Profile};
    }
    else if (args.m_Release)
    {
        cfg.m_Profiles = {"release"};
    }
    else
    {
        cfg.m_Profiles = {"dev"};
    }
    cfg.m_Features = args.m_Features;
    cfg.m_FeaturesDeclared = false;
    return cfg;
}

auto LoadAndCheckFile(const Fs::path& filePath, const InspectArgs& args, const Query::ProjectSnapshot* projectSnap,
                      bool runBorrows, bool attachResolutions) -> LoadedProgram
{
    LoadedProgram out;
    std::string targetErr;
    const TargetDescription* target = ResolveTargetPtr(args, targetErr);
    if (!target)
    {
        out.m_Error = std::move(targetErr);
        return out;
    }
    out.m_TargetName = target->m_Name ? std::string(target->m_Name) : std::string{};

    const BoundedRead k_Read = ReadBounded(filePath, SourceSizeLimit());
    if (k_Read.m_Status != BoundedRead::Status::Ok)
    {
        out.m_Error = "cannot read source file: " + filePath.string();
        return out;
    }

    std::error_code ec;
    const Fs::path k_AbsPath = Fs::absolute(filePath, ec);
    const Fs::path k_FinalPath = ec ? filePath.lexically_normal() : k_AbsPath.lexically_normal();

    out.m_EntrySource = std::make_unique<Source>(Source{k_FinalPath.string(), k_Read.m_Text, {}});
    if (!out.m_EntrySource->TryValidate())
    {
        out.m_Error = "invalid source file: " + filePath.string();
        return out;
    }

    LanguageMode mode = ResolveLanguageModeValue(args);
    if (!args.m_Language.has_value() && projectSnap && !projectSnap->m_LanguageName.empty())
    {
        mode = projectSnap->m_LanguageMode;
    }
    out.m_LanguageMode = mode;

    std::vector<std::string> profiles;
    Fs::path moduleRoot = args.m_ModuleRoot ? Fs::path(*args.m_ModuleRoot) : k_FinalPath.parent_path();
    if (projectSnap && projectSnap->m_Graph.has_value())
    {
        profiles = projectSnap->m_ProfileChain;
        const auto& graph = *projectSnap->m_Graph;
        const auto k_PlanText = Project::TryRenderSourcePlan(graph, projectSnap->m_FeatureSets, profiles);
        if (k_PlanText)
        {
            out.m_Plan = TryReadSourcePlan(*out.m_EntrySource, Fs::path(), &(*k_PlanText));
        }
        if (const auto k_EntryIt = graph.m_Packages.find(graph.m_Entry); k_EntryIt != graph.m_Packages.end())
        {
            if (!args.m_ModuleRoot.has_value())
            {
                moduleRoot = k_EntryIt->second.m_Entry.parent_path();
            }
        }
    }

    ClearThreadBail();
    std::vector<Token> tokens;
    std::vector<Trivia> trivia;
    if (!TryLex(*out.m_EntrySource, tokens, &trivia))
    {
        ClearThreadBail();
    }
    ParseOptions parseOpts;
    parseOpts.m_LanguageMode = mode;
    Module mod;
    if (!TryParse(*out.m_EntrySource, tokens, mod, parseOpts))
    {
        ClearThreadBail();
    }
    (void)Doc::AttachDocComments(*out.m_EntrySource, tokens, trivia, mod);

    const BuildConfig k_Build = MakeBuildConfig(args, target, profiles);
    ClearThreadBail();
    Program prog = LoadProgram(*out.m_EntrySource, std::move(mod), moduleRoot, out.m_Plan.get(), k_Build, nullptr,
                               nullptr, false, mode);
    if (HasThreadBail())
    {
        ClearThreadBail();
    }

    if (attachResolutions)
    {
        out.m_Resolutions = std::make_unique<ResolutionIndex>();
        prog.m_Resolutions = out.m_Resolutions.get();
    }

    ClearThreadBail();
    Check(prog, false);
    if (HasThreadBail())
    {
        ClearThreadBail();
    }

    // Attach doc comments to all non-std units so imported symbols have doc comments too.
    for (const auto& unit : prog.m_Units)
    {
        if (!unit || !unit->m_Source || unit->m_Source == out.m_EntrySource.get())
        {
            continue;
        }
        std::vector<Token> uTokens;
        std::vector<Trivia> uTrivia;
        Source copySource{unit->m_Source->m_Path, unit->m_Source->m_Text, {}};
        ClearThreadBail();
        if (TryLex(copySource, uTokens, &uTrivia))
        {
            (void)Doc::AttachDocComments(copySource, uTokens, uTrivia, unit->m_Module);
        }
        ClearThreadBail();
    }

    if (runBorrows)
    {
        uint64_t borrowWork = 0;
        ClearThreadBail();
        (void)TryCheckBorrows(prog, borrowWork, false, &out.m_Facts);
        if (HasThreadBail())
        {
            ClearThreadBail();
        }
        DedupeBorrowFacts(out.m_Facts);
    }

    out.m_Program = std::move(prog);
    return out;
}

auto FindProjectSnapshotForArgs(const InspectArgs& args, std::optional<Fs::path> hintFile = std::nullopt)
    -> std::optional<Query::ProjectSnapshot>
{
    Query::ProjectQueryOptions opts = MakeProjectOptions(args);
    if (!opts.m_ManifestPath.has_value() && hintFile.has_value())
    {
        std::error_code ec;
        Fs::path dir = Fs::absolute(*hintFile, ec).parent_path();
        if (!ec)
        {
            for (int depth = 0; depth < 16 && !dir.empty(); ++depth)
            {
                const Fs::path k_Candidate = dir / "agni.toml";
                if (Fs::is_regular_file(k_Candidate, ec) && !ec)
                {
                    opts.m_ManifestPath = k_Candidate.string();
                    break;
                }
                const Fs::path k_Parent = dir.parent_path();
                if (k_Parent == dir)
                {
                    break;
                }
                dir = k_Parent;
            }
        }
    }
    Query::ProjectSnapshot snap = Query::InspectProjectReadOnly(opts);
    if (snap.m_Kind == Query::ProjectSnapshot::Kind::Package && snap.m_Graph.has_value())
    {
        return snap;
    }
    return std::nullopt;
}

auto MakeSpanJson(const Source& source, Span span) -> SpanJsonInfo
{
    SpanJsonInfo info;
    info.m_File = NormalizeSlash(source.m_Path);
    const size_t k_Max = source.m_Text.size();
    info.m_StartByte = std::min(span.m_Start, k_Max);
    info.m_EndByte = std::min(std::max(span.m_End, info.m_StartByte), k_Max);
    const auto [k_SLine, k_SCol] = source.Position(info.m_StartByte);
    const auto [k_ELine, k_ECol] = source.Position(info.m_EndByte);
    info.m_StartLine = k_SLine;
    info.m_StartCol = k_SCol;
    info.m_EndLine = k_ELine;
    info.m_EndCol = k_ECol;
    return info;
}

auto ExtractDocText(const Source& source, Span docSpan) -> std::optional<std::string>
{
    if (docSpan.m_End <= docSpan.m_Start || docSpan.m_End > source.m_Text.size())
    {
        return std::nullopt;
    }
    const auto k_Parsed = Doc::ParseDocComment(source.m_Text, docSpan);
    if (!k_Parsed.m_Body.empty())
    {
        return k_Parsed.m_Body;
    }
    if (!k_Parsed.m_Summary.empty())
    {
        return k_Parsed.m_Summary;
    }
    return std::nullopt;
}

auto ByteOffsetAt(const Source& source, size_t line, size_t col) -> size_t
{
    if (line == 0)
    {
        return 0;
    }
    if (!source.m_LineStarts.empty())
    {
        const size_t k_Idx = line - 1;
        if (k_Idx >= source.m_LineStarts.size())
        {
            return source.m_Text.size();
        }
        const size_t k_LineStart = source.m_LineStarts[k_Idx];
        const size_t k_Byte = k_LineStart + (col > 0 ? col - 1 : 0);
        return std::min(k_Byte, source.m_Text.size());
    }
    size_t curLine = 1;
    size_t pos = 0;
    while (pos < source.m_Text.size() && curLine < line)
    {
        if (source.m_Text[pos] == '\n')
        {
            ++curLine;
        }
        ++pos;
    }
    const size_t k_Byte = pos + (col > 0 ? col - 1 : 0);
    return std::min(k_Byte, source.m_Text.size());
}

auto UnitDisplayModule(const Module& mod) -> std::string
{
    return Doc::SpellModule(mod.m_Name);
}

auto QualifySymbol(const Module& mod, std::string_view name) -> std::string
{
    const std::string k_Mod = UnitDisplayModule(mod);
    if (k_Mod.empty())
    {
        return std::string(name);
    }
    return k_Mod + "::" + std::string(name);
}

auto BuildFunctionContract(const Unit& unit, const Function& fn) -> SymbolContract
{
    SymbolContract c;
    c.m_Kind = fn.m_Receiver || fn.m_MethodType.HasValue() ? "method" : "fn";
    std::string symName = fn.m_Name;
    if (fn.m_MethodType.HasValue())
    {
        symName = DisplayType(*fn.m_MethodType) + "." + fn.m_Name;
    }
    c.m_Symbol = QualifySymbol(unit.m_Module, symName);
    c.m_ImportPath = UnitDisplayModule(unit.m_Module);
    c.m_Signature = unit.m_Source ? DisplayFunction(fn, unit.m_Source->m_Text) : DisplayFunction(fn);
    c.m_IsCopy = false;
    if (fn.m_Result.m_Form == Type::Form::Result && fn.m_Result.m_Error)
    {
        c.m_Fails = DisplayType(*fn.m_Result.m_Error);
    }
    c.m_Visibility = fn.m_PublicSymbol ? "pub" : "private";
    if (unit.m_Source)
    {
        c.m_Doc = ExtractDocText(*unit.m_Source, fn.m_Doc);
        c.m_Span = MakeSpanJson(*unit.m_Source, fn.m_Span);
    }
    return c;
}

auto BuildStructContract(const Unit& unit, const Structure& st) -> SymbolContract
{
    SymbolContract c;
    c.m_Kind = "struct";
    c.m_Symbol = QualifySymbol(unit.m_Module, st.m_Name);
    c.m_ImportPath = UnitDisplayModule(unit.m_Module);
    std::string sig = (st.m_PublicSymbol ? "pub " : "");
    sig += st.m_CUnion ? "c union " : st.m_CLayout ? "c struct " : st.m_Distinct ? "distinct " : "struct ";
    sig += st.m_Name;
    if (!st.m_Generics.empty())
    {
        sig += '<';
        for (size_t i = 0; i < st.m_Generics.size(); ++i)
        {
            if (i > 0)
            {
                sig += ", ";
            }
            sig += st.m_Generics[i].m_Name;
        }
        sig += '>';
    }
    c.m_Signature = sig;
    for (const auto& f : st.m_Fields)
    {
        c.m_Fields.push_back({f.m_Name, DisplayType(f.m_Type), f.m_PublicSymbol ? "pub" : "private"});
    }
    c.m_IsCopy = st.m_Type.Copyable();
    c.m_Visibility = st.m_PublicSymbol ? "pub" : "private";
    if (unit.m_Source)
    {
        c.m_Doc = ExtractDocText(*unit.m_Source, st.m_Doc);
        c.m_Span = MakeSpanJson(*unit.m_Source, st.m_Span);
    }
    return c;
}

auto BuildEnumContract(const Unit& unit, const Enumeration& en) -> SymbolContract
{
    SymbolContract c;
    c.m_Kind = "enum";
    c.m_Symbol = QualifySymbol(unit.m_Module, en.m_Name);
    c.m_ImportPath = UnitDisplayModule(unit.m_Module);
    std::string sig = (en.m_PublicSymbol ? "pub " : "");
    sig += "enum " + en.m_Name;
    if (!en.m_Generics.empty())
    {
        sig += '<';
        for (size_t i = 0; i < en.m_Generics.size(); ++i)
        {
            if (i > 0)
            {
                sig += ", ";
            }
            sig += en.m_Generics[i].m_Name;
        }
        sig += '>';
    }
    if (en.m_ReprType.HasValue())
    {
        sig += ": " + DisplayType(*en.m_ReprType);
    }
    c.m_Signature = sig;
    for (size_t i = 0; i < en.m_Variants.size(); ++i)
    {
        const auto& v = en.m_Variants[i];
        VariantContract vc;
        vc.m_Name = v.m_Name;
        for (const auto& f : v.m_Fields)
        {
            vc.m_PayloadTypes.push_back(DisplayType(f.m_Type));
        }
        vc.m_Discriminant = v.m_HasDiscriminant ? WideDecimal(v.m_DiscriminantValue) : std::to_string(i);
        c.m_Variants.push_back(std::move(vc));
    }
    c.m_IsCopy = en.m_Type.Copyable();
    c.m_Visibility = en.m_PublicSymbol ? "pub" : "private";
    if (unit.m_Source)
    {
        c.m_Doc = ExtractDocText(*unit.m_Source, en.m_Doc);
        c.m_Span = MakeSpanJson(*unit.m_Source, en.m_Span);
    }
    return c;
}

auto BuildInterfaceContract(const Unit& unit, const Interface& iface) -> SymbolContract
{
    SymbolContract c;
    c.m_Kind = "interface";
    c.m_Symbol = QualifySymbol(unit.m_Module, iface.m_Name);
    c.m_ImportPath = UnitDisplayModule(unit.m_Module);
    std::string sig = (iface.m_PublicSymbol ? "pub " : "");
    if (iface.m_UnsafeInterface)
    {
        sig += "unsafe ";
    }
    sig += "interface " + iface.m_Name;
    c.m_Signature = sig;
    c.m_IsCopy = false;
    c.m_Visibility = iface.m_PublicSymbol ? "pub" : "private";
    if (unit.m_Source)
    {
        c.m_Doc = ExtractDocText(*unit.m_Source, iface.m_Doc);
        c.m_Span = MakeSpanJson(*unit.m_Source, iface.m_Span);
    }
    return c;
}

auto BuildConstContract(const Unit& unit, const Constant& k) -> SymbolContract
{
    SymbolContract c;
    c.m_Kind = "const";
    c.m_Symbol = QualifySymbol(unit.m_Module, k.m_Name);
    c.m_ImportPath = UnitDisplayModule(unit.m_Module);
    c.m_Signature =
        (k.m_PublicSymbol ? std::string("pub ") : std::string()) + "const " + k.m_Name + ": " + DisplayType(k.m_Type);
    c.m_IsCopy = k.m_Type.Copyable();
    c.m_Visibility = k.m_PublicSymbol ? "pub" : "private";
    if (unit.m_Source)
    {
        c.m_Doc = ExtractDocText(*unit.m_Source, k.m_Doc);
        c.m_Span = MakeSpanJson(*unit.m_Source, k.m_Span);
    }
    return c;
}

auto BuildGlobalContract(const Unit& unit, const GlobalDeclaration& g) -> SymbolContract
{
    SymbolContract c;
    c.m_Kind = "static";
    c.m_Symbol = QualifySymbol(unit.m_Module, g.m_Name);
    c.m_ImportPath = UnitDisplayModule(unit.m_Module);
    const std::string k_Kw = g.m_IsStatic ? "static " : (g.m_MutableBinding ? "var " : "let ");
    c.m_Signature =
        (g.m_PublicSymbol ? std::string("pub ") : std::string()) + k_Kw + g.m_Name + ": " + DisplayType(g.m_Type);
    c.m_IsCopy = g.m_Type.Copyable();
    c.m_Visibility = g.m_PublicSymbol ? "pub" : "private";
    if (unit.m_Source)
    {
        c.m_Doc = ExtractDocText(*unit.m_Source, g.m_Doc);
        c.m_Span = MakeSpanJson(*unit.m_Source, g.m_Span);
    }
    return c;
}

auto BuildAliasContract(const Unit& unit, const TypeAlias& alias) -> SymbolContract
{
    SymbolContract c;
    c.m_Kind = "type_alias";
    c.m_Symbol = QualifySymbol(unit.m_Module, alias.m_Name);
    c.m_ImportPath = UnitDisplayModule(unit.m_Module);
    const Type& resolved = alias.m_Resolved.HasValue() ? *alias.m_Resolved : alias.m_Target;
    c.m_Signature = (alias.m_PublicSymbol ? std::string("pub ") : std::string()) + "type " + alias.m_Name + " = " +
                    DisplayType(resolved);
    c.m_IsCopy = resolved.Copyable();
    c.m_Visibility = alias.m_PublicSymbol ? "pub" : "private";
    if (unit.m_Source)
    {
        c.m_Doc = ExtractDocText(*unit.m_Source, alias.m_Doc);
        c.m_Span = MakeSpanJson(*unit.m_Source, alias.m_Span);
    }
    return c;
}

auto BuildFieldContract(const Unit& unit, const Structure& st, const Field& f) -> SymbolContract
{
    SymbolContract c;
    c.m_Kind = "field";
    c.m_Symbol = QualifySymbol(unit.m_Module, st.m_Name + "." + f.m_Name);
    c.m_ImportPath = UnitDisplayModule(unit.m_Module);
    c.m_Signature = (f.m_PublicSymbol ? std::string("pub ") : std::string()) + f.m_Name + ": " + DisplayType(f.m_Type);
    c.m_IsCopy = f.m_Type.Copyable();
    c.m_Visibility = f.m_PublicSymbol ? "pub" : "private";
    if (unit.m_Source)
    {
        c.m_Doc = ExtractDocText(*unit.m_Source, f.m_Doc);
        c.m_Span = MakeSpanJson(*unit.m_Source, f.m_Span);
    }
    return c;
}

auto ContractToJson(const SymbolContract& c) -> std::string
{
    std::string out = "{\"schema_version\":\"1.0\"";
    out += ",\"kind\":" + Support::JsonString(c.m_Kind);
    out += ",\"symbol\":" + Support::JsonString(c.m_Symbol);
    out += ",\"signature\":" + Support::JsonString(c.m_Signature);
    out += ",\"fields\":[";
    for (size_t i = 0; i < c.m_Fields.size(); ++i)
    {
        if (i > 0)
        {
            out.push_back(',');
        }
        const auto& f = c.m_Fields[i];
        out += "{\"name\":" + Support::JsonString(f.m_Name) + ",\"type\":" + Support::JsonString(f.m_Type) +
               ",\"visibility\":" + Support::JsonString(f.m_Visibility) + "}";
    }
    out += "],\"variants\":[";
    for (size_t i = 0; i < c.m_Variants.size(); ++i)
    {
        if (i > 0)
        {
            out.push_back(',');
        }
        const auto& v = c.m_Variants[i];
        out += "{\"name\":" + Support::JsonString(v.m_Name) + ",\"payload_types\":[";
        for (size_t pi = 0; pi < v.m_PayloadTypes.size(); ++pi)
        {
            if (pi > 0)
            {
                out.push_back(',');
            }
            out += Support::JsonString(v.m_PayloadTypes[pi]);
        }
        out += "],\"discriminant\":" + v.m_Discriminant + "}";
    }
    out += ']';
    out += std::string(",\"is_copy\":") + (c.m_IsCopy ? "true" : "false");
    out += ",\"fails\":" + (c.m_Fails ? Support::JsonString(*c.m_Fails) : std::string("null"));
    out += ",\"visibility\":" + Support::JsonString(c.m_Visibility);
    out += ",\"import_path\":" + Support::JsonString(c.m_ImportPath);
    out += ",\"doc\":" + (c.m_Doc ? Support::JsonString(*c.m_Doc) : std::string("null"));
    out += ",\"span\":{\"file\":" + Support::JsonString(c.m_Span.m_File) +
           ",\"start_line\":" + std::to_string(c.m_Span.m_StartLine) +
           ",\"start_col\":" + std::to_string(c.m_Span.m_StartCol) +
           ",\"end_line\":" + std::to_string(c.m_Span.m_EndLine) + ",\"end_col\":" + std::to_string(c.m_Span.m_EndCol) +
           ",\"start_byte\":" + std::to_string(c.m_Span.m_StartByte) +
           ",\"end_byte\":" + std::to_string(c.m_Span.m_EndByte) + "}}\n";
    return out;
}

auto ContractToText(const SymbolContract& c) -> std::string
{
    std::string out = c.m_Kind + " " + c.m_Symbol + "\n";
    out += "  signature: " + c.m_Signature + "\n";
    out += "  visibility: " + c.m_Visibility + "\n";
    out += std::string("  is_copy: ") + (c.m_IsCopy ? "true" : "false") + "\n";
    if (c.m_Fails)
    {
        out += "  fails: " + *c.m_Fails + "\n";
    }
    if (!c.m_ImportPath.empty())
    {
        out += "  import_path: " + c.m_ImportPath + "\n";
    }
    for (const auto& f : c.m_Fields)
    {
        out += "  field " + f.m_Visibility + " " + f.m_Name + ": " + f.m_Type + "\n";
    }
    for (const auto& v : c.m_Variants)
    {
        out += "  variant " + v.m_Name + " = " + v.m_Discriminant + "\n";
    }
    if (c.m_Doc)
    {
        out += "  doc: " + *c.m_Doc + "\n";
    }
    out += "  at: " + c.m_Span.m_File + ":" + std::to_string(c.m_Span.m_StartLine) + ":" +
           std::to_string(c.m_Span.m_StartCol) + "\n";
    return out;
}

auto SpanContains(Span outer, size_t offset) -> bool
{
    return outer.m_Start <= offset && offset < outer.m_End;
}

auto SpanLen(Span s) -> size_t
{
    return s.m_End >= s.m_Start ? (s.m_End - s.m_Start) : SIZE_MAX;
}

auto FindUnitByPath(const Program& program, const std::string& path) -> const Unit*
{
    for (const auto& unit : program.m_Units)
    {
        if (unit && unit->m_Source && SameFile(unit->m_Source->m_Path, path))
        {
            return unit.get();
        }
    }
    return nullptr;
}

auto ResolveContractFromReference(const Program& program, const SymbolReference& ref) -> std::optional<SymbolContract>
{
    const Unit* defUnit = FindUnitByPath(program, ref.m_Target.empty() ? ref.m_File : ref.m_Target);
    if (!defUnit || !defUnit->m_Source)
    {
        return std::nullopt;
    }
    const auto k_DeclStart = ref.m_Declaration.m_Start;
    const auto k_Matches = [&](Span outer)
    {
        return outer.m_Start <= k_DeclStart && k_DeclStart <= outer.m_End;
    };

    switch (ref.m_Kind)
    {
    case SymbolReference::Kind::Function:
    case SymbolReference::Kind::Method:
        for (const auto& fn : defUnit->m_Module.m_Functions)
        {
            if (k_Matches(fn.m_Span))
            {
                return BuildFunctionContract(*defUnit, fn);
            }
        }
        break;
    case SymbolReference::Kind::Structure:
        for (const auto& st : defUnit->m_Module.m_Structures)
        {
            if (k_Matches(st.m_Span))
            {
                return BuildStructContract(*defUnit, st);
            }
        }
        break;
    case SymbolReference::Kind::Enumeration:
        for (const auto& en : defUnit->m_Module.m_Enumerations)
        {
            if (k_Matches(en.m_Span))
            {
                return BuildEnumContract(*defUnit, en);
            }
        }
        break;
    case SymbolReference::Kind::Field:
        for (const auto& st : defUnit->m_Module.m_Structures)
        {
            if (!k_Matches(st.m_Span))
            {
                continue;
            }
            for (const auto& f : st.m_Fields)
            {
                if (k_Matches(f.m_Span))
                {
                    return BuildFieldContract(*defUnit, st, f);
                }
            }
        }
        break;
    case SymbolReference::Kind::Variant:
        for (const auto& en : defUnit->m_Module.m_Enumerations)
        {
            if (!k_Matches(en.m_Span))
            {
                continue;
            }
            for (size_t i = 0; i < en.m_Variants.size(); ++i)
            {
                if (k_Matches(en.m_Variants[i].m_Span))
                {
                    return BuildEnumContract(*defUnit, en);
                }
            }
        }
        break;
    case SymbolReference::Kind::Constant:
        for (const auto& k : defUnit->m_Module.m_Constants)
        {
            if (k_Matches(k.m_Span))
            {
                return BuildConstContract(*defUnit, k);
            }
        }
        for (const auto& g : defUnit->m_Module.m_Globals)
        {
            if (k_Matches(g.m_Span))
            {
                return BuildGlobalContract(*defUnit, g);
            }
        }
        break;
    case SymbolReference::Kind::Alias:
        for (const auto& a : defUnit->m_Module.m_Aliases)
        {
            if (k_Matches(a.m_Span))
            {
                return BuildAliasContract(*defUnit, a);
            }
        }
        break;
    case SymbolReference::Kind::Local:
    {
        if (ref.m_Declaration.m_End > ref.m_Declaration.m_Start &&
            ref.m_Declaration.m_End <= defUnit->m_Source->m_Text.size())
        {
            const std::string k_Name = defUnit->m_Source->m_Text.substr(
                ref.m_Declaration.m_Start, ref.m_Declaration.m_End - ref.m_Declaration.m_Start);
            for (const auto& fn : defUnit->m_Module.m_Functions)
            {
                if (!k_Matches(fn.m_Span))
                {
                    continue;
                }
                for (const auto& p : fn.m_Parameters)
                {
                    if (p.m_Name == k_Name && k_Matches(p.m_Span))
                    {
                        SymbolContract c;
                        c.m_Kind = "field";
                        c.m_Symbol = QualifySymbol(defUnit->m_Module, fn.m_Name + "." + p.m_Name);
                        c.m_Signature = p.m_Name + ": " + DisplayType(p.m_Type);
                        c.m_IsCopy = p.m_Type.Copyable();
                        c.m_Visibility = "private";
                        c.m_ImportPath = UnitDisplayModule(defUnit->m_Module);
                        c.m_Span = MakeSpanJson(*defUnit->m_Source, ref.m_Declaration);
                        return c;
                    }
                }
                // Walk statements to find binding type.
                struct LocalFinder
                {
                    std::string_view m_Name;
                    Span m_Decl;
                    std::optional<Type> m_Type;
                    void VisitStmt(const Stmt& st)
                    {
                        if (m_Type)
                        {
                            return;
                        }
                        if ((st.m_Kind == Stmt::Kind::Binding || st.m_Kind == Stmt::Kind::IfLet ||
                             st.m_Kind == Stmt::Kind::For) &&
                            st.m_Name == m_Name && st.m_Span.m_Start <= m_Decl.m_Start &&
                            m_Decl.m_End <= st.m_Span.m_End)
                        {
                            m_Type = st.m_Type;
                            return;
                        }
                        for (const auto& inner : st.m_Statements)
                        {
                            if (inner)
                            {
                                VisitStmt(*inner);
                            }
                        }
                        for (const Stmt* br :
                             {st.m_Body.Get(), st.m_Otherwise.Get(), st.m_Init.Get(), st.m_Increment.Get()})
                        {
                            if (br)
                            {
                                VisitStmt(*br);
                            }
                        }
                    }
                };
                LocalFinder lf{k_Name, ref.m_Declaration, std::nullopt};
                if (fn.m_Body)
                {
                    lf.VisitStmt(*fn.m_Body);
                }
                if (lf.m_Type)
                {
                    SymbolContract c;
                    c.m_Kind = "field";
                    c.m_Symbol = k_Name;
                    c.m_Signature = k_Name + ": " + DisplayType(*lf.m_Type);
                    c.m_IsCopy = lf.m_Type->Copyable();
                    c.m_Visibility = "private";
                    c.m_ImportPath = UnitDisplayModule(defUnit->m_Module);
                    c.m_Span = MakeSpanJson(*defUnit->m_Source, ref.m_Declaration);
                    return c;
                }
            }
        }
        break;
    }
    case SymbolReference::Kind::Module:
        break;
    }
    return std::nullopt;
}

auto FindDeclarationAtOffset(const Unit& unit, size_t offset) -> std::optional<SymbolContract>
{
    const auto& mod = unit.m_Module;
    for (const auto& st : mod.m_Structures)
    {
        if (!SpanContains(st.m_Span, offset))
        {
            continue;
        }
        for (const auto& f : st.m_Fields)
        {
            if (SpanContains(f.m_Span, offset))
            {
                return BuildFieldContract(unit, st, f);
            }
        }
        return BuildStructContract(unit, st);
    }
    for (const auto& en : mod.m_Enumerations)
    {
        if (SpanContains(en.m_Span, offset))
        {
            return BuildEnumContract(unit, en);
        }
    }
    for (const auto& iface : mod.m_Interfaces)
    {
        if (SpanContains(iface.m_Span, offset))
        {
            return BuildInterfaceContract(unit, iface);
        }
    }
    for (const auto& k : mod.m_Constants)
    {
        if (SpanContains(k.m_Span, offset))
        {
            return BuildConstContract(unit, k);
        }
    }
    for (const auto& g : mod.m_Globals)
    {
        if (SpanContains(g.m_Span, offset))
        {
            return BuildGlobalContract(unit, g);
        }
    }
    for (const auto& a : mod.m_Aliases)
    {
        if (SpanContains(a.m_Span, offset))
        {
            return BuildAliasContract(unit, a);
        }
    }
    for (const auto& fn : mod.m_Functions)
    {
        if (SpanContains(fn.m_Span, offset))
        {
            return BuildFunctionContract(unit, fn);
        }
    }
    return std::nullopt;
}

auto NormalizeQuery(std::string_view q) -> std::string
{
    std::string out(q);
    for (size_t pos = 0; (pos = out.find("::", pos)) != std::string::npos; pos += 1)
    {
        out.replace(pos, 2, ".");
    }
    return out;
}

auto FindContractInProgram(const Program& program, std::string_view query) -> std::optional<SymbolContract>
{
    const std::string k_NormQ = NormalizeQuery(query);
    std::optional<SymbolContract> suffixHit;

    const auto k_Consider = [&](const SymbolContract& c, std::string_view bareName)
    {
        const std::string k_NormSym = NormalizeQuery(c.m_Symbol);
        if (k_NormSym == k_NormQ)
        {
            return true;
        }
        if (!suffixHit)
        {
            if (bareName == query || (k_NormSym.size() > k_NormQ.size() && k_NormSym.ends_with(k_NormQ) &&
                                      k_NormSym[k_NormSym.size() - k_NormQ.size() - 1] == '.'))
            {
                suffixHit = c;
            }
        }
        return false;
    };

    for (const auto& unit : program.m_Units)
    {
        if (!unit)
        {
            continue;
        }
        const auto& mod = unit->m_Module;
        for (const auto& fn : mod.m_Functions)
        {
            if (fn.m_Name.find('$') != std::string::npos)
            {
                continue;
            }
            auto c = BuildFunctionContract(*unit, fn);
            const std::string k_Bare =
                fn.m_MethodType.HasValue() ? (DisplayType(*fn.m_MethodType) + "." + fn.m_Name) : fn.m_Name;
            if (k_Consider(c, k_Bare))
            {
                return c;
            }
        }
        for (const auto& st : mod.m_Structures)
        {
            if (st.m_Name.find('$') != std::string::npos)
            {
                continue;
            }
            auto c = BuildStructContract(*unit, st);
            if (k_Consider(c, st.m_Name))
            {
                return c;
            }
            for (const auto& f : st.m_Fields)
            {
                auto fc = BuildFieldContract(*unit, st, f);
                if (k_Consider(fc, st.m_Name + "." + f.m_Name))
                {
                    return fc;
                }
            }
        }
        for (const auto& en : mod.m_Enumerations)
        {
            if (en.m_Name.find('$') != std::string::npos)
            {
                continue;
            }
            auto c = BuildEnumContract(*unit, en);
            if (k_Consider(c, en.m_Name))
            {
                return c;
            }
        }
        for (const auto& iface : mod.m_Interfaces)
        {
            auto c = BuildInterfaceContract(*unit, iface);
            if (k_Consider(c, iface.m_Name))
            {
                return c;
            }
        }
        for (const auto& k : mod.m_Constants)
        {
            if (k.m_Name.find('$') != std::string::npos)
            {
                continue;
            }
            auto c = BuildConstContract(*unit, k);
            if (k_Consider(c, k.m_Name))
            {
                return c;
            }
        }
        for (const auto& g : mod.m_Globals)
        {
            auto c = BuildGlobalContract(*unit, g);
            if (k_Consider(c, g.m_Name))
            {
                return c;
            }
        }
        for (const auto& a : mod.m_Aliases)
        {
            auto c = BuildAliasContract(*unit, a);
            if (k_Consider(c, a.m_Name))
            {
                return c;
            }
        }
    }
    return suffixHit;
}

auto ContractFromQueryRecord(const Query::SymbolRecord& rec, const std::vector<Query::SymbolRecord>& allRecords)
    -> SymbolContract
{
    SymbolContract c;
    if (rec.m_Kind == "associated_fn")
    {
        c.m_Kind = "method";
    }
    else if (rec.m_Kind == "global")
    {
        c.m_Kind = "static";
    }
    else if (rec.m_Kind == "type")
    {
        c.m_Kind = "type_alias";
    }
    else
    {
        c.m_Kind = rec.m_Kind;
    }
    c.m_Symbol = rec.m_Path.empty() ? rec.m_Name : rec.m_Path;
    c.m_Signature = rec.m_Signature;
    c.m_Visibility = rec.m_PublicPaths.empty() ? "private" : "pub";
    c.m_ImportPath = rec.m_Module;
    c.m_Fails = rec.m_Fails;
    c.m_IsCopy = !rec.m_LinearType && rec.m_Kind != "fn" && rec.m_Kind != "method" && rec.m_Kind != "associated_fn" &&
                 rec.m_Kind != "interface";
    if (!rec.m_Doc.empty())
    {
        c.m_Doc = rec.m_Doc;
    }
    else if (!rec.m_Summary.empty())
    {
        c.m_Doc = rec.m_Summary;
    }
    if (rec.m_Source)
    {
        c.m_Span.m_File = NormalizeSlash(rec.m_Source->m_Path);
        c.m_Span.m_StartLine = rec.m_Source->m_Line == 0 ? 1 : rec.m_Source->m_Line;
        c.m_Span.m_EndLine = c.m_Span.m_StartLine;
    }
    // Gather fields/variants from sibling records belonging to this owner.
    if (rec.m_Kind == "struct" || rec.m_Kind == "enum")
    {
        size_t variantIdx = 0;
        for (const auto& other : allRecords)
        {
            if (other.m_Module != rec.m_Module || !other.m_Owner || *other.m_Owner != rec.m_Name)
            {
                continue;
            }
            if (rec.m_Kind == "struct" && other.m_Kind == "field")
            {
                std::string fieldType = other.m_ReturnType.value_or(other.m_Signature);
                if (const size_t k_Colon = fieldType.find(':'); k_Colon != std::string::npos)
                {
                    fieldType = fieldType.substr(k_Colon + 1);
                    while (!fieldType.empty() && fieldType.front() == ' ')
                    {
                        fieldType.erase(fieldType.begin());
                    }
                }
                c.m_Fields.push_back({other.m_Name, fieldType, other.m_PublicPaths.empty() ? "private" : "pub"});
            }
            else if (rec.m_Kind == "enum" && other.m_Kind == "variant")
            {
                VariantContract vc;
                vc.m_Name = other.m_Name;
                for (const auto& p : other.m_Parameters)
                {
                    vc.m_PayloadTypes.push_back(p.m_Type);
                }
                vc.m_Discriminant = std::to_string(variantIdx++);
                c.m_Variants.push_back(std::move(vc));
            }
        }
    }
    return c;
}

auto RunSymbolMode(const InspectArgs& args) -> int
{
    if (args.m_Positionals.empty())
    {
        return EmitCliError(args.m_Format, "INSPECT0001", "missing symbol or file:line:col target", 2);
    }
    const std::string& targetSpec = args.m_Positionals[0];

    // Mode A1: file:line:col lookup
    if (const auto k_Pos = ParsePositionSpec(targetSpec))
    {
        if (!IsExistingFile(k_Pos->m_File))
        {
            return EmitCliError(args.m_Format, "INSPECT0002", "source file not found: " + k_Pos->m_File, 1);
        }
        const auto k_Snap = FindProjectSnapshotForArgs(args, Fs::path(k_Pos->m_File));
        LoadedProgram loaded =
            LoadAndCheckFile(Fs::path(k_Pos->m_File), args, k_Snap ? &(*k_Snap) : nullptr, false, true);
        if (!loaded.m_Program || !loaded.m_EntrySource)
        {
            return EmitCliError(args.m_Format, "INSPECT0003",
                                loaded.m_Error.empty() ? "failed to analyze source file" : loaded.m_Error, 1);
        }
        const size_t k_Byte = ByteOffsetAt(*loaded.m_EntrySource, k_Pos->m_Line, k_Pos->m_Col);
        std::optional<SymbolContract> found;

        // Prefer tightest resolved SymbolReference covering the cursor offset.
        if (loaded.m_Resolutions)
        {
            const SymbolReference* best = nullptr;
            size_t bestLen = SIZE_MAX;
            for (const auto& ref : loaded.m_Resolutions->m_References)
            {
                if (!SameFile(ref.m_File, loaded.m_EntrySource->m_Path))
                {
                    continue;
                }
                if (ref.m_Span.m_Start <= k_Byte && k_Byte <= ref.m_Span.m_End)
                {
                    const size_t k_Len = SpanLen(ref.m_Span);
                    if (!best || k_Len < bestLen)
                    {
                        best = &ref;
                        bestLen = k_Len;
                    }
                }
            }
            if (best)
            {
                found = ResolveContractFromReference(*loaded.m_Program, *best);
            }
        }
        if (!found)
        {
            if (const Unit* unit = FindUnitByPath(*loaded.m_Program, loaded.m_EntrySource->m_Path))
            {
                found = FindDeclarationAtOffset(*unit, k_Byte);
            }
        }
        if (!found)
        {
            return EmitCliError(args.m_Format, "INSPECT0004", "no symbol found at " + targetSpec, 1);
        }
        std::cout << (args.m_Format == Query::OutputFormat::Json ? ContractToJson(*found) : ContractToText(*found));
        return 0;
    }

    // Mode A2: qualified symbol lookup (pkg::Symbol, module::Type, module::Type.method, std::...)
    std::string targetErr;
    const TargetDescription* target = ResolveTargetPtr(args, targetErr);
    if (!target)
    {
        return EmitCliError(args.m_Format, "INSPECT0001", targetErr, 2);
    }
    const LanguageMode k_Mode = ResolveLanguageModeValue(args);
    const auto k_Snap = FindProjectSnapshotForArgs(args);

    // 1. Check project program directly if available and query isn't explicitly std::.
    if (k_Snap && k_Snap->m_Graph && !targetSpec.starts_with("std::") && !targetSpec.starts_with("std."))
    {
        const auto& graph = *k_Snap->m_Graph;
        const auto k_EntryIt = graph.m_Packages.find(graph.m_Entry);
        if (k_EntryIt != graph.m_Packages.end())
        {
            LoadedProgram loaded = LoadAndCheckFile(k_EntryIt->second.m_Entry, args, &(*k_Snap), false, false);
            if (loaded.m_Program)
            {
                if (auto found = FindContractInProgram(*loaded.m_Program, targetSpec))
                {
                    std::cout << (args.m_Format == Query::OutputFormat::Json ? ContractToJson(*found)
                                                                             : ContractToText(*found));
                    return 0;
                }
            }
        }
    }

    // 2. If a second positional arg is a file, check it directly.
    if (args.m_Positionals.size() >= 2 && IsExistingFile(args.m_Positionals[1]))
    {
        LoadedProgram loaded =
            LoadAndCheckFile(Fs::path(args.m_Positionals[1]), args, k_Snap ? &(*k_Snap) : nullptr, false, false);
        if (loaded.m_Program)
        {
            if (auto found = FindContractInProgram(*loaded.m_Program, targetSpec))
            {
                std::cout << (args.m_Format == Query::OutputFormat::Json ? ContractToJson(*found)
                                                                         : ContractToText(*found));
                return 0;
            }
        }
    }

    // 3. Query stdlib index (reusing src/query/SymbolExtract + SymbolSearch).
    const std::optional<Fs::path> k_StdRoot =
        args.m_StdRoot ? std::optional<Fs::path>(*args.m_StdRoot) : Query::LocateStdlibRoot();
    if (k_StdRoot)
    {
        Query::SymbolIndex stdIdx;
        std::string idxErr;
        if (Query::BuildStdlibIndex(*target, k_Mode, *k_StdRoot, stdIdx, idxErr))
        {
            const Query::ExactLookupResult k_Res = Query::ResolveExactApi(stdIdx, targetSpec);
            if (k_Res.m_Status == Query::ExactLookupResult::Status::Found && k_Res.m_Match)
            {
                const Query::SymbolRecord& rec = *k_Res.m_Match;
                // Prefer exact checked Program data (for exact Type::Copyable() and span/doc) if defining file exists.
                if (rec.m_Source && !rec.m_Source->m_Path.empty())
                {
                    const Fs::path k_DefPath = *k_StdRoot / rec.m_Source->m_Path;
                    if (IsExistingFile(k_DefPath.string()))
                    {
                        InspectArgs stdArgs = args;
                        if (!stdArgs.m_ModuleRoot)
                        {
                            stdArgs.m_ModuleRoot = k_StdRoot->string();
                        }
                        LoadedProgram loaded = LoadAndCheckFile(k_DefPath, stdArgs, nullptr, false, false);
                        if (loaded.m_Program)
                        {
                            if (auto exact = FindContractInProgram(*loaded.m_Program,
                                                                   rec.m_Path.empty() ? targetSpec : rec.m_Path))
                            {
                                std::cout << (args.m_Format == Query::OutputFormat::Json ? ContractToJson(*exact)
                                                                                         : ContractToText(*exact));
                                return 0;
                            }
                        }
                    }
                }
                const SymbolContract k_Fallback = ContractFromQueryRecord(rec, stdIdx.m_Records);
                std::cout << (args.m_Format == Query::OutputFormat::Json ? ContractToJson(k_Fallback)
                                                                         : ContractToText(k_Fallback));
                return 0;
            }
        }
    }

    // 4. Query project & dependency symbol indexes if in a project.
    if (k_Snap)
    {
        Query::SymbolIndex projIdx;
        std::optional<Query::QueryError> qErr;
        if (Query::ExtractProjectSymbols(*k_Snap, *target, k_Mode, projIdx, qErr))
        {
            const Query::ExactLookupResult k_Res = Query::ResolveExactApi(projIdx, targetSpec);
            if (k_Res.m_Status == Query::ExactLookupResult::Status::Found && k_Res.m_Match)
            {
                const SymbolContract k_Contract = ContractFromQueryRecord(*k_Res.m_Match, projIdx.m_Records);
                std::cout << (args.m_Format == Query::OutputFormat::Json ? ContractToJson(k_Contract)
                                                                         : ContractToText(k_Contract));
                return 0;
            }
        }
        for (const auto& dep : k_Snap->m_Dependencies)
        {
            Query::SymbolIndex depIdx;
            qErr.reset();
            if (Query::ExtractDependencySymbols(*k_Snap, dep.m_Alias, *target, k_Mode, depIdx, qErr))
            {
                const Query::ExactLookupResult k_Res = Query::ResolveExactApi(depIdx, targetSpec);
                if (k_Res.m_Status == Query::ExactLookupResult::Status::Found && k_Res.m_Match)
                {
                    const SymbolContract k_Contract = ContractFromQueryRecord(*k_Res.m_Match, depIdx.m_Records);
                    std::cout << (args.m_Format == Query::OutputFormat::Json ? ContractToJson(k_Contract)
                                                                             : ContractToText(k_Contract));
                    return 0;
                }
            }
        }
    }

    return EmitCliError(args.m_Format, "INSPECT0004", "symbol not found: " + targetSpec, 1);
}

auto RunLayoutMode(const InspectArgs& args) -> int
{
    if (!args.m_LayoutTarget.has_value() || args.m_LayoutTarget->empty())
    {
        return EmitCliError(args.m_Format, "INSPECT0001", "missing target for --layout", 2);
    }
    const std::string& layoutTarget = *args.m_LayoutTarget;

    std::string targetErr;
    const TargetDescription* target = ResolveTargetPtr(args, targetErr);
    if (!target)
    {
        return EmitCliError(args.m_Format, "INSPECT0001", targetErr, 2);
    }

    LayoutReportOptions opts;
    opts.m_TargetName = target->m_Name ? std::string(target->m_Name) : std::string{};
    opts.m_CacheLineBytes = 64;

    std::optional<Fs::path> sourceFile;
    if (IsExistingFile(layoutTarget))
    {
        sourceFile = Fs::path(layoutTarget);
    }
    else
    {
        opts.m_TypeFilter = layoutTarget;
        if (!args.m_Positionals.empty() && IsExistingFile(args.m_Positionals[0]))
        {
            sourceFile = Fs::path(args.m_Positionals[0]);
        }
    }

    std::optional<Query::ProjectSnapshot> snap;
    if (sourceFile)
    {
        snap = FindProjectSnapshotForArgs(args, sourceFile);
    }
    else
    {
        snap = FindProjectSnapshotForArgs(args);
        if (snap && snap->m_Graph)
        {
            const auto k_EntryIt = snap->m_Graph->m_Packages.find(snap->m_Graph->m_Entry);
            if (k_EntryIt != snap->m_Graph->m_Packages.end())
            {
                sourceFile = k_EntryIt->second.m_Entry;
            }
        }
    }

    if (sourceFile)
    {
        LoadedProgram loaded = LoadAndCheckFile(*sourceFile, args, snap ? &(*snap) : nullptr, false, false);
        if (!loaded.m_Program)
        {
            return EmitCliError(args.m_Format, "INSPECT0003",
                                loaded.m_Error.empty() ? "failed to analyze source file" : loaded.m_Error, 1);
        }
        std::cout << (args.m_Format == Query::OutputFormat::Json ? DetailedLayoutReportJson(*loaded.m_Program, opts)
                                                                 : DetailedLayoutReportText(*loaded.m_Program, opts));
        return 0;
    }

    // Standalone primitive/pointer/optional/array/tuple type layout without a source file.
    if (args.m_Format == Query::OutputFormat::Json)
    {
        std::cout << StandaloneTypeLayoutJson(layoutTarget, *target, opts.m_TargetName, opts.m_CacheLineBytes);
    }
    else
    {
        std::cout << StandaloneTypeLayoutText(layoutTarget, *target, opts.m_TargetName, opts.m_CacheLineBytes);
    }
    return 0;
}

auto TrimPlaceSymbol(std::string_view raw) -> std::string
{
    while (!raw.empty() && std::isspace(static_cast<unsigned char>(raw.front())) != 0)
    {
        raw.remove_prefix(1);
    }
    while (!raw.empty() && std::isspace(static_cast<unsigned char>(raw.back())) != 0)
    {
        raw.remove_suffix(1);
    }
    if (raw.starts_with("&mut") || raw.starts_with("move"))
    {
        raw.remove_prefix(4);
    }
    else if (raw.starts_with('&'))
    {
        raw.remove_prefix(1);
    }
    while (!raw.empty() && std::isspace(static_cast<unsigned char>(raw.front())) != 0)
    {
        raw.remove_prefix(1);
    }
    return std::string(raw);
}

auto ExtractSliceText(const Source& source, Span span) -> std::string
{
    if (span.m_End <= span.m_Start || span.m_End > source.m_Text.size())
    {
        return {};
    }
    return source.m_Text.substr(span.m_Start, span.m_End - span.m_Start);
}

auto CollectOwnershipEvents(const Program& program, const Unit& unit, const BorrowFacts& facts)
    -> std::vector<OwnershipEvent>
{
    std::vector<OwnershipEvent> events;
    if (!unit.m_Source)
    {
        return events;
    }
    const Source& source = *unit.m_Source;

    // Track moved whole-local names (from compiler-verified MoveFacts) to refine scope-exit drop reasons.
    std::map<std::string, std::vector<size_t>> movedOffsets;

    // 1. Exact compiler-verified borrow loans from BorrowFacts.
    for (const auto& loan : facts.m_Loans)
    {
        if (!loan.m_Source || !SameFile(loan.m_Source->m_Path, source.m_Path))
        {
            continue;
        }
        const auto [k_SLine, k_SCol] = source.Position(std::min(loan.m_Taken.m_Start, source.m_Text.size()));
        const size_t k_EndByte = !loan.m_Live.empty() ? loan.m_Live.back().m_End : loan.m_Taken.m_End;
        const auto [k_ELine, k_ECol] = source.Position(std::min(k_EndByte, source.m_Text.size()));
        const std::string k_Raw = ExtractSliceText(source, loan.m_Taken);
        const std::string k_Sym = TrimPlaceSymbol(k_Raw);
        OwnershipEvent ev;
        ev.m_Line = k_SLine;
        ev.m_Col = k_SCol;
        ev.m_EndLine = k_ELine;
        ev.m_EndCol = k_ECol;
        ev.m_Symbol = k_Sym.empty() ? k_Raw : k_Sym;
        ev.m_Kind = loan.m_Mut ? "mut_borrow" : "shared_borrow";
        ev.m_Detail = "borrowed " + (k_Raw.empty() ? ev.m_Symbol : k_Raw) +
                      "; live uses: " + std::to_string(loan.m_Live.size()) + "; loan ends at " +
                      std::to_string(k_ELine) + ":" + std::to_string(k_ECol);
        events.push_back(std::move(ev));
    }

    // 2. Exact compiler-verified moves from BorrowFacts.
    for (const auto& mv : facts.m_Moves)
    {
        if (!mv.m_Source || !SameFile(mv.m_Source->m_Path, source.m_Path))
        {
            continue;
        }
        const auto [k_SLine, k_SCol] = source.Position(std::min(mv.m_Site.m_Start, source.m_Text.size()));
        const auto [k_ELine, k_ECol] = source.Position(std::min(mv.m_Site.m_End, source.m_Text.size()));
        const std::string k_Raw = ExtractSliceText(source, mv.m_Value);
        const std::string k_Sym = TrimPlaceSymbol(k_Raw);
        if (!k_Sym.empty())
        {
            movedOffsets[k_Sym].push_back(mv.m_Site.m_Start);
        }
        OwnershipEvent ev;
        ev.m_Line = k_SLine;
        ev.m_Col = k_SCol;
        ev.m_EndLine = k_ELine;
        ev.m_EndCol = k_ECol;
        ev.m_Symbol = k_Sym.empty() ? k_Raw : k_Sym;
        ev.m_Kind = "move";
        ev.m_Detail = mv.m_Certain ? "move" : "conditional move";
        events.push_back(std::move(ev));
    }

    // Build link_name and Function* -> owning Unit* lookups for exact Doc::DeriveContract checks.
    std::map<std::string_view, std::pair<const Unit*, const Function*>> byLinkName;
    std::map<const Function*, const Unit*> unitByFn;
    for (const auto& u : program.m_Units)
    {
        if (!u)
        {
            continue;
        }
        for (const auto& f : u->m_Module.m_Functions)
        {
            unitByFn[&f] = u.get();
            if (!f.m_LinkName.empty())
            {
                byLinkName[f.m_LinkName] = {u.get(), &f};
            }
        }
    }
    Doc::ContractIndex contractCache = Doc::BuildContractIndex(program);

    // 3. Heap allocations and compiler-verified scope-exit / return / overwrite / discard drops.
    enum class FlowExit : uint8_t
    {
        Normal,
        Return,
        Jump,
    };

    struct ScopeLocal
    {
        std::string m_Name;
        int m_Symbol = -1;
        size_t m_DeclByte = 0;
        bool m_NeedsCleanup = false;
        bool m_MovedUnconditionally = false;
        bool m_MovedConditionally = false;
    };

    struct OwnershipWalker
    {
        const Program& m_Program;
        const Source& m_Source;
        const std::map<std::string_view, std::pair<const Unit*, const Function*>>& m_ByLinkName;
        const std::map<const Function*, const Unit*>& m_UnitByFn;
        const std::map<std::string, std::vector<size_t>>& m_MovedOffsets;
        Doc::ContractIndex& m_ContractCache;
        std::vector<OwnershipEvent>& m_Events;
        std::vector<std::vector<ScopeLocal>> m_Scopes;
        std::set<std::pair<size_t, size_t>> m_HeapAllocSpans;

        void EmitHeapAlloc(Span span, const std::string& sym, const std::string& detail)
        {
            const std::pair<size_t, size_t> k_Key{span.m_Start, span.m_End};
            if (!m_HeapAllocSpans.insert(k_Key).second)
            {
                return;
            }
            const auto [k_SLine, k_SCol] = m_Source.Position(std::min(span.m_Start, m_Source.m_Text.size()));
            const auto [k_ELine, k_ECol] = m_Source.Position(std::min(span.m_End, m_Source.m_Text.size()));
            OwnershipEvent ev;
            ev.m_Line = k_SLine;
            ev.m_Col = k_SCol;
            ev.m_EndLine = k_ELine;
            ev.m_EndCol = k_ECol;
            ev.m_Symbol = sym;
            ev.m_Kind = "heap_alloc";
            ev.m_Detail = detail;
            m_Events.push_back(std::move(ev));
        }

        void EmitDrop(Span at, const std::string& sym, const std::string& reason)
        {
            const size_t k_Byte = std::min(at.m_End > 0 ? at.m_End : at.m_Start, m_Source.m_Text.size());
            const auto [k_Line, k_Col] = m_Source.Position(k_Byte);
            OwnershipEvent ev;
            ev.m_Line = k_Line;
            ev.m_Col = k_Col;
            ev.m_EndLine = k_Line;
            ev.m_EndCol = k_Col;
            ev.m_Symbol = sym;
            ev.m_Kind = "drop";
            ev.m_Reason = reason;
            ev.m_Detail = reason;
            m_Events.push_back(std::move(ev));
        }

        void MarkLocalMoved(int sym, std::string_view name, bool conditional)
        {
            for (auto it = m_Scopes.rbegin(); it != m_Scopes.rend(); ++it)
            {
                for (auto& local : *it)
                {
                    if ((sym >= 0 && local.m_Symbol == sym) || (sym < 0 && !name.empty() && local.m_Name == name))
                    {
                        if (conditional)
                        {
                            local.m_MovedConditionally = true;
                        }
                        else
                        {
                            local.m_MovedUnconditionally = true;
                        }
                        return;
                    }
                }
            }
        }

        void VisitExpr(const Expr& e, bool inConditional)
        {
            if (e.m_Kind == Expr::Kind::New)
            {
                EmitHeapAlloc(e.m_Span, DisplayType(e.m_Type), "explicit new allocation");
            }
            else if (e.m_Kind == Expr::Kind::Call || e.m_Kind == Expr::Kind::MethodCall)
            {
                const std::string k_CalleeText =
                    !e.m_LinkName.Empty() ? e.m_LinkName.Str() : (!e.m_Text.empty() ? e.m_Text : std::string{});
                if (e.m_Type.m_Form == Type::Form::Owner && e.m_Type.m_Element)
                {
                    EmitHeapAlloc(e.m_Span, k_CalleeText.empty() ? DisplayType(e.m_Type) : k_CalleeText,
                                  "returns heap-owned " + DisplayType(e.m_Type));
                }
                else
                {
                    const Unit* calleeUnit = nullptr;
                    const Function* calleeFn = nullptr;
                    if (!e.m_LinkName.Empty())
                    {
                        if (const auto k_It = m_ByLinkName.find(e.m_LinkName.Str()); k_It != m_ByLinkName.end())
                        {
                            calleeUnit = k_It->second.first;
                            calleeFn = k_It->second.second;
                        }
                    }
                    if (!calleeFn && e.m_InstanceCall && e.m_InstanceCall->m_Generic)
                    {
                        if (const auto k_It = m_UnitByFn.find(e.m_InstanceCall->m_Generic); k_It != m_UnitByFn.end())
                        {
                            calleeUnit = k_It->second;
                            calleeFn = e.m_InstanceCall->m_Generic;
                        }
                    }
                    if (calleeUnit && calleeFn)
                    {
                        const auto k_Card = Doc::DeriveContract(m_Program, *calleeUnit, *calleeFn, &m_ContractCache);
                        if (k_Card.m_Alloc == Doc::ContractLevel::Yes)
                        {
                            EmitHeapAlloc(e.m_Span, calleeFn->m_Name, "callee alloc=yes (" + calleeFn->m_Name + ")");
                        }
                    }
                }
            }
            else if (e.m_Kind == Expr::Kind::Move && !e.m_Args.empty() && e.m_Args[0])
            {
                if (e.m_Args[0]->m_Kind == Expr::Kind::Name)
                {
                    MarkLocalMoved(e.m_Args[0]->m_Symbol, e.m_Args[0]->m_Text, inConditional);
                }
            }
            for (const auto& arg : e.m_Args)
            {
                if (arg)
                {
                    VisitExpr(*arg, inConditional);
                }
            }
            for (const auto& arm : e.m_Arms)
            {
                if (!arm)
                {
                    continue;
                }
                if (arm->m_Guard)
                {
                    VisitExpr(*arm->m_Guard, true);
                }
                if (arm->m_Expr)
                {
                    VisitExpr(*arm->m_Expr, true);
                }
                if (arm->m_Body)
                {
                    VisitStmt(*arm->m_Body, true);
                }
            }
        }

        void DropScopeAt(const std::vector<ScopeLocal>& scope, Span at, std::string_view baseReason)
        {
            for (auto it = scope.rbegin(); it != scope.rend(); ++it)
            {
                if (!it->m_NeedsCleanup || it->m_MovedUnconditionally)
                {
                    continue;
                }
                bool movedByFact = it->m_MovedConditionally;
                if (!movedByFact)
                {
                    if (const auto k_MIt = m_MovedOffsets.find(it->m_Name); k_MIt != m_MovedOffsets.end())
                    {
                        for (const size_t k_Off : k_MIt->second)
                        {
                            if (k_Off >= it->m_DeclByte && k_Off <= at.m_End)
                            {
                                movedByFact = true;
                                break;
                            }
                        }
                    }
                }
                const std::string k_Reason =
                    movedByFact ? (std::string(baseReason) + " (if not moved)") : std::string(baseReason);
                EmitDrop(at, it->m_Name, k_Reason);
            }
        }

        auto VisitStmt(const Stmt& st, bool inConditional) -> FlowExit
        {
            switch (st.m_Kind)
            {
            case Stmt::Kind::Block:
            {
                m_Scopes.emplace_back();
                FlowExit blockExit = FlowExit::Normal;
                for (const auto& inner : st.m_Statements)
                {
                    if (inner)
                    {
                        const FlowExit k_Step = VisitStmt(*inner, inConditional);
                        if (k_Step != FlowExit::Normal)
                        {
                            blockExit = k_Step;
                            break;
                        }
                    }
                }
                const auto k_Done = std::move(m_Scopes.back());
                m_Scopes.pop_back();
                if (blockExit != FlowExit::Return)
                {
                    DropScopeAt(k_Done, st.m_Span, "scope exit");
                }
                return blockExit;
            }
            case Stmt::Kind::Binding:
            {
                if (st.m_Expr)
                {
                    VisitExpr(*st.m_Expr, inConditional);
                }
                if (!st.m_Name.Empty() && !st.m_Name.StartsWith('$') && !m_Scopes.empty())
                {
                    m_Scopes.back().push_back(ScopeLocal{st.m_Name.Str(), st.m_Symbol, st.m_Span.m_Start,
                                                         st.m_Type.NeedsCleanup(), false, false});
                }
                return FlowExit::Normal;
            }
            case Stmt::Kind::Assign:
            {
                if (st.m_Expr)
                {
                    VisitExpr(*st.m_Expr, inConditional);
                }
                if (st.m_Place)
                {
                    VisitExpr(*st.m_Place, inConditional);
                    if (st.m_Place->m_Type.NeedsCleanup())
                    {
                        const std::string k_Sym = ExtractSliceText(m_Source, st.m_Place->m_Span);
                        EmitDrop(st.m_Span, k_Sym.empty() ? st.m_Place->m_Text : k_Sym, "overwrite");
                    }
                }
                return FlowExit::Normal;
            }
            case Stmt::Kind::Expression:
                if (st.m_Expr)
                {
                    VisitExpr(*st.m_Expr, inConditional);
                }
                return FlowExit::Normal;
            case Stmt::Kind::Discard:
                if (st.m_Expr)
                {
                    VisitExpr(*st.m_Expr, inConditional);
                    if (st.m_Expr->m_Type.NeedsCleanup())
                    {
                        const std::string k_Sym = ExtractSliceText(m_Source, st.m_Expr->m_Span);
                        if (!k_Sym.starts_with('$'))
                        {
                            EmitDrop(st.m_Span, k_Sym.empty() ? st.m_Expr->m_Text : k_Sym, "discard");
                        }
                    }
                }
                return FlowExit::Normal;
            case Stmt::Kind::Return:
            {
                std::string returnedLocal;
                int returnedSym = -1;
                if (st.m_Expr)
                {
                    if (st.m_Expr->m_Kind == Expr::Kind::Move && !st.m_Expr->m_Args.empty() && st.m_Expr->m_Args[0] &&
                        st.m_Expr->m_Args[0]->m_Kind == Expr::Kind::Name)
                    {
                        returnedLocal = st.m_Expr->m_Args[0]->m_Text;
                        returnedSym = st.m_Expr->m_Args[0]->m_Symbol;
                    }
                    else if (st.m_Expr->m_Kind == Expr::Kind::Name)
                    {
                        returnedLocal = st.m_Expr->m_Text;
                        returnedSym = st.m_Expr->m_Symbol;
                    }
                    VisitExpr(*st.m_Expr, inConditional);
                }
                for (auto sit = m_Scopes.rbegin(); sit != m_Scopes.rend(); ++sit)
                {
                    for (auto lit = sit->rbegin(); lit != sit->rend(); ++lit)
                    {
                        if (!lit->m_NeedsCleanup || lit->m_MovedUnconditionally)
                        {
                            continue;
                        }
                        if ((returnedSym >= 0 && lit->m_Symbol == returnedSym) ||
                            (returnedSym < 0 && !returnedLocal.empty() && lit->m_Name == returnedLocal))
                        {
                            continue;
                        }
                        EmitDrop(st.m_Span, lit->m_Name,
                                 lit->m_MovedConditionally ? "return (if not moved)" : "return");
                    }
                }
                return FlowExit::Return;
            }
            case Stmt::Kind::If:
            case Stmt::Kind::IfLet:
            {
                if (st.m_Condition)
                {
                    VisitExpr(*st.m_Condition, inConditional);
                }
                if (st.m_Expr)
                {
                    VisitExpr(*st.m_Expr, inConditional);
                }
                const FlowExit k_ThenExit = st.m_Body ? VisitStmt(*st.m_Body, true) : FlowExit::Normal;
                const FlowExit k_ElseExit = st.m_Otherwise ? VisitStmt(*st.m_Otherwise, true) : FlowExit::Normal;
                if (st.m_Body && st.m_Otherwise && k_ThenExit == FlowExit::Return && k_ElseExit == FlowExit::Return)
                {
                    return FlowExit::Return;
                }
                return FlowExit::Normal;
            }
            case Stmt::Kind::While:
            case Stmt::Kind::For:
            case Stmt::Kind::ConstFor:
                if (st.m_Init)
                {
                    (void)VisitStmt(*st.m_Init, true);
                }
                if (st.m_Condition)
                {
                    VisitExpr(*st.m_Condition, true);
                }
                if (st.m_Expr)
                {
                    VisitExpr(*st.m_Expr, true);
                }
                if (st.m_Body)
                {
                    (void)VisitStmt(*st.m_Body, true);
                }
                if (st.m_Increment)
                {
                    (void)VisitStmt(*st.m_Increment, true);
                }
                return FlowExit::Normal;
            case Stmt::Kind::Defer:
                if (st.m_Body)
                {
                    (void)VisitStmt(*st.m_Body, inConditional);
                }
                if (st.m_Expr)
                {
                    VisitExpr(*st.m_Expr, inConditional);
                }
                return FlowExit::Normal;
            case Stmt::Kind::Match:
                if (st.m_Expr)
                {
                    VisitExpr(*st.m_Expr, inConditional);
                }
                if (st.m_Body)
                {
                    return VisitStmt(*st.m_Body, true);
                }
                return FlowExit::Normal;
            case Stmt::Kind::Break:
            case Stmt::Kind::Continue:
                return FlowExit::Jump;
            }
            return FlowExit::Normal;
        }
    };

    for (const auto& fn : unit.m_Module.m_Functions)
    {
        if (!fn.m_Body || fn.m_PartialBody || fn.m_Placeholder)
        {
            continue;
        }
        OwnershipWalker walker{program, source, byLinkName, unitByFn, movedOffsets, contractCache, events, {}, {}};
        walker.m_Scopes.emplace_back();
        for (const auto& param : fn.m_Parameters)
        {
            if (!param.m_Name.empty() && !param.m_Name.starts_with('$'))
            {
                walker.m_Scopes.back().push_back(ScopeLocal{param.m_Name, param.m_Symbol, param.m_Span.m_Start,
                                                            param.m_Type.NeedsCleanup(), false, false});
            }
        }
        if (walker.VisitStmt(*fn.m_Body, false) != FlowExit::Return)
        {
            walker.DropScopeAt(walker.m_Scopes.back(), fn.m_Span, "scope exit");
        }
    }

    std::sort(events.begin(), events.end(),
              [](const OwnershipEvent& a, const OwnershipEvent& b)
              {
                  return std::tie(a.m_Line, a.m_Col, a.m_Kind, a.m_Symbol, a.m_EndLine, a.m_EndCol, a.m_Detail) <
                         std::tie(b.m_Line, b.m_Col, b.m_Kind, b.m_Symbol, b.m_EndLine, b.m_EndCol, b.m_Detail);
              });
    return events;
}

auto OwnershipToJson(const std::string& file, const std::vector<OwnershipEvent>& events) -> std::string
{
    std::string out = "{\"schema_version\":\"1.0\",\"file\":";
    out += Support::JsonString(NormalizeSlash(file));
    out += ",\"events\":[";
    for (size_t i = 0; i < events.size(); ++i)
    {
        if (i > 0)
        {
            out.push_back(',');
        }
        const auto& ev = events[i];
        out += "{\"line\":" + std::to_string(ev.m_Line);
        out += ",\"col\":" + std::to_string(ev.m_Col);
        out += ",\"end_line\":" + std::to_string(ev.m_EndLine);
        out += ",\"end_col\":" + std::to_string(ev.m_EndCol);
        out += ",\"symbol\":" + Support::JsonString(ev.m_Symbol);
        out += ",\"kind\":" + Support::JsonString(ev.m_Kind);
        out += ",\"detail\":" + Support::JsonString(ev.m_Detail);
        if (ev.m_Reason)
        {
            out += ",\"reason\":" + Support::JsonString(*ev.m_Reason);
        }
        out += '}';
    }
    out += "]}\n";
    return out;
}

auto OwnershipToText(const std::string& file, const std::vector<OwnershipEvent>& events) -> std::string
{
    std::string out = "file: " + NormalizeSlash(file) + "\n";
    for (const auto& ev : events)
    {
        out += "  " + std::to_string(ev.m_Line) + ":" + std::to_string(ev.m_Col) + ".." + std::to_string(ev.m_EndLine) +
               ":" + std::to_string(ev.m_EndCol) + " [" + ev.m_Kind + "] " + ev.m_Symbol + " — " + ev.m_Detail + "\n";
    }
    return out;
}

auto RunOwnershipMode(const InspectArgs& args) -> int
{
    if (!args.m_OwnershipFile.has_value() || args.m_OwnershipFile->empty())
    {
        return EmitCliError(args.m_Format, "INSPECT0001", "missing file for --ownership", 2);
    }
    const Fs::path k_File(*args.m_OwnershipFile);
    if (!IsExistingFile(k_File.string()))
    {
        return EmitCliError(args.m_Format, "INSPECT0002", "source file not found: " + k_File.string(), 1);
    }

    const auto k_Snap = FindProjectSnapshotForArgs(args, k_File);
    LoadedProgram loaded = LoadAndCheckFile(k_File, args, k_Snap ? &(*k_Snap) : nullptr, true, false);
    if (!loaded.m_Program || !loaded.m_EntrySource)
    {
        return EmitCliError(args.m_Format, "INSPECT0003",
                            loaded.m_Error.empty() ? "failed to analyze source file" : loaded.m_Error, 1);
    }
    const Unit* unit = FindUnitByPath(*loaded.m_Program, loaded.m_EntrySource->m_Path);
    if (!unit)
    {
        return EmitCliError(args.m_Format, "INSPECT0003", "entry unit missing after analysis", 1);
    }
    const auto k_Events = CollectOwnershipEvents(*loaded.m_Program, *unit, loaded.m_Facts);
    if (args.m_Format == Query::OutputFormat::Json)
    {
        std::cout << OwnershipToJson(loaded.m_EntrySource->m_Path, k_Events);
    }
    else
    {
        std::cout << OwnershipToText(loaded.m_EntrySource->m_Path, k_Events);
    }
    return 0;
}

} // namespace

auto RunInspectCommand(int argc, char* const* argv) -> int
{
    InspectArgs args;
    std::string errorMessage;
    if (!ParseArgs(argc, argv, args, errorMessage))
    {
        return EmitCliError(args.m_Format, "INSPECT0001", errorMessage, 2);
    }
    if (args.m_Help)
    {
        PrintUsage();
        return 0;
    }

    switch (args.m_Mode)
    {
    case InspectMode::Symbol:
        return RunSymbolMode(args);
    case InspectMode::Layout:
        return RunLayoutMode(args);
    case InspectMode::Ownership:
        return RunOwnershipMode(args);
    }
    return 1;
}

} // namespace Agni::Cli
