// The workspace index (history.md#editor-tooling-r3 R3c.3, D245-D249).
#include "lsp/Workspace.hpp"
#include "lsp/WorkspaceCache.hpp"

#include <algorithm>

#include <atomic>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <system_error>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "analysis/Resolution.hpp"
#include "analysis/ResolutionIndex.hpp"
#include "base/Cancellation.hpp"
#include "base/concurrency/WorkerLimits.hpp"
#include "Stack.hpp"
#include "diagnostics/Recovery.hpp"
#include "lsp/Documents.hpp"
#include "lsp/DocumentsInternal.hpp"
#include "lsp/internal/ProjectContext.hpp"
#include "lsp/Positions.hpp"
#include "lsp/storage/CheckedDependencies.hpp"
#include "model/Declarations.hpp"
#include "model/Module.hpp"
#include "modules/Load.hpp"
#include "platform/Files.hpp"
#include "sema/CheckProgram.hpp"
#include "sema/NameLookup.hpp"
#include "source/PackageSpelling.hpp"
#include "source/ShippedStd.hpp"
#include "source/SourceLimits.hpp"
#include "source/Span.hpp"
#include "syntax/PathSpans.hpp"
#include "syntax/Lexer.hpp"
#include "syntax/Parser.hpp"
#include "syntax/Selection.hpp"
#include "Target.hpp"

namespace Agni::Lsp
{
auto DeclarationIdentity(const std::string& targetKey, Span declaration) -> std::string
{
    return targetKey + '#' + std::to_string(declaration.m_Start) + '-' + std::to_string(declaration.m_End);
}
namespace
{
auto Under(const Fs::path& child, const Fs::path& parent) -> bool
{
    auto at = child.begin();
    for (const auto& part : parent)
    {
        if (at == child.end() || *at++ != part)
        {
            return false;
        }
    }
    return true;
}
} // namespace
auto ResolveModulePath(const std::string& text, const Fs::path& file) -> ModulePath
{
    ModulePath out{KeywordPath(text, {0, text.size()}, "module"), file.parent_path(), {}};
    // module a::b in <root>/a/b.agni: the root is two levels up, and the path
    // must agree.
    for (size_t i = out.m_Names.size(); i-- > 0;)
    {
        const auto& name = out.m_Names[i];
        const auto k_Expected = i + 1 == out.m_Names.size() ? file.stem() : out.m_Root.filename();
        if (i + 1 != out.m_Names.size())
        {
            out.m_Root = out.m_Root.parent_path();
        }
        if (text.compare(name.m_Start, name.m_End - name.m_Start, k_Expected.string()) != 0)
        {
            out.m_Mismatch = name;
            break;
        }
    }
    return out;
}
auto UnderFolders(const Fs::path& file, const std::vector<Fs::path>& folders) -> bool
{
    return std::any_of(folders.begin(), folders.end(),
                       [&](const Fs::path& folder)
                       {
                           return Under(file, folder);
                       });
}
namespace
{
auto Identifier(const std::string& text) -> bool
{
    if (text.empty() || (!std::isalpha(static_cast<unsigned char>(text[0])) && text[0] != '_'))
    {
        return false;
    }
    return std::all_of(text.begin(), text.end(),
                       [](char c)
                       {
                           return std::isalnum(static_cast<unsigned char>(c)) || c == '_';
                       });
}
// Run independent jobs with the same cancellation flag and frontend stack
// budget as a serial build. A partial pool start still drains the full queue.
template <class Task>
auto Parallel(const WorkspaceJob& job, size_t count, size_t limit, size_t& peak, const Task& task) -> bool
{
    std::atomic<size_t> next{0};
    std::atomic<bool> stopped{false};
    const auto k_Drain = [&]
    {
        while (!stopped.load(std::memory_order_relaxed) && !PollCancellationNonThrowing())
        {
            const size_t k_Index = next.fetch_add(1, std::memory_order_relaxed);
            if (k_Index >= count)
            {
                break;
            }
            task(k_Index);
            if (CurrentThreadBail() == ThreadBailKind::Cancelled)
            {
                stopped.store(true);
            }
        }
    };
    const auto k_Count = std::min(count, limit);
    size_t started = 0;
    if (k_Count > 1)
    {
        started = RunOnFrontendThreads(k_Count,
                                       [&](size_t)
                                       {
                                           ClearThreadBail();
                                           const CancellationScope k_Scope(job.m_Cancel.get());
                                           k_Drain();
                                           ClearThreadBail();
                                       });
    }
    if (!started)
    {
        k_Drain();
    }
    peak = std::max(peak, started);
    if (stopped.load() || PollCancellationNonThrowing())
    {
        RecordThreadCancelled();
        return false;
    }
    return true;
}

struct Directory
{
    std::vector<Fs::path> m_Children, m_Manifests, m_Sources;
    std::string m_Note;
};
void Scan(const Fs::path& folder, Directory& out)
{
    std::error_code error;
    Fs::directory_iterator at(folder, Fs::directory_options::skip_permission_denied, error);
    for (const Fs::directory_iterator k_End; !error && at != k_End; at.increment(error))
    {
        if (PollCancellationNonThrowing())
        {
            RecordThreadCancelled();
            return;
        }
        const auto& entry = *at;
        const auto k_Name = entry.path().filename().string();
        std::error_code kind;
        if (entry.is_symlink(kind) || kind)
        {
            continue;
        }
        if (entry.is_directory(kind))
        {
            if (!k_Name.empty() && k_Name[0] != '.')
            {
                out.m_Children.push_back(entry.path());
            }
        }
        else if (entry.is_regular_file(kind))
        {
            if (k_Name == "agni.toml")
            {
                out.m_Manifests.push_back(NormalizeProjectPath(folder));
            }
            else if (entry.path().extension() == ".agni" && k_Name != k_WorkspaceEntryName)
            {
                out.m_Sources.push_back(NormalizeProjectPath(entry.path()));
            }
        }
    }
    if (error)
    {
        out.m_Note = folder.string() + ": not scanned (" + error.message() + ")";
    }
}
using Root = WorkspaceRoot;
// `file`'s logical name under `root` (`a/b.agni` -> `a.b`); empty when a part
// is no identifier.
auto LogicalName(const Fs::path& file, const Fs::path& root) -> std::string
{
    auto relative = file.lexically_relative(root);
    relative.replace_extension();
    std::string name;
    for (const auto& part : relative)
    {
        const auto k_Text = part.string();
        if (!Identifier(k_Text))
        {
            return {};
        }
        name += (name.empty() ? "" : ".") + k_Text;
    }
    return name;
}
class Builder
{
public:
    Builder(const WorkspaceJob& job, WorkspaceCache& cache)
        : m_Job(job), m_Cache(cache), m_Index(std::make_shared<WorkspaceIndex>())
    {
        m_Index->m_Generation = job.m_Generation;
        m_Index->m_Versions = job.m_Versions;
    }
    auto Run() -> std::shared_ptr<WorkspaceIndex>
    {
        StallForTests(Fs::path(std::string(k_WorkspaceEntryName)));
        if (CurrentThreadBail() == ThreadBailKind::Cancelled)
        {
            return nullptr;
        }
        std::vector<Fs::path> manifests;
        std::vector<Fs::path> sources;
        // Walk a level at a time so a single folder also uses the pool.
        // Every worker owns one output slot. Sorting below fixes root order.
        const size_t k_Limit = FrontendWorkers(8);
        auto dirs = m_Job.m_Folders;
        while (!dirs.empty())
        {
            std::vector<Directory> parts(dirs.size());
            if (!Parallel(m_Job, dirs.size(), k_Limit, m_Index->m_DiscoveryWorkers,
                          [&](size_t i)
                          {
                              Scan(dirs[i], parts[i]);
                          }))
            {
                return nullptr;
            }
            dirs.clear();
            for (const auto& part : parts)
            {
                if (PollCancellationNonThrowing())
                {
                    RecordThreadCancelled();
                    return nullptr;
                }
                dirs.insert(dirs.end(), part.m_Children.begin(), part.m_Children.end());
                manifests.insert(manifests.end(), part.m_Manifests.begin(), part.m_Manifests.end());
                sources.insert(sources.end(), part.m_Sources.begin(), part.m_Sources.end());
                if (!part.m_Note.empty())
                {
                    m_Index->m_Notes.push_back(part.m_Note);
                }
            }
        }
        // CR-267: a workspace folder opened below its owning package manifest
        // (e.g. `pkg/src` or `pkg/src/sub`) still needs that manifest to resolve
        // package dependencies, without scanning unrelated sibling roots.
        for (const auto& folder : m_Job.m_Folders)
        {
            if (PollCancellationNonThrowing())
            {
                RecordThreadCancelled();
                return nullptr;
            }
            for (auto dir = folder; !dir.empty(); dir = dir.parent_path())
            {
                std::error_code error;
                if (Fs::is_regular_file(dir / "agni.toml", error))
                {
                    manifests.push_back(NormalizeProjectPath(dir));
                    break;
                }
                if (dir == dir.parent_path())
                {
                    break;
                }
            }
        }
        std::sort(manifests.begin(), manifests.end());
        manifests.erase(std::unique(manifests.begin(), manifests.end()), manifests.end());
        std::sort(sources.begin(), sources.end());
        sources.erase(std::unique(sources.begin(), sources.end()), sources.end());
        // CR-268: merge open unsaved buffers under the workspace folders so
        // rename/references see their uses before saving; deduplicate by
        // normalized path key so saving never produces duplicate edits.
        if (m_Job.m_Overlays && !m_Job.m_Overlays->m_Texts.empty())
        {
            std::unordered_set<std::string> sourceKeys;
            sourceKeys.reserve(sources.size());
            for (const auto& source : sources)
            {
                sourceKeys.insert(PathKey(source));
            }
            std::vector<std::string> folderKeys;
            folderKeys.reserve(m_Job.m_Folders.size());
            for (const auto& folder : m_Job.m_Folders)
            {
                folderKeys.push_back(PathKey(folder));
            }
            const auto k_UnderFolderKey = [&](const std::string& key)
            {
                return std::any_of(folderKeys.begin(), folderKeys.end(),
                                   [&](const std::string& folderKey)
                                   {
                                       return key.starts_with(folderKey) &&
                                              (key.size() == folderKey.size() || key[folderKey.size()] == '/' ||
                                               folderKey.ends_with('/'));
                                   });
            };
            for (const auto& overlay : m_Job.m_Overlays->m_Texts)
            {
                const auto& key = overlay.first;
                if (sourceKeys.contains(key) || !k_UnderFolderKey(key))
                {
                    continue;
                }
                Fs::path overlayPath;
                if (const auto k_Live = m_Job.m_Live.find(key);
                    k_Live != m_Job.m_Live.end() && k_Live->second && k_Live->second->m_Source)
                {
                    overlayPath = NormalizeProjectPath(Fs::path(k_Live->second->m_Source->m_Path));
                }
                else
                {
                    overlayPath = NormalizeProjectPath(Fs::path(std::u8string(key.begin(), key.end())));
                }
                if (overlayPath.extension() != ".agni" || overlayPath.filename() == k_WorkspaceEntryName)
                {
                    continue;
                }
                if (sourceKeys.insert(key).second)
                {
                    sources.push_back(std::move(overlayPath));
                }
            }
            std::sort(sources.begin(), sources.end());
            sources.erase(std::unique(sources.begin(), sources.end()), sources.end());
        }
        if (m_Job.m_Rename && m_Job.m_Rename->m_Cursor)
        {
            m_Index->m_Rename = m_Job.m_Rename;
            if (!TryCall(sources, k_Limit, *m_Job.m_Rename, *m_Job.m_Rename->m_Cursor))
            {
                if (PollCancellationNonThrowing())
                {
                    RecordThreadCancelled();
                    return nullptr;
                }
                ClearThreadBail();
                m_Index->m_CallIdentity.clear();
            }
            Finish();
            return m_Index;
        }
        const bool k_Catalog = m_Job.m_Catalog && sources.size() >= 32;
        std::vector<Root> roots;
        std::vector<std::vector<WorkspacePackage>> packages(manifests.size());
        std::vector<std::string> notes(manifests.size());
        if (!Parallel(m_Job, manifests.size(), k_Limit, m_Index->m_DiscoveryWorkers,
                      [&](size_t i)
                      {
                          packages[i] = WorkspacePackages(
                              manifests[i], k_Catalog ? std::string{} : std::string(k_WorkspaceEntryName), notes[i]);
                      }))
        {
            return nullptr;
        }
        for (size_t i = 0; i < manifests.size(); ++i)
        {
            if (PollCancellationNonThrowing())
            {
                RecordThreadCancelled();
                return nullptr;
            }
            auto& note = notes[i];
            for (auto& package : packages[i])
            {
                const bool k_Inside =
                    std::any_of(m_Job.m_Folders.begin(), m_Job.m_Folders.end(),
                                [&](const Fs::path& folder)
                                {
                                    return Under(package.m_SourceRoot, folder) || Under(folder, package.m_SourceRoot);
                                });
                const bool k_Seen = std::any_of(roots.begin(), roots.end(),
                                                [&](const Root& root)
                                                {
                                                    return root.m_Path == package.m_SourceRoot;
                                                });
                if (k_Inside && !k_Seen)
                {
                    roots.push_back(Root{package.m_SourceRoot,
                                         std::move(package.m_Plan),
                                         {},
                                         std::move(package.m_Entry),
                                         {},
                                         m_Job.m_LanguageModeOverride.value_or(package.m_LanguageMode)});
                }
            }
            if (!note.empty())
            {
                m_Index->m_Notes.push_back(std::move(note));
            }
        }
        std::vector<Placement> placements(sources.size());
        if (!Parallel(m_Job, sources.size(), k_Limit, m_Index->m_DiscoveryWorkers,
                      [&](size_t i)
                      {
                          Place(sources[i], roots, manifests, placements[i]);
                      }))
        {
            return nullptr;
        }
        std::unordered_map<Fs::path, size_t> standalone;
        for (size_t i = 0; i < sources.size(); ++i)
        {
            if (PollCancellationNonThrowing())
            {
                RecordThreadCancelled();
                return nullptr;
            }
            auto& item = placements[i];
            if (!item.m_Note.empty())
            {
                m_Index->m_Notes.push_back(sources[i].string() + item.m_Note);
                continue;
            }
            if (item.m_Module.empty())
            {
                continue;
            }
            if (!item.m_Owner)
            {
                auto [at, added] = standalone.try_emplace(item.m_Root, roots.size());
                if (added)
                {
                    roots.push_back(Root{std::move(item.m_Root), nullptr, {}, {}, {}});
                }
                item.m_Owner = at->second;
            }
            auto& owner = roots[*item.m_Owner];
            owner.m_Modules.push_back(std::move(item.m_Module));
            owner.m_Files.push_back(sources[i]);
        }
        // Small workspaces benefit from retaining the whole semantic index.
        // On larger trees keep the body checker off the symbol search path.
        if (k_Catalog)
        {
            return Catalog(roots, k_Limit) ? m_Index : nullptr;
        }
        std::vector<Root*> selected;
        for (auto& root : roots)
        {
            if (root.m_Modules.empty())
            {
                continue;
            }
            if (m_Job.m_Rename && !MayAffectRename(root, *m_Job.m_Rename))
            {
                m_Index->m_Rename = m_Job.m_Rename;
            }
            else
            {
                selected.push_back(&root);
            }
            if (CurrentThreadBail() == ThreadBailKind::Cancelled)
            {
                return nullptr;
            }
        }
        if (!IndexRoots(selected, std::min<size_t>(4, k_Limit)))
        {
            return nullptr;
        }
        Finish();
        return m_Index;
    }

private:
    const WorkspaceJob& m_Job;
    WorkspaceCache& m_Cache;
    std::shared_ptr<WorkspaceIndex> m_Index;
    std::unordered_map<std::string, std::string> m_Keys; // path -> path_key
    std::unordered_map<std::string, uint32_t> m_FileIds; // path key -> index->files
    std::set<uint32_t> m_SymbolsDone;                    // files whose declarations are in
    auto Key(const std::string& path) -> const std::string&
    {
        auto found = m_Keys.find(path);
        if (found == m_Keys.end())
        {
            found = m_Keys.emplace(path, PathKey(Fs::path(path))).first;
        }
        return found->second;
    }
    struct Candidate
    {
        std::unique_ptr<Source> m_Source;
        std::vector<Token> m_Tokens;
        std::vector<size_t> m_Names;
        std::string m_Identity;
        bool m_Declaration = false;
        bool m_Failed = false;
    };
    void ReadCandidate(const Fs::path& file, Candidate& out, std::atomic<size_t>& bytes, const std::string& name) const
    {
        std::string text;
        if (const auto* open = m_Job.m_Overlays->Text(file))
        {
            text = *open;
        }
        else
        {
            auto read = ReadBounded(file, SourceSizeLimit());
            if (read.m_Status != BoundedRead::Status::Ok)
            {
                out.m_Failed = true;
                return;
            }
            text = std::move(read.m_Text);
        }
        if (text.find(name) == std::string::npos)
        {
            return;
        }
        // Avoid retaining a whole workspace's tokens for common spellings.
        constexpr size_t k_MaxInput = size_t{8} << 20U;
        if (text.size() > k_MaxInput || bytes.fetch_add(text.size()) > k_MaxInput - text.size())
        {
            out.m_Failed = true;
            return;
        }
        out.m_Source = std::make_unique<Source>(Source{file.string(), std::move(text), {}});
        if (!out.m_Source->TryValidate() || !TryLex(*out.m_Source, out.m_Tokens) ||
            !out.m_Source->m_Diagnostics.empty())
        {
            out.m_Failed = true;
            return;
        }
        for (size_t i = 0; i < out.m_Tokens.size(); ++i)
        {
            const auto& token = out.m_Tokens[i];
            // Interpolation holes have a separate token stream. The full
            // checker handles names hidden inside these literals.
            if (token.m_Kind == Token::Kind::Text && token.m_Span.m_Start < out.m_Source->m_Text.size() &&
                out.m_Source->m_Text[token.m_Span.m_Start] == '$' &&
                out.m_Source->m_Text.substr(token.m_Span.m_Start, token.m_Span.m_End - token.m_Span.m_Start)
                        .find(name) != std::string::npos)
            {
                out.m_Failed = true;
                return;
            }
            if (token.m_Kind == Token::Kind::Word && token.m_Text == name)
            {
                out.m_Names.push_back(i);
            }
        }
    }

    // Resolve a real source program, with the editor's build settings and
    // overlays. Only module-qualified free functions are eligible here.
    auto LoadCandidate(Candidate& item, const ProjectContext& context, const std::string& qualifier,
                       const std::string& name) const -> std::optional<Program>
    {
        const auto k_Mode = m_Job.m_LanguageModeOverride.value_or(context.m_LanguageMode);
        Module module;
        auto& source = *item.m_Source;
        if (!TryParse(source, item.m_Tokens, module, {.m_LanguageMode = k_Mode}) || !source.m_Diagnostics.empty())
        {
            return {};
        }
        if (!qualifier.empty())
        {
            // A module-qualified call resolves through exactly one import.
            // Keep that edge and all its transitive dependencies. No unrelated
            // caller import can contribute to this module's public surface.
            std::erase_if(module.m_Imports,
                          [&](const Import& itemImport)
                          {
                              return itemImport.m_Alias != qualifier;
                          });
            if (module.m_Imports.size() != 1 || module.m_Imports.front().m_PublicSymbol)
            {
                return {};
            }
        }
        else
        {
            // For a definition or re-export only an import binding the
            // requested spelling can participate. Alias spellings will
            // fail the per-token declaration check and use full analysis.
            std::erase_if(module.m_Imports,
                          [&](const Import& candidate)
                          {
                              return candidate.m_Alias != name;
                          });
        }
        if (LogicalName(Fs::path(source.m_Path), context.m_Root) != module.m_Name)
        {
            return {};
        }
        BuildConfig build{m_Job.m_Target};
        build.m_TestBuild = m_Job.m_TestBuild;
        auto program = LoadProgramWithMode(source, std::move(module), context.m_Root, context.m_Plan.get(), build,
                                           *m_Job.m_Overlays, k_Mode, false);
        if (HasThreadBail() || program.m_Units.empty() ||
            !std::all_of(program.m_Units.begin(), program.m_Units.end(),
                         [](const auto& unit)
                         {
                             return unit->m_Source && unit->m_Source->m_Diagnostics.empty();
                         }))
        {
            return {};
        }
        return program;
    }
    // Every occurrence in this file must name one public free function.
    // Bare calls, overloads, private names and aliases require full checking.
    auto BindFunction(Candidate& item, const std::string& name) const -> bool
    {
        const auto& tokens = item.m_Tokens;
        const auto& source = *item.m_Source;
        const auto k_Context = ResolveProjectContext(source.m_Path);
        if (!k_Context.m_Plan || k_Context.m_Navigation || k_Context.m_OutsideRoots || !k_Context.m_Note.empty())
        {
            return false;
        }
        std::string qualifier;
        for (const auto k_At : item.m_Names)
        {
            if (k_At >= 2 && tokens[k_At - 1].m_Text == "::" && k_At + 1 < tokens.size() &&
                tokens[k_At + 1].m_Text == "(")
            {
                if ((k_At >= 3 && (tokens[k_At - 3].m_Text == "::" || tokens[k_At - 3].m_Text == ".")) ||
                    (!qualifier.empty() && qualifier != tokens[k_At - 2].m_Text))
                {
                    return false;
                }
                qualifier = tokens[k_At - 2].m_Text;
            }
        }
        if (!qualifier.empty())
        {
            for (size_t i = 0; i + 1 < tokens.size(); ++i)
            {
                if (tokens[i].m_Kind == Token::Kind::Word && tokens[i].m_Text == qualifier &&
                    tokens[i + 1].m_Text != "::" &&
                    !(i && (tokens[i - 1].m_Text == "import" || tokens[i - 1].m_Text == "as") &&
                      tokens[i + 1].m_Text == ";"))
                {
                    return false;
                }
            }
        }
        const PackageSpellingScope k_Spelling(BuildPackageSpellings(*k_Context.m_Plan));
        const auto k_Key = PathKey(Fs::path(source.m_Path));
        const auto k_Live = m_Job.m_Live.find(k_Key);
        std::optional<Program> owned;
        const Program* bound = nullptr;
        if (k_Live == m_Job.m_Live.end())
        {
            owned = LoadCandidate(item, k_Context, qualifier, name);
            if (!owned)
            {
                return false;
            }
            bound = &*owned;
        }
        else
        {
            const auto& live = *k_Live->second;
            if (!live.m_Program || !live.m_Inactive.empty() || live.m_PlanIdentity != k_Context.m_Plan->m_Identity)
            {
                return false;
            }
            bound = &*live.m_Program;
        }
        const auto& program = *bound;
        const auto& root = *program.m_Units.front();
        if (root.m_Source->m_Text != source.m_Text || !root.m_InactiveSpans.empty() ||
            PathKey(Fs::path(root.m_Source->m_Path)) != k_Key)
        {
            return false;
        }
        if (item.m_Names.empty())
        {
            // Even a comment mentioning the name in a broken caller must
            // observe the degraded-file refusal.
            return true;
        }
        const Unit* facade = &root;
        if (!qualifier.empty())
        {
            const auto k_Binding = root.m_Imports.find(qualifier);
            if (k_Binding == root.m_Imports.end())
            {
                return false;
            }
            facade = program.m_Units[k_Binding->second].get();
            if (ExactUnit(program, root, qualifier) != facade)
            {
                return false;
            }
        }
        const auto* defining = facade;
        if (const auto k_Export = facade->m_ImportedSymbols.find(name); k_Export != facade->m_ImportedSymbols.end())
        {
            const auto& symbol = k_Export->second;
            if (!symbol.m_Reexported || symbol.m_Kind != Unit::ImportedSymbol::Kind::Function || symbol.m_Name != name)
            {
                return false;
            }
            defining = program.m_Units[symbol.m_Unit].get();
        }
        const Function* target = nullptr;
        for (const auto& fn : defining->m_Module.m_Functions)
        {
            if (fn.m_Name == name)
            {
                if (target || !fn.m_PublicSymbol || fn.m_PackageOnly || fn.m_Test)
                {
                    return false;
                }
                target = &fn;
            }
        }
        if (!target || defining->m_ShippedStd)
        {
            return false;
        }
        const auto k_Decl = Describe(*defining, *target).m_Declaration;
        const auto k_Target = PathKey(Fs::path(defining->m_Source->m_Path));
        item.m_Identity = DeclarationIdentity(k_Target, k_Decl);
        if (!qualifier.empty())
        {
            const auto k_Calls = DirectCallOffsets(root.m_Module, qualifier + "." + name);
            return std::all_of(
                item.m_Names.begin(), item.m_Names.end(),
                [&](size_t at)
                {
                    return at >= 2 && tokens[at - 2].m_Text == qualifier && tokens[at - 1].m_Text == "::" &&
                           at + 1 < tokens.size() && tokens[at + 1].m_Text == "(" &&
                           std::binary_search(k_Calls.begin(), k_Calls.end(), tokens[at - 2].m_Span.m_Start);
                });
        }
        ResolutionIndex links;
        IndexDeclarations(program, 0, links);
        for (const auto k_At : item.m_Names)
        {
            const auto k_Span = tokens[k_At].m_Span;
            if (!std::any_of(links.m_References.begin(), links.m_References.end(),
                             [&](const auto& ref)
                             {
                                 return ref.m_Kind == SymbolReference::Kind::Function &&
                                        ref.m_Target == defining->m_Source->m_Path &&
                                        ref.m_Declaration.m_Start == k_Decl.m_Start &&
                                        ref.m_Declaration.m_End == k_Decl.m_End &&
                                        ref.m_Span.m_Start == k_Span.m_Start && ref.m_Span.m_End == k_Span.m_End;
                             }))
            {
                return false;
            }
            if (k_Key == k_Target && k_Span.m_Start == k_Decl.m_Start && k_Span.m_End == k_Decl.m_End)
            {
                item.m_Declaration = true;
            }
        }
        return item.m_Names.size() == 1;
    }
    auto TryCall(const std::vector<Fs::path>& sources, size_t limit, const RenameScope& scope, size_t offset) -> bool
    {
        if (!m_Index->m_Notes.empty())
        {
            return false;
        }
        std::atomic<size_t> bytes{0};
        std::vector<Candidate> candidates(sources.size());
        if (!Parallel(m_Job, sources.size(), limit, m_Index->m_DiscoveryWorkers,
                      [&](size_t i)
                      {
                          ReadCandidate(sources[i], candidates[i], bytes, scope.m_Name);
                      }))
        {
            return false;
        }
        std::vector<Candidate*> files;
        const Candidate* cursor = nullptr;
        for (auto& item : candidates)
        {
            if (item.m_Failed)
            {
                return false;
            }
            if (!item.m_Source)
            {
                continue;
            }
            if (Key(item.m_Source->m_Path) == scope.m_TargetKey &&
                std::any_of(item.m_Names.begin(), item.m_Names.end(),
                            [&](size_t at)
                            {
                                return item.m_Tokens[at].m_Span.m_Start == offset;
                            }))
            {
                cursor = &item;
            }
            files.push_back(&item);
        }
        // A high fan-out name is cheaper to resolve once per package using
        // the ordinary semantic index.
        if (!cursor || files.size() > 16)
        {
            return false;
        }
        std::atomic<bool> covered{true};
        if (!Parallel(m_Job, files.size(), std::min<size_t>(limit, 4), m_Index->m_RootWorkers,
                      [&](size_t i)
                      {
                          if (covered.load() && !BindFunction(*files[i], scope.m_Name))
                          {
                              covered.store(false);
                          }
                      }) ||
            !covered.load())
        {
            return false;
        }
        bool declared = false;
        for (const auto* item : files)
        {
            if (item->m_Identity != cursor->m_Identity)
            {
                continue;
            }
            declared = declared || item->m_Declaration;
            const auto k_Id = FileId(*item->m_Source);
            for (const auto k_At : item->m_Names)
            {
                m_Index->m_References[item->m_Identity].push_back(
                    {k_Id, item->m_Tokens[k_At].m_Span, item->m_Declaration});
            }
        }
        if (!declared)
        {
            return false;
        }
        m_Index->m_CallIdentity = cursor->m_Identity;
        return true;
    }
    auto Catalog(const std::vector<Root>& roots, size_t limit) -> bool
    {
        struct File
        {
            const Root* m_Root;
            size_t m_Number;
        };
        std::vector<File> files;
        for (const auto& root : roots)
        {
            if (!root.m_Files.empty())
            {
                ++m_Index->m_Programs;
            }
            for (size_t i = 0; i < root.m_Files.size(); ++i)
            {
                files.push_back({&root, i});
            }
        }
        std::vector<std::shared_ptr<WorkspaceIndex>> parts(files.size());
        if (!Parallel(m_Job, files.size(), limit, m_Index->m_RootWorkers,
                      [&](size_t i)
                      {
                          Builder part(m_Job, m_Cache);
                          part.ReadDeclarations(*files[i].m_Root, files[i].m_Number);
                          parts[i] = std::move(part.m_Index);
                      }))
        {
            return false;
        }
        m_Index->m_Catalog = true;
        for (const auto& part : parts)
        {
            if (PollCancellationNonThrowing())
            {
                RecordThreadCancelled();
                return false;
            }
            Merge(*part);
        }
        return true;
    }
    void ReadDeclarations(const Root& root, size_t i)
    {
        const auto& file = root.m_Files[i];
        Source source;
        source.m_Path = file.string();
        if (const auto* open = m_Job.m_Overlays->Text(file))
        {
            source.m_Text = *open;
        }
        else
        {
            auto read = ReadBounded(file, SourceSizeLimit());
            if (read.m_Status != BoundedRead::Status::Ok)
            {
                return;
            }
            source.m_Text = std::move(read.m_Text);
        }
        Unit unit;
        unit.m_Source = &source;
        const auto k_Mode = m_Job.m_LanguageModeOverride.value_or(root.m_LanguageMode);
        BuildConfig build{m_Job.m_Target};
        build.m_TestBuild = m_Job.m_TestBuild;
        // Retain spans instead of constructing eligible function bodies.
        // Workspace declarations must also respect the reserved std surface.
        std::vector<Token> tokens;
        if (!source.TryValidate() || !TryLex(source, tokens) ||
            !TryParseDeclOnly(source, tokens, unit.m_Module, {.m_LanguageMode = k_Mode}) ||
            !source.m_Diagnostics.empty() || unit.m_Module.m_Name != root.m_Modules[i] ||
            unit.m_Module.m_DeclaredStdRoot.m_End != 0 || !unit.m_Module.m_StdOnly.empty() ||
            !TrySelectTarget(source, unit.m_Module, build, unit.m_InactiveSpans))
        {
            if (CurrentThreadBail() != ThreadBailKind::Cancelled)
            {
                ClearThreadBail();
            }
            return;
        }
        // Symbol search needs the declaring module's own spelling only.
        // Leave the name unprefixed as it was written in the source.
        Declarations(unit, nullptr, root.m_Entry);
    }
    // A plan can contain sibling packages. Only the transitive dependencies
    // of its entry package (and the implicit stdlib) can supply declarations.
    // Keep standalone and uncertain roots on the ordinary indexing path.
    auto MayAffectRename(const Root& root, const RenameScope& rename) -> bool
    {
        const auto k_ContainsTarget = [&](const Fs::path& dir)
        {
            const auto& key = Key(dir.string());
            return key.empty() || rename.m_TargetKey.starts_with(key.ends_with('/') ? key : key + '/');
        };
        if (!root.m_Plan || (!ShippedStdRoot().empty() && k_ContainsTarget(ShippedStdRoot())))
        {
            return true;
        }
        const auto& plan = *root.m_Plan;
        std::vector<std::string> pending{plan.m_EntryPackage};
        std::set<std::string> visited;
        while (!pending.empty())
        {
            if (PollCancellationNonThrowing())
            {
                RecordThreadCancelled();
                return false;
            }
            const auto k_Id = std::move(pending.back());
            pending.pop_back();
            if (!visited.insert(k_Id).second)
            {
                continue;
            }
            const auto k_At = plan.m_Packages.find(k_Id);
            if (k_At == plan.m_Packages.end())
            {
                return true;
            }
            const auto& package = k_At->second;
            if (package.m_SourceRoot.empty() || k_ContainsTarget(package.m_SourceRoot) ||
                (!package.m_Entry.empty() && Key(package.m_Entry.string()) == rename.m_TargetKey))
            {
                return true;
            }
            for (const auto& dependency : package.m_Dependencies)
            {
                pending.push_back(dependency.second);
            }
        }
        // D-C111 also protects files in disjoint projects. Only skip a root
        // if none of its files could trigger the degraded-file refusal.
        for (const auto& file : root.m_Files)
        {
            if (PollCancellationNonThrowing())
            {
                RecordThreadCancelled();
                return false;
            }
            if (const auto* open = m_Job.m_Overlays->Text(file))
            {
                if (open->find(rename.m_Name) != std::string::npos)
                {
                    return true;
                }
            }
            else if (const auto k_Read = ReadBounded(file, SourceSizeLimit());
                     k_Read.m_Status != BoundedRead::Status::Ok ||
                     k_Read.m_Text.find(rename.m_Name) != std::string::npos)
            {
                return true;
            }
        }
        return false;
    }
    // The file under the deepest package source root holding it, else a
    // standalone root derived from its `module` declaration (D249); files under a
    // manifest directory but outside its packages' source roots are not indexed
    // (as project_context does not).
    struct Placement
    {
        std::optional<size_t> m_Owner;
        Fs::path m_Root;
        std::string m_Module, m_Note;
    };
    void Place(const Fs::path& file, const std::vector<Root>& roots, const std::vector<Fs::path>& manifests,
               Placement& out) const
    {
        if (PollCancellationNonThrowing())
        {
            RecordThreadCancelled();
            return;
        }
        for (size_t i = 0; i < roots.size(); ++i)
        {
            if (Under(file, roots[i].m_Path) &&
                (!out.m_Owner || roots[i].m_Path.native().size() > roots[*out.m_Owner].m_Path.native().size()))
            {
                out.m_Owner = i;
            }
        }
        if (out.m_Owner)
        {
            out.m_Module = LogicalName(file, roots[*out.m_Owner].m_Path);
            if (out.m_Module.empty())
            {
                out.m_Note = ": not a module path";
            }
            return;
        }
        if (std::any_of(manifests.begin(), manifests.end(),
                        [&](const Fs::path& manifest)
                        {
                            return Under(file, manifest);
                        }))
        {
            return;
        }
        if (PollCancellationNonThrowing())
        {
            RecordThreadCancelled();
            return;
        }
        const auto* open = m_Job.m_Overlays->Text(file);
        std::string text;
        if (open)
        {
            text = *open;
        }
        else
        {
            auto read = ReadBounded(file, SourceSizeLimit());
            if (read.m_Status != BoundedRead::Status::Ok)
            {
                out.m_Note = ": not read";
                return;
            }
            text = std::move(read.m_Text);
        }
        auto [names, root, mismatch] = ResolveModulePath(text, file);
        if (names.empty())
        {
            out.m_Note = ": no module declaration";
            return;
        }
        if (mismatch)
        {
            out.m_Note = ": module name does not match its path";
            return;
        }
        std::string module;
        for (const auto& name : names)
        {
            if (!module.empty())
            {
                module += '.';
            }
            module.append(text, name.m_Start, name.m_End - name.m_Start);
        }
        out.m_Root = std::move(root);
        out.m_Module = std::move(module);
    }
    auto FileId(const Source& source) -> uint32_t
    {
        const auto& path = source.m_Path;
        const auto& fileKey = Key(path);
        if (const auto k_Found = m_FileIds.find(fileKey); k_Found != m_FileIds.end())
        {
            return k_Found->second;
        }
        const auto k_Id = static_cast<uint32_t>(m_Index->m_Files.size());
        m_Index->m_Files.push_back({path, fileKey, std::make_shared<const std::string>(source.m_Text)});
        m_FileIds.emplace(fileKey, k_Id);
        return k_Id;
    }
    // Each root has independent file numbering. Merge in scan order so a
    // warm result has the same identities and ordering as a cold one.
    auto IndexRoots(const std::vector<Root*>& roots, size_t limit) -> bool
    {
        // Bound the number of outstanding programs AND decoded indexes.
        // A cache hit never needs an extra worker or a second filesystem view.
        for (size_t start = 0; start < roots.size(); start += limit)
        {
            const auto k_Count = std::min(limit, roots.size() - start);
            std::vector<std::unique_ptr<Builder>> parts;
            std::vector<size_t> misses;
            for (size_t i = 0; i < k_Count; ++i)
            {
                parts.push_back(std::make_unique<Builder>(m_Job, m_Cache));
                if (!m_Cache.Restore(*roots[start + i], m_Job, *parts.back()->m_Index))
                {
                    misses.push_back(i);
                }
                if (CurrentThreadBail() == ThreadBailKind::Cancelled)
                {
                    return false;
                }
            }
            m_Index->m_Rebuilt += misses.size();
            if (!Parallel(m_Job, misses.size(), limit, m_Index->m_RootWorkers,
                          [&](size_t n)
                          {
                              const auto k_Id = misses[n];
                              parts[k_Id]->Build(*roots[start + k_Id]);
                          }))
            {
                return false;
            }
            for (size_t i = 0; i < k_Count; ++i)
            {
                auto& part = *parts[i];
                if (part.m_Record)
                {
                    m_Cache.Publish(*roots[start + i], std::move(*part.m_Record), *part.m_Index);
                }
                Merge(*part.m_Index);
                if (CurrentThreadBail() == ThreadBailKind::Cancelled)
                {
                    return false;
                }
            }
        }
        return true;
    }
    std::optional<WorkspaceCache::Record> m_Record;
    void Merge(WorkspaceIndex& index)
    {
        m_Index->m_Programs += index.m_Programs;
        m_Index->m_DependenciesReused += index.m_DependenciesReused;
        m_Index->m_DiskHits += index.m_DiskHits;
        m_Index->m_Patched += index.m_Patched;
        m_Index->m_MemoryHits += index.m_MemoryHits;
        m_Index->m_Writes += index.m_Writes;
        for (auto& file : index.m_Degraded)
        {
            m_Index->m_Degraded.push_back(std::move(file));
        }
        std::vector<uint32_t> ids;
        for (auto& file : index.m_Files)
        {
            const auto [k_At, k_Added] =
                m_FileIds.try_emplace(file.m_Key, static_cast<uint32_t>(m_Index->m_Files.size()));
            ids.push_back(k_At->second);
            if (k_Added)
            {
                m_Index->m_Files.push_back(std::move(file));
            }
        }
        // Transfer the node (including its site allocation) for each new
        // identity. Only shared dependencies need to append to an existing list.
        auto& merged = m_Index->m_References;
        while (!index.m_References.empty())
        {
            if (PollCancellationNonThrowing())
            {
                RecordThreadCancelled();
                return;
            }
            auto node = index.m_References.extract(index.m_References.begin());
            for (auto& site : node.mapped())
            {
                site.m_File = ids[site.m_File];
            }
            const auto k_Inserted = merged.insert(std::move(node));
            if (!k_Inserted.inserted)
            {
                const auto& sites = k_Inserted.node.mapped();
                auto& output = k_Inserted.position->second;
                // A shared library often contributes exactly the same sites
                // from many roots. Finish would remove these after sorting.
                if (output != sites)
                {
                    output.insert(output.end(), sites.begin(), sites.end());
                }
            }
        }
        std::set<uint32_t> contributed;
        for (auto& symbol : index.m_Symbols)
        {
            symbol.m_File = ids[symbol.m_File];
            if (!m_SymbolsDone.contains(symbol.m_File))
            {
                contributed.insert(symbol.m_File);
                m_Index->m_Symbols.push_back(std::move(symbol));
            }
        }
        m_SymbolsDone.merge(contributed);
    }
    // The files of `root` the load dropped (a syntax error, a misplaced import:
    // their import in the synthetic entry failed): their uses are not indexed, so
    // a rename must not apply a site set without them (D-C111). Checking errors
    // keep the unit indexed and are not listed.
    void Degraded(const Root& root, const std::optional<Program>& program)
    {
        for (size_t i = 0; i < root.m_Modules.size() && i < root.m_Files.size(); ++i)
        {
            if (program && !program->m_Units.empty() &&
                program->m_Units[0]->m_Imports.contains("__agni_w" + std::to_string(i)))
            {
                continue;
            }
            const auto& path = root.m_Files[i];
            WorkspaceIndex::Degraded file{path.string(), PathKey(path), nullptr};
            if (const auto* open = m_Job.m_Overlays->Text(path))
            {
                file.m_Text = std::make_shared<const std::string>(*open);
            }
            else if (auto read = ReadBounded(path, SourceSizeLimit()); read.m_Status == BoundedRead::Status::Ok)
            {
                file.m_Text = std::make_shared<const std::string>(std::move(read.m_Text));
            }
            m_Index->m_Degraded.push_back(std::move(file));
        }
    }
    void Build(Root& root)
    {
        if (!TryBuild(root, true) && !PollCancellationNonThrowing())
        {
            ClearThreadBail();
            TryBuild(root, false);
        }
    }
    // Retry from a fresh synthetic entry if a fixup fails. No index or
    // cache mutation is allowed before accepting the restored program.
    auto TryBuild(Root& root, bool reuse) -> bool
    {
        if (PollCancellationNonThrowing())
        {
            RecordThreadCancelled();
            return true;
        }
        // The synthetic entry (D245): one import per module, built as a Module
        // directly (a path part spelled like a keyword cannot break a parse), with
        // a text whose lines the import spans point into.
        const auto k_EntryPath = root.m_Path / std::string(k_WorkspaceEntryName);
        std::string text = "module __agni_workspace__;\n";
        const LanguageMode k_Mode = m_Job.m_LanguageModeOverride.value_or(root.m_LanguageMode);
        Module module;
        module.m_Name = "__agni_workspace__";
        module.m_LanguageMode = k_Mode;
        for (size_t i = 0; i < root.m_Modules.size(); ++i)
        {
            Import import;
            import.m_Path = root.m_Modules[i];
            import.m_Alias = "__agni_w" + std::to_string(i);
            const auto k_Start = text.size();
            text += "import " + import.m_Path + " as " + import.m_Alias + ";\n";
            import.m_Span = {k_Start, text.size() - 1};
            module.m_Imports.push_back(std::move(import));
        }
        Source entry{k_EntryPath.string(), text, {}};
        const WorkspaceEntry k_Sources(*m_Job.m_Overlays, PathKey(k_EntryPath), entry.m_Text);
        std::optional<PackageSpellingScope> spelling;
        if (root.m_Plan)
        {
            spelling.emplace(BuildPackageSpellings(*root.m_Plan));
        }
        ResolutionIndex resolution;
        std::optional<Program> program;
        bool complete = false;
        BuildConfig build{m_Job.m_Target};
        build.m_TestBuild = m_Job.m_TestBuild;
        program.emplace(LoadProgramWithMode(entry, std::move(module), root.m_Path, root.m_Plan.get(), build, k_Sources,
                                            m_Job.m_LanguageModeOverride.value_or(root.m_LanguageMode), true));
        if (CurrentThreadBail() == ThreadBailKind::Cancelled)
        {
            return true;
        }
        if (HasThreadBail())
        {
            ClearThreadBail();
            program.reset();
        }
        else
        {
            // Loader recovery can discard a dependency without a unit whose
            // contents could be checked on replay. Do not persist that result.
            const bool k_Loaded = std::all_of(program->m_Units.begin(), program->m_Units.end(),
                                              [](const auto& unit)
                                              {
                                                  return unit->m_Source && unit->m_Source->m_Diagnostics.empty();
                                              });
            CheckedDependencies dependencies;
            if (reuse && k_Loaded && !dependencies.Restore(*program, root.m_Plan.get(), root.m_Path, resolution))
            {
                return false;
            }
            program->m_Resolutions = &resolution;
            Check(*program, false);
            if (CurrentThreadBail() == ThreadBailKind::Cancelled)
            {
                return true;
            }
            if (dependencies.m_Reused && (program->m_SnapshotReclaimFailed || program->m_ReclaimFailed ||
                                          HasThreadBail() || !program->m_PhasesComplete))
            {
                return false;
            }
            m_Index->m_DependenciesReused = dependencies.m_Reused;
            complete = k_Loaded && !HasThreadBail() && program->m_PhasesComplete;
            if (HasThreadBail())
            {
                ClearThreadBail();
            }
        }
        Degraded(root, program);
        if (!program || program->m_Units.size() < 2)
        {
            return true;
        }
        ++m_Index->m_Programs;
        if (program->m_Structures)
        {
            for (size_t i = 1; i < program->m_Units.size(); ++i)
            {
                IndexDeclarations(*program, i, resolution);
            }
        }
        std::unordered_map<std::string, const Unit*> units;
        for (size_t i = 1; i < program->m_Units.size(); ++i)
        {
            units.emplace(program->m_Units[i]->m_Source->m_Path, program->m_Units[i].get());
        }
        for (const auto& reference : resolution.m_References)
        {
            const auto k_Unit = units.find(reference.m_File);
            if (k_Unit == units.end() || reference.m_Target.empty() ||
                reference.m_Declaration.m_End <= reference.m_Declaration.m_Start)
            {
                continue; // the synthetic entry's imports, or no declaration
            }
            const auto& targetKey = Key(reference.m_Target);
            WorkspaceIndex::Site site;
            site.m_File = FileId(*k_Unit->second->m_Source);
            site.m_Span = reference.m_Span;
            site.m_Declaration = m_Index->m_Files[site.m_File].m_Key == targetKey &&
                                 reference.m_Span.m_Start == reference.m_Declaration.m_Start &&
                                 reference.m_Span.m_End == reference.m_Declaration.m_End;
            m_Index->m_References[DeclarationIdentity(targetKey, reference.m_Declaration)].push_back(site);
        }
        for (size_t i = 1; i < program->m_Units.size(); ++i)
        {
            Declarations(*program->m_Units[i], root.m_Plan.get(), root.m_Entry);
        }
        if (complete && m_Index->m_Degraded.empty() && !HasThreadBail())
        {
            m_Record = WorkspaceCache::Encode(root, m_Job, *program, *m_Index);
        }
        return true;
    }
    // Declarations of `unit` once, from its own package's program (spelled as
    // that package spells itself, D237); a dependency's units wait for their own
    // root.
    void Declarations(const Unit& unit, const SourcePlan* plan, const Fs::path& entryFile)
    {
        if (plan && unit.m_PackageId != plan->m_EntryPackage)
        {
            return;
        }
        const Fs::path k_Path(unit.m_Source->m_Path);
        if (!std::any_of(m_Job.m_Folders.begin(), m_Job.m_Folders.end(),
                         [&](const Fs::path& folder)
                         {
                             return Under(k_Path, folder);
                         }))
        {
            return; // a dependency outside the workspace
        }
        const auto k_File = FileId(*unit.m_Source);
        if (!m_SymbolsDone.insert(k_File).second)
        {
            return;
        }
        const auto k_Container = DisplayName(unit.m_Module.m_Name);
        const bool k_Entry = !entryFile.empty() && Key(entryFile.string()) == m_Index->m_Files[k_File].m_Key;
        const auto k_Add = [&](const std::string& name, const std::string& owner, int kind, Span span,
                               std::optional<bool> topLevel = std::nullopt, Span extent = {})
        {
            if (span.m_End > span.m_Start)
            {
                m_Index->m_Symbols.push_back({name, owner, kind, k_File, span,
                                              topLevel ? unit.m_Module.m_Name : std::string{}, topLevel.value_or(false),
                                              topLevel && k_Entry, extent});
            }
        };
        for (const auto& function : unit.m_Module.m_Functions)
        {
            if (!function.m_DestructorTarget.empty() || function.m_Test)
            {
                continue; // L3: a test has no name to look up
            }
            const auto k_Dot = function.m_Name.find('.');
            const auto k_Span = Describe(unit, function).m_Declaration;
            if (k_Dot == std::string::npos)
            {
                k_Add(function.m_Name, k_Container, 12, k_Span, function.m_PublicSymbol, function.m_Span);
            }
            else
            {
                k_Add(function.m_Name.substr(k_Dot + 1), k_Container + "::" + function.m_Name.substr(0, k_Dot), 6,
                      k_Span, std::nullopt, function.m_Span);
            }
        }
        for (const auto& structure : unit.m_Module.m_Structures)
        {
            k_Add(structure.m_Name, k_Container, 23, Describe(unit, structure).m_Declaration, structure.m_PublicSymbol);
            for (const auto& field : structure.m_Fields)
            {
                k_Add(field.m_Name, k_Container + "::" + structure.m_Name, 8,
                      Describe(unit, structure, field).m_Declaration);
            }
        }
        for (const auto& enumeration : unit.m_Module.m_Enumerations)
        {
            k_Add(enumeration.m_Name, k_Container, 10, Describe(unit, enumeration).m_Declaration,
                  enumeration.m_PublicSymbol);
            for (size_t i = 0; i < enumeration.m_Variants.size(); ++i)
            {
                k_Add(enumeration.m_Variants[i].m_Name, k_Container + "::" + enumeration.m_Name, 22,
                      Describe(unit, enumeration, i).m_Declaration);
            }
        }
        for (const auto& constant : unit.m_Module.m_Constants)
        {
            if (constant.m_Name.starts_with('$'))
            {
                continue; // RF1.a: a field default's hidden constant
            }
            k_Add(constant.m_Name, k_Container, 14, Describe(unit, constant).m_Declaration, constant.m_PublicSymbol);
        }
        for (const auto& alias : unit.m_Module.m_Aliases)
        {
            k_Add(alias.m_Name, k_Container, 26, Describe(unit, alias).m_Declaration, alias.m_PublicSymbol);
        }
    }
    void Finish()
    {
        for (auto& [k_Identity, sites] : m_Index->m_References)
        {
            (void)k_Identity;
            std::sort(sites.begin(), sites.end());
            sites.erase(std::unique(sites.begin(), sites.end()), sites.end());
        }
    }
};
} // namespace
auto BuildWorkspace(const WorkspaceJob& job, WorkspaceCache& cache) -> std::shared_ptr<WorkspaceIndex>
{
    ClearThreadBail();
    if (PollCancellationNonThrowing())
    {
        RecordThreadCancelled();
        return nullptr;
    }
    auto result = Builder(job, cache).Run();
    cache.EndBuild();
    return result;
}
} // namespace Agni::Lsp
