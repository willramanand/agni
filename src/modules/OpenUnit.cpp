#include <algorithm>
#include <array>
#include <cstddef>
#include <filesystem>
#include <iterator>
#include <map>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include "analysis/ModuleAdmission.hpp"
#include "base/FileMetadata.hpp"
#include "diagnostics/Recovery.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/Unit.hpp"
#include "modules/LoadObserver.hpp"
#include "modules/InputLog.hpp"
#include "modules/Loader.hpp"
#include "modules/PathScope.hpp"
#include "modules/SnapshotProvider.hpp"
#include "platform/Files.hpp"
#include "source/BodySkips.hpp"
#include "source/FilesystemProbe.hpp"
#include "source/InputProbe.hpp"
#include "source/ModuleLookup.hpp"
#include "source/PackagePlan.hpp"
#include "source/SourceFile.hpp"
#include "source/SourceLimits.hpp"
#include "source/SourceOrigin.hpp"
#include "source/Span.hpp"
#include "support/StageTimer.hpp"
#include "syntax/Lexer.hpp"
#include "syntax/LexerInternal.hpp"
#include "syntax/Parser.hpp"
#include "syntax/Selection.hpp"
#include "syntax/Token.hpp"
#include "Target.hpp"
#include "Utf8.h"

namespace Agni::ModulesInternal
{

namespace
{
auto TryLexSkipping(Source& s, const std::vector<Span>& skips, std::optional<std::vector<Token>>& out) -> bool
{
    size_t i = s.m_Text.starts_with("\xef\xbb\xbf") ? 3 : 0;
    std::vector<Token> tokens;
    for (const auto& skip : skips)
    {
        if (skip.m_Start < i || skip.m_End <= skip.m_Start || skip.m_End > s.m_Text.size() ||
            s.m_Text[skip.m_Start] != '{' || s.m_Text[skip.m_End - 1] != '}')
        {
            out.reset();
            return true;
        }
        std::vector<Token> part;
        if (!SyntaxInternal::TryLexRange(s, i, skip.m_Start, nullptr, part))
        {
            out.reset();
            return false;
        }
        if (part.back().m_Span.m_Start != skip.m_Start)
        {
            out.reset();
            return true;
        }
        part.pop_back();
        if (tokens.empty())
        {
            tokens = std::move(part);
        }
        else
        {
            tokens.insert(tokens.end(), std::make_move_iterator(part.begin()), std::make_move_iterator(part.end()));
        }
        tokens.push_back({std::string(k_LazyBodyText), skip, Token::Kind::Symbol});
        i = skip.m_End;
    }
    std::vector<Token> rest;
    if (!SyntaxInternal::TryLexRange(s, i, s.m_Text.size(), nullptr, rest))
    {
        out.reset();
        return false;
    }
    tokens.insert(tokens.end(), std::make_move_iterator(rest.begin()), std::make_move_iterator(rest.end()));
    out = std::move(tokens);
    return true;
}
} // namespace

auto TryValidateSource(Source& source) -> bool
{
    if (source.m_Text.size() > SourceSizeLimit())
    {
        FailAndStop(source, "E0002", "source exceeds " + SourceSizeLimitText(), {0, 0});
        return false;
    }
    size_t offset = 0;
    while (offset < source.m_Text.size())
    {
        if (static_cast<unsigned char>(source.m_Text[offset]) < 0x80U)
        {
            ++offset;
            continue;
        }
        const size_t k_Remaining = std::min<size_t>(4U, source.m_Text.size() - offset);
        std::array<unsigned char, 4> bytes{};
        for (size_t i = 0; i < k_Remaining; ++i)
        {
            bytes[i] = static_cast<unsigned char>(source.m_Text[offset + i]);
        }
        const AgniUtf8Scalar k_Scalar = agni_utf8_decode(bytes.data(), k_Remaining);
        if (k_Scalar.width == 0)
        {
            FailAndStop(source, "E0001", "source is not valid UTF-8", {offset, offset + 1});
            return false;
        }
        offset += k_Scalar.width;
    }
    source.IndexLines();
    return true;
}

auto TryRefuseStdOnly(const Unit& unit) -> bool
{
    if (!unit.m_ShippedStd && unit.m_Module.m_DeclaredStdRoot.m_End != 0)
    {
        FailAndStop(*unit.m_Source, "E0116",
                    "only the shipped standard library can declare modules under the "
                    "reserved root 'std'; rename the first module component",
                    unit.m_Module.m_DeclaredStdRoot);
        return false;
    }
    if (!unit.m_ShippedStd && !unit.m_Module.m_StdOnly.empty())
    {
        FailAndStop(*unit.m_Source, "E0111", "pub(std) is reserved for the shipped std; use pub",
                    unit.m_Module.m_StdOnly.begin()->second);
        return false;
    }
    return true;
}

auto ModuleLoader::LexAndParse(Source& source, Module& module, std::vector<Span>* usedSkips, bool declOnly,
                               bool shippedStd) const -> bool
{
    ParseOptions parseOptions;
    parseOptions.m_LanguageMode = shippedStd ? LanguageMode::Beta2026 : k_LanguageMode;
    if (usedSkips)
    {
        usedSkips->clear();
    }
    if (declOnly)
    {
        StageTimer lexScope(m_Observer.Timings(), "load_modules.lex");
        std::vector<Token> tokens;
        const bool k_Lexed = TryLex(source, tokens);
        lexScope.Stop();
        if (!k_Lexed)
        {
            return false;
        }
        StageTimer parseScope(m_Observer.Timings(), "load_modules.parse");
        const bool k_Parsed = TryParseDeclOnly(source, tokens, module, parseOptions);
        parseScope.Stop();
        if (!k_Parsed)
        {
            return false;
        }
        if (usedSkips)
        {
            for (const auto& f : module.m_Functions)
            {
                if (f.m_LazyBody.m_End != 0)
                {
                    usedSkips->push_back(f.m_LazyBody);
                }
            }
        }
        return true;
    }
    if (k_BodySkips)
    {
        const auto k_Spans = k_BodySkips->SkippedBodies(source);
        if (!k_Spans.empty())
        {
            const size_t k_Diagnostics = source.m_Diagnostics.size();
            const size_t k_Warnings = source.m_Warnings.size();
            bool taken = false;
            StageTimer lexScope(m_Observer.Timings(), "load_modules.lex");
            std::optional<std::vector<Token>> tokens;
            const bool k_Lexed = TryLexSkipping(source, k_Spans, tokens);
            lexScope.Stop();
            if (k_Lexed && tokens)
            {
                StageTimer parseScope(m_Observer.Timings(), "load_modules.parse");
                const bool k_Parsed = TryParse(source, *tokens, module, parseOptions);
                parseScope.Stop();
                if (k_Parsed)
                {
                    const auto k_Lazy = std::ranges::count_if(module.m_Functions,
                                                              [](const Function& f)
                                                              {
                                                                  return f.m_LazyBody.m_End != 0;
                                                              });
                    taken = source.m_Diagnostics.size() == k_Diagnostics && source.m_Warnings.size() == k_Warnings &&
                            static_cast<size_t>(k_Lazy) == k_Spans.size();
                }
            }
            if (taken)
            {
                if (usedSkips)
                {
                    *usedSkips = k_Spans;
                }
                return true;
            }
            source.m_Diagnostics.resize(k_Diagnostics);
            source.m_Warnings.resize(k_Warnings);
            module = Module{};
        }
    }
    StageTimer lexScope(m_Observer.Timings(), "load_modules.lex");
    std::vector<Token> tokens;
    const bool k_Lexed = TryLex(source, tokens);
    lexScope.Stop();
    if (!k_Lexed)
    {
        return false;
    }
    StageTimer parseScope(m_Observer.Timings(), "load_modules.parse");
    const bool k_Parsed = TryParse(source, tokens, module, parseOptions);
    parseScope.Stop();
    return k_Parsed;
}

auto ModuleLoader::OpenUnit(Fs::path& path, const Fs::path& allowedRoot, bool shippedStd, const std::string& packageId,
                            size_t& dependency, std::error_code& error) -> ModuleLoader::Opened
{
    const auto* open = Overlay(path);
    bool regular = open != nullptr;
    if (!regular)
    {
        regular = ProbePath(path, error);
        if (error)
        {
            return Opened::Unusable;
        }
        regular = regular && RegularOf(path, error);
    }
    if (!error)
    {
        RecordProbe(m_Program.m_InputsLog, InputProbe::Kind::Regular, path, regular);
    }
    if (!regular)
    {
        return error ? Opened::Unusable : Opened::Missing;
    }
    const auto k_RequestedPath = path;
    // An open document need not exist on disk yet: it resolves lexically.
    path = open && !Fs::exists(path, error) ? Fs::weakly_canonical(path, error) : CanonicalOf(path, error);
    if (error)
    {
        return Opened::Unusable;
    }
    RecordProbe(m_Program.m_InputsLog, InputProbe::Kind::Canonical, k_RequestedPath, ProbePathBytes(path));
    if (!WithinRoot(path, allowedRoot))
    {
        return Opened::Outside;
    }
    // Overlay text gets the same size bound as a disk read.
    if (const auto* resolved = Overlay(path))
    {
        open = resolved;
    }
    // P2 b3: a file the prefetch parsed is taken as is (the same read, validate,
    // lex and parse ran on a worker); anything else is read and parsed here.
    auto hit = open ? std::nullopt : TakePrefetched(path);
    const bool k_SnapshotAllowed = m_Snapshots.k_Enabled && m_Snapshots.CanRead(shippedStd, packageId);
    // Never hydrate a non-`shipped_std` import from `std.agnimod` or unconfigured
    // package.
    if (hit && hit->m_FromSnapshot && !k_SnapshotAllowed)
    {
        hit.reset();
    }
    // Phase 8A / L4.9: also check `std.agnimod` or `<pkg>.agnipkgmod` directly here
    // (covers `-j 1`).
    if (!hit && !open && k_SnapshotAllowed)
    {
        std::unique_ptr<Source> snapSrc;
        Module snapMod;
        std::vector<Span> snapInactive;
        ModuleLinks snapFixups;
        FileStatMeta snapStat{};
        bool snapStale = false;
        if (m_Snapshots.Read(shippedStd, packageId, path,
                             {snapSrc, snapMod, snapInactive, snapFixups, snapStat, snapStale}))
        {
            hit.emplace(Parsed{std::move(snapSrc), std::move(snapMod), snapStat, false, true, std::move(snapInactive),
                               std::move(snapFixups), true, packageId});
        }
        else if (snapStale)
        {
            m_Snapshots.MarkStale();
        }
    }
    ModuleAstLookup cached;
    bool sourceCached = false;
    StageTimer readScope(m_Observer.Timings(), "load_modules.read");
    const auto k_Before = !open && k_Sources ? DiskStamp(path) : std::nullopt;
    BoundedRead read{BoundedRead::Status::Ok, {}};
    if (!hit)
    {
        if (open)
        {
            read = open->size() > SourceSizeLimit() ? BoundedRead{BoundedRead::Status::TooLarge, {}}
                                                    : BoundedRead{BoundedRead::Status::Ok, *open};
        }
        else
        {
            sourceCached = m_Reuse.m_Lookup(path, SourceSizeLimit(), cached);
            if (sourceCached || !cached.m_SourceText.empty())
            {
                read = BoundedRead{BoundedRead::Status::Ok, std::move(cached.m_SourceText)};
            }
            else
            {
                read = ReadBounded(path, SourceSizeLimit());
            }
        }
    }
    const auto k_After = k_Before ? DiskStamp(path) : std::nullopt;
    readScope.Stop();
    if (read.m_Status == BoundedRead::Status::TooLarge)
    {
        return Opened::TooLarge;
    }
    if (read.m_Status == BoundedRead::Status::NotRegular)
    {
        return Opened::NotRegular;
    }
    if (read.m_Status != BoundedRead::Status::Ok)
    {
        return Opened::Unreadable;
    }
    auto loaded = std::make_unique<Unit>();
    loaded->m_ShippedStd = shippedStd;
    loaded->m_Storage =
        hit ? std::move(hit->m_Source) : std::make_unique<Source>(Source{path.string(), std::move(read.m_Text), {}});
    if (!hit && sourceCached)
    {
        loaded->m_Storage->m_LineStarts = std::move(cached.m_LineStarts);
        loaded->m_Storage->m_IndexedSize = loaded->m_Storage->m_Text.size();
    }
    loaded->m_Source = loaded->m_Storage.get();
    loaded->m_Origin.m_ReadStat = hit ? hit->m_ReadStat : cached.m_Stat;
    if (k_Before && k_After && k_Before->m_Size == k_After->m_Size && k_Before->m_Time == k_After->m_Time &&
        k_After->m_Size == loaded->m_Source->m_Text.size())
    {
        loaded->m_Origin.m_DiskStamp = k_After;
    }
    dependency = m_Program.m_Units.size();
    m_Program.m_Units.push_back(std::move(loaded));
    auto& target = *m_Program.m_Units[dependency];
    m_Observer.Advance(target.m_Source->m_Path);
    if (hit)
    {
        target.m_Module = std::move(hit->m_Module);
        if (hit->m_FromSnapshot && k_SnapshotAllowed)
        {
            target.m_InactiveSpans = std::move(hit->m_InactiveSpans);
            target.m_SnapshotHydrated = true;
            m_Snapshots.Attach(dependency, std::move(hit->m_Fixups));
            return Opened::Ok;
        }
        if (hit->m_TargetSelected && hit->m_SelectedPackage == packageId)
        {
            target.m_InactiveSpans = std::move(hit->m_InactiveSpans);
            AdoptFailures(*target.m_Source);
            if (hit->m_Stopped || !target.m_Source->m_Diagnostics.empty())
            {
                return Opened::Stopped;
            }
            if (!TryRefuseStdOnly(target))
            {
                return Opened::Stopped;
            }
            return Opened::Ok;
        }
        AdoptFailures(*target.m_Source); // numbered on the worker; renumber in walk order
        if (hit->m_Stopped)
        {
            return Opened::Stopped;
        }
    }
    else
    {
        const LanguageMode k_ExpectedMode = shippedStd ? LanguageMode::Beta2026 : k_LanguageMode;
        bool astReused = !open && m_Reuse.m_Decode(k_BodySkips, path, cached, *target.m_Source, target.m_Module);
        if (astReused && target.m_Module.m_LanguageMode != k_ExpectedMode)
        {
            target.m_Module = Module{};
            astReused = false;
        }
        if (!astReused)
        {
            if (!sourceCached && !TryValidateSource(*target.m_Source))
            {
                return Opened::Stopped;
            }
            const bool k_DeclOnly = k_DeclOnlyStd && shippedStd;
            std::vector<Span> usedSkips;
            if (!LexAndParse(*target.m_Source, target.m_Module, &usedSkips, k_DeclOnly, shippedStd))
            {
                return Opened::Stopped;
            }
            if (!k_DeclOnly && !open && cached.m_Stat)
            {
                m_Reuse.m_Store(path, *cached.m_Stat, *target.m_Source, usedSkips, target.m_Module);
            }
        }
    }
    if (!target.m_Source->m_Diagnostics.empty())
    {
        return Opened::Stopped;
    }
    if (!TryRefuseStdOnly(target))
    {
        return Opened::Stopped;
    }
    std::optional<BuildConfig> packageBuild;
    if (!TrySelectTarget(*target.m_Source, target.m_Module, m_Program.m_Build.ForPackage(packageId, packageBuild),
                         target.m_InactiveSpans))
    {
        return Opened::Stopped;
    }
    return Opened::Ok;
}

auto ModuleLoader::LoadUnit(Unit& unit, const Import& import, const Request& requested, size_t& dependency) -> bool
{
    if (m_Names.contains(requested.m_Key))
    {
        dependency = m_Names.at(requested.m_Key);
        return true;
    }
    auto path = requested.m_Path;
    if (requested.m_PackageEntry && path.empty())
    {
        FailAndStop(*unit.m_Source, "E0901",
                    "this dependency has no Agni entry module; prepare "
                    "supported bindings explicitly",
                    import.m_Span);
        return false;
    }
    std::error_code error;
    dependency = 0;
    const auto k_Opened =
        OpenUnit(path, requested.m_AllowedRoot, requested.m_ShippedStd, requested.m_PackageId, dependency, error);
    switch (k_Opened)
    {
    case Opened::Ok:
        break;
    case Opened::Stopped:
        return false;
    case Opened::Missing:
        FailAndStop(*unit.m_Source, "E0110",
                    "cannot find module or symbol import '" + ImportSpelling(import.m_Path) + "' under " +
                        requested.m_ModuleRoot.string(),
                    import.m_Span);
        return false;
    case Opened::Unusable:
        RecordUnusable(unit, import, error);
        return false;
    case Opened::Outside:
        FailAndStop(*unit.m_Source, "E0114", "module resolves outside the declared module root", import.m_Span);
        return false;
    case Opened::TooLarge:
        FailAndStop(*unit.m_Source, "E0002",
                    "imported module '" + ImportSpelling(import.m_Path) + "' exceeds " + SourceSizeLimitText(),
                    import.m_Span);
        return false;
    case Opened::NotRegular:
        FailAndStop(*unit.m_Source, "E0110",
                    "module import '" + ImportSpelling(import.m_Path) + "' does not resolve to a regular file",
                    import.m_Span);
        return false;
    case Opened::Unreadable:
        FailAndStop(*unit.m_Source, "E0002", "cannot read " + path.string(), import.m_Span);
        return false;
    }
    auto& target = *m_Program.m_Units[dependency];
    const bool k_HydratedPkgUnit = target.m_SnapshotHydrated && !target.m_ShippedStd && m_SourcePlan;
    if (!requested.m_PackageEntry)
    {
        const std::string k_ExpectedName =
            k_HydratedPkgUnit ? (requested.m_PackageId + '.' + requested.m_LogicalName) : requested.m_LogicalName;
        if (target.m_Module.m_Name != k_ExpectedName)
        {
            FailAndStop(*unit.m_Source, "E0112",
                        "import '" + ImportSpelling(import.m_Path) + "' resolved to a file declaring module '" +
                            ImportSpelling(target.m_Module.m_Name) + "'",
                        import.m_Span);
            return false;
        }
    }
    target.m_PackageId = requested.m_PackageId;
    if (m_SourcePlan && !target.m_ShippedStd && !k_HydratedPkgUnit)
    {
        // D782: shipped std keeps its own names (all under `std.`; a user package
        // `std` declaring the same path stops at E0112), so the std paths the
        // compiler names match in package builds too.
        target.m_Module.m_Name = requested.m_PackageId + '.' + target.m_Module.m_Name;
    }
    if (m_Names.contains(target.m_Module.m_Name) && m_Names.at(target.m_Module.m_Name) != dependency)
    {
        FailAndStop(*unit.m_Source, "E0112", "two source files declare the same package/module identity",
                    import.m_Span);
        return false;
    }
    m_Names[requested.m_Key] = dependency;
    m_Names[target.m_Module.m_Name] = dependency;
    if (m_SourcePlan)
    {
        const auto& package = m_SourcePlan->m_Packages.at(requested.m_PackageId);
        if (!package.m_Entry.empty() && EntryFile(package.m_Entry) && EquivalentFiles(path, package.m_Entry))
        {
            m_Names[requested.m_PackageId + "#entry"] = dependency;
        }
    }
    return true;
}

} // namespace Agni::ModulesInternal
