// The workspace index (history.md#editor-tooling-r3 R3c.3, D245-D249).
#include "lsp/Workspace.hpp"
#include "lsp/WorkspaceCache.hpp"

#include <algorithm>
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
#include <utility>
#include <vector>

#include "analysis/Resolution.hpp"
#include "analysis/ResolutionIndex.hpp"
#include "base/Cancellation.hpp"
#include "diagnostics/Recovery.hpp"
#include "lsp/Documents.hpp"
#include "lsp/DocumentsInternal.hpp"
#include "lsp/internal/ProjectContext.hpp"
#include "lsp/Positions.hpp"
#include "model/Declarations.hpp"
#include "model/Module.hpp"
#include "modules/Load.hpp"
#include "platform/Files.hpp"
#include "sema/CheckProgram.hpp"
#include "source/PackageSpelling.hpp"
#include "source/ShippedStd.hpp"
#include "source/SourceLimits.hpp"
#include "source/Span.hpp"
#include "syntax/PathSpans.hpp"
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
// Every manifest directory and `.agni` file under `folder` (D213): no count
// cap; hidden directories (a leading '.') and symbolic links are skipped, so
// the walk never leaves the folder; cancellable per entry.
void Scan(const Fs::path& folder, std::vector<Fs::path>& manifests, std::vector<Fs::path>& sources,
          std::vector<std::string>& notes)
{
    std::error_code error;
    Fs::recursive_directory_iterator at(folder, Fs::directory_options::skip_permission_denied, error);
    if (error)
    {
        notes.push_back(folder.string() + ": not scanned (" + error.message() + ")");
        return;
    }
    for (const Fs::recursive_directory_iterator k_End; at != k_End; at.increment(error))
    {
        if (error)
        {
            notes.push_back(folder.string() + ": scan stopped (" + error.message() + ")");
            return;
        }
        if (PollCancellationNonThrowing())
        {
            RecordThreadCancelled();
            return;
        }
        const auto& entry = *at;
        const auto k_Name = entry.path().filename().string();
        std::error_code kind;
        if (entry.is_symlink(kind))
        {
            at.disable_recursion_pending();
            continue;
        }
        if (entry.is_directory(kind))
        {
            if (!k_Name.empty() && k_Name[0] == '.')
            {
                at.disable_recursion_pending();
            }
            continue;
        }
        if (!entry.is_regular_file(kind))
        {
            continue;
        }
        if (k_Name == "agni.toml")
        {
            manifests.push_back(NormalizeProjectPath(entry.path().parent_path()));
        }
        else if (entry.path().extension() == ".agni" && k_Name != k_WorkspaceEntryName)
        {
            sources.push_back(NormalizeProjectPath(entry.path()));
        }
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
        for (const auto& folder : m_Job.m_Folders)
        {
            Scan(folder, manifests, sources, m_Index->m_Notes);
            if (CurrentThreadBail() == ThreadBailKind::Cancelled)
            {
                return nullptr;
            }
        }
        std::sort(manifests.begin(), manifests.end());
        manifests.erase(std::unique(manifests.begin(), manifests.end()), manifests.end());
        std::sort(sources.begin(), sources.end());
        sources.erase(std::unique(sources.begin(), sources.end()), sources.end());
        std::vector<Root> roots;
        for (const auto& manifest : manifests)
        {
            if (PollCancellationNonThrowing())
            {
                RecordThreadCancelled();
                return nullptr;
            }
            std::string note;
            for (auto& package : WorkspacePackages(manifest, std::string(k_WorkspaceEntryName), note))
            {
                const bool k_Inside = std::any_of(m_Job.m_Folders.begin(), m_Job.m_Folders.end(),
                                                  [&](const Fs::path& folder)
                                                  {
                                                      return Under(package.m_SourceRoot, folder);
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
        std::vector<Root> standalone;
        for (const auto& file : sources)
        {
            Place(file, roots, manifests, standalone);
        }
        for (auto& root : standalone)
        {
            roots.push_back(std::move(root));
        }
        for (auto& root : roots)
        {
            if (!root.m_Modules.empty())
            {
                if (m_Job.m_Rename && !MayAffectRename(root, *m_Job.m_Rename))
                {
                    m_Index->m_Rename = m_Job.m_Rename;
                }
                else
                {
                    IndexRoot(root);
                }
                if (CurrentThreadBail() == ThreadBailKind::Cancelled)
                {
                    return nullptr;
                }
            }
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
    void Place(const Fs::path& file, std::vector<Root>& roots, const std::vector<Fs::path>& manifests,
               std::vector<Root>& standalone)
    {
        Root* owner = nullptr;
        for (auto& root : roots)
        {
            if (Under(file, root.m_Path) && (!owner || root.m_Path.string().size() > owner->m_Path.string().size()))
            {
                owner = &root;
            }
        }
        if (owner)
        {
            if (auto name = LogicalName(file, owner->m_Path); !name.empty())
            {
                owner->m_Modules.push_back(std::move(name));
                owner->m_Files.push_back(file);
            }
            else
            {
                m_Index->m_Notes.push_back(file.string() + ": not a module path");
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
                m_Index->m_Notes.push_back(file.string() + ": not read");
                return;
            }
            text = std::move(read.m_Text);
        }
        auto [names, root, mismatch] = ResolveModulePath(text, file);
        if (names.empty())
        {
            m_Index->m_Notes.push_back(file.string() + ": no module declaration");
            return;
        }
        if (mismatch)
        {
            m_Index->m_Notes.push_back(file.string() + ": module name does not match its path");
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
        for (auto& existing : standalone)
        {
            if (existing.m_Path == root)
            {
                existing.m_Modules.push_back(std::move(module));
                existing.m_Files.push_back(file);
                return;
            }
        }
        standalone.push_back(Root{root, nullptr, {std::move(module)}, {}, {file}});
    }
    auto FileId(const Unit& unit) -> uint32_t
    {
        const auto& path = unit.m_Source->m_Path;
        const auto& fileKey = Key(path);
        if (const auto k_Found = m_FileIds.find(fileKey); k_Found != m_FileIds.end())
        {
            return k_Found->second;
        }
        const auto k_Id = static_cast<uint32_t>(m_Index->m_Files.size());
        m_Index->m_Files.push_back({path, fileKey, std::make_shared<const std::string>(unit.m_Source->m_Text)});
        m_FileIds.emplace(fileKey, k_Id);
        return k_Id;
    }
    // Each root has independent file numbering. Merge in scan order so a
    // warm result has the same identities and ordering as a cold one.
    void IndexRoot(Root& root)
    {
        Builder part(m_Job, m_Cache);
        auto& index = *part.m_Index;
        if (!m_Cache.Restore(root, m_Job, index))
        {
            if (CurrentThreadBail() == ThreadBailKind::Cancelled)
            {
                return;
            }
            ++m_Index->m_Rebuilt;
            part.Build(root);
        }
        if (CurrentThreadBail() == ThreadBailKind::Cancelled)
        {
            return;
        }
        m_Index->m_Programs += index.m_Programs;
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
        if (PollCancellationNonThrowing())
        {
            RecordThreadCancelled();
            return;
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
            return;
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
            program->m_Resolutions = &resolution;
            Check(*program, false);
            if (CurrentThreadBail() == ThreadBailKind::Cancelled)
            {
                return;
            }
            complete = k_Loaded && !HasThreadBail() && program->m_PhasesComplete;
            if (HasThreadBail())
            {
                ClearThreadBail();
            }
        }
        Degraded(root, program);
        if (!program || program->m_Units.size() < 2)
        {
            return;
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
            site.m_File = FileId(*k_Unit->second);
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
            m_Cache.Save(root, m_Job, *program, *m_Index);
        }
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
        const auto k_File = FileId(unit);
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
