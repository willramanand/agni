// textDocument/prepareRename and textDocument/rename
// (history.md#editor-tooling-r3 R3c.4, D214, D250): the site set is the one
// textDocument/references answers (D247); a rename refuses keywords,
// non-identifiers, names already spelled in an affected scope and declarations
// outside the workspace folders, and answers versioned documentChanges
// (`changes` for a client without workspaceEdit.documentChanges). Builtin type
// names are refused as new names.
#include <algorithm>
#include <cstddef>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "analysis/ResolutionIndex.hpp"
#include "lsp/Bounds.hpp"
#include "lsp/Documents.hpp"
#include "lsp/Positions.hpp"
#include "lsp/ProjectNavigation.hpp"
#include "lsp/Protocol.hpp"
#include "lsp/Server.hpp"
#include "lsp/TextScan.hpp"
#include "lsp/Workspace.hpp"
#include "model/Module.hpp"
#include "model/Unit.hpp"
#include "protocol/Json.hpp"
#include "source/Span.hpp"
#include "syntax/Identifier.hpp"

namespace Agni::Lsp
{
using Agni::Protocol::Json;
namespace
{
auto Spelled(const std::string& text, Span span) -> std::string
{
    return span.m_End <= text.size() && span.m_Start < span.m_End ? text.substr(span.m_Start, span.m_End - span.m_Start)
                                                                  : std::string{};
}
auto Blank(char c) -> bool
{
    return c == ' ' || c == '\t' || c == '\n' || c == '\r';
}
auto Word(char c) -> bool
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' ||
           static_cast<unsigned char>(c) >= 0x80;
}
// Comments and text literals come from one lexer-order scan per text per
// request (text_scan.hpp, c-debt-batch3: was a forward scan from byte 0 per
// probe, O(sites x n)): block comments do not nest, `\` escapes in text, char
// literals ('"') are skipped, so a `/*` inside a line comment or a text (`//
// src/*.agni`) opens nothing (batch 19 review). The last token starting at or
// before `at`, or null.
auto TokenFrom(const TextScan& scan, size_t at) -> const ScanToken*
{
    auto after = std::partition_point(scan.m_Tokens.begin(), scan.m_Tokens.end(),
                                      [&](const ScanToken& token)
                                      {
                                          return token.m_Span.m_Start <= at;
                                      });
    return after == scan.m_Tokens.begin() ? nullptr : &*--after;
}
// `at` sits inside a `//` comment, a `/* */` comment or a text literal (batch
// 18 review:
// `// see import\nm::name()` is no symbol import).
auto InComment(const TextScan& scan, size_t at) -> bool
{
    const auto* token = at == 0 ? nullptr : TokenFrom(scan, at - 1);
    return token &&
           (at < token->m_Span.m_End || (token->m_Kind == ScanToken::Kind::LineComment && at == token->m_Span.m_End));
}
// The start of the `//` or `/* */` comment holding byte `at`, or npos (code or
// a text literal).
auto CommentHolding(const TextScan& scan, size_t at) -> size_t
{
    const auto* token = TokenFrom(scan, at);
    return token && token->m_Kind != ScanToken::Kind::String && at < token->m_Span.m_End ? token->m_Span.m_Start
                                                                                         : std::string::npos;
}
// `m::name`: the site's own qualifier picks its module, so the bare new name
// cannot capture it. A symbol import (`import m::name;`) binds `name` in the
// module, so it stays a collision unless an alias (`as other`) binds another
// name.
auto Qualified(const std::string& text, const TextScan& scan, Span span) -> bool
{
    // Blanks and comments before `at` (c-debt-batch2: `import a /*x*/ ::b`),
    // stepping to the comment's start. Lexer-order scan, so `// see a */` +
    // newline is a line comment (c-debt-batch3), not the end of a block comment.
    const auto k_SkipBack = [&](size_t& at)
    {
        while (true)
        {
            while (at > 0 && Blank(text[at - 1]))
            {
                --at;
            }
            const auto k_Open = at == 0 ? std::string::npos : CommentHolding(scan, at - 1);
            if (k_Open == std::string::npos)
            {
                return;
            }
            at = k_Open;
        }
    };
    auto at = std::min(span.m_Start, text.size());
    k_SkipBack(at);
    if (at < 2 || text[at - 1] != ':' || text[at - 2] != ':')
    {
        return false;
    }
    // Walk the path back token by token (`seg :: seg :: `), then the one word
    // before it must be the `import` keyword. A char walk over words / blanks
    // crossed lines and comments, so
    // `// helpers\nimport m::name;` hid the import (batch 17 review).
    auto from = at;
    while (true)
    {
        from -= 2; // the `::`
        k_SkipBack(from);
        const auto k_End = from;
        while (from > 0 && Word(text[from - 1]))
        {
            --from;
        }
        if (from == k_End)
        {
            return true; // `::` without a segment before it
        }
        k_SkipBack(from);
        if (from < 2 || text[from - 1] != ':' || text[from - 2] != ':')
        {
            break;
        }
    }
    auto keyword = from;
    while (keyword > 0 && Word(text[keyword - 1]))
    {
        --keyword;
    }
    if (from - keyword != 6 || text.compare(keyword, 6, "import") != 0 || InComment(scan, keyword))
    {
        return true;
    }
    auto after = std::min(span.m_End, text.size());
    while (after < text.size() && Blank(text[after]))
    {
        ++after;
    }
    return text.compare(after, 2, "as") == 0 && after + 2 < text.size() && !Word(text[after + 2]);
}
auto Under(const std::string& key, const std::string& folder) -> bool
{
    return key.starts_with(folder) &&
           (key.size() == folder.size() || key[folder.size()] == '/' || folder.ends_with('/'));
}
} // namespace
// Edits only target open documents or files under the workspace folders
// ("Security").
auto Server::Editable(const std::string& key) const -> bool
{
    if (m_Documents.contains(key))
    {
        return true;
    }
    return std::any_of(m_Folders.begin(), m_Folders.end(),
                       [&](const Fs::path& folder)
                       {
                           return Under(key, PathKey(folder));
                       });
}
// The declaration (or alias binding) under the cursor, or `failure` set with
// why not.
auto Server::FindRenameTarget(Document& document, const Json& params) -> std::optional<Server::RenameTarget>
{
    const auto k_Refuse = [&](std::string why) -> std::optional<RenameTarget>
    {
        m_Failure.emplace(static_cast<int>(ProtocolError::RequestFailed), "cannot rename: " + std::move(why));
        return std::nullopt;
    };
    if (!Current(document))
    {
        if (m_Interrupted)
        {
            return std::nullopt;
        }
        return k_Refuse("the document has no analysis");
    }
    RenameTarget renamed;
    renamed.m_Analysis = document.m_Analysis; // held: waiting for the index may install another
    const auto& analysis = *renamed.m_Analysis;
    const LineIndex k_Lines(analysis.m_Source->m_Text);
    const auto k_Offset = k_Lines.Offset(params.Get("position"), m_Utf8);
    if (!k_Offset)
    {
        return k_Refuse("the position is outside the document");
    }
    const auto k_Found = ResolveAt(*renamed.m_Analysis, *k_Offset);
    if (!k_Found || k_Found->m_Target.empty() || k_Found->m_Declaration.m_End <= k_Found->m_Declaration.m_Start)
    {
        return k_Refuse("no symbol at this position");
    }
    renamed.m_Found = *k_Found;
    renamed.m_Name = Spelled(analysis.m_Source->m_Text, k_Found->m_Span);
    std::string declared;
    if (const auto* text = UnitText(analysis, k_Found->m_Target))
    {
        declared = Spelled(*text, k_Found->m_Declaration);
    }
    if (declared.empty())
    {
        return k_Refuse("the declaration's source is not loaded");
    }
    // An `as` alias spells the declaration under another name: renaming it
    // renames only the alias binding and its uses in this module (D214). Only an
    // importable item can be bound under another name. The declaration span
    // should be exactly the name bytes; when it is not (a resolver fallback to
    // the whole item), the spelling comparison says nothing, so refuse rather
    // than edit the wrong set of sites.
    const auto k_Kind = k_Found->m_Kind;
    const bool k_Aliasable = k_Kind != SymbolReference::Kind::Local && k_Kind != SymbolReference::Kind::Field &&
                             k_Kind != SymbolReference::Kind::Variant && k_Kind != SymbolReference::Kind::Method;
    if (k_Kind != SymbolReference::Kind::Module && !ValidIdentifier(declared))
    {
        return k_Refuse("the declaration of '" + renamed.m_Name + "' is not located");
    }
    if (!k_Aliasable && renamed.m_Name != declared)
    {
        return k_Refuse("the declaration of '" + renamed.m_Name + "' is spelled '" + declared + "'");
    }
    renamed.m_Alias = renamed.m_Name != declared;
    if (!renamed.m_Alias && k_Kind == SymbolReference::Kind::Module)
    {
        return k_Refuse("modules are renamed by moving their file");
    }
    if (!ValidIdentifier(renamed.m_Name))
    {
        return k_Refuse("'" + renamed.m_Name + "' is not an identifier");
    }
    if (!renamed.m_Alias && !Editable(PathKey(Fs::path(k_Found->m_Target))))
    {
        return k_Refuse("'" + declared + "' is declared outside the workspace folders");
    }
    return renamed;
}
auto Server::PrepareRename(Document& document, const Json& params) -> Json
{
    if (auto ui = ProjectRequest(document, params, NavigationKind::PrepareRename))
    {
        return std::move(*ui);
    }
    const auto k_Renamed = FindRenameTarget(document, params);
    if (!k_Renamed)
    {
        return {};
    }
    const LineIndex k_Lines(k_Renamed->m_Analysis->m_Source->m_Text);
    return Json::Object()
        .Set("range", k_Lines.Range(k_Renamed->m_Found.m_Span, m_Utf8))
        .Set("placeholder", Json::String(k_Renamed->m_Name));
}
// D214 / D250: every site spelled like the renamed name, after the collision
// check over every affected file (each file holding an edited site; for a
// local, its item only).
auto Server::Rename(Document& document, const Json& params) -> Json
{
    const auto& name = *params.StringAt("newName");
    const auto k_Refuse = [&](std::string why) -> Json
    {
        m_Failure.emplace(static_cast<int>(ProtocolError::RequestFailed), "cannot rename: " + std::move(why));
        return {};
    };
    if (ReservedWord(name))
    {
        return k_Refuse("'" + name + "' is a keyword");
    }
    if (!ValidIdentifier(name))
    {
        return k_Refuse("'" + name + "' is not an identifier");
    }
    if (IsBuiltinTypeName(name))
    {
        return k_Refuse("'" + name + "' is a builtin type name");
    }
    if (auto ui = ProjectRequest(document, params, NavigationKind::Rename))
    {
        return std::move(*ui);
    }
    const auto k_Renamed = FindRenameTarget(document, params);
    if (!k_Renamed)
    {
        return {};
    }
    const auto& analysis = *k_Renamed->m_Analysis;
    const auto& found = k_Renamed->m_Found;
    const auto k_Index = CurrentWorkspace();
    if (m_Interrupted)
    {
        return {};
    }
    // c-debt-batch5 nit BUG (D-C111): a file whose load failed (E0003 misplaced
    // import, a syntax error) has no uses in the workspace index, so a rename
    // edited only the other files and broke it silently. Refuse rather than apply
    // a partial site set: the document itself or, for a declaration, any such
    // file that spells the name. Other errors keep the file indexed and do not
    // block a rename.
    if (k_Index)
    {
        const bool k_Everywhere = found.m_Kind != SymbolReference::Kind::Local && !k_Renamed->m_Alias;
        for (const auto& file : k_Index->m_Degraded)
        {
            const bool k_Mentions = !file.m_Text || file.m_Text->find(k_Renamed->m_Name) != std::string::npos;
            if (file.m_Key == document.m_Key || (k_Everywhere && k_Mentions))
            {
                return k_Refuse("'" + file.m_Path + "' has errors that hide its uses; fix them first");
            }
        }
    }
    auto sites = DeclarationSites(analysis, found, true, k_Index.get());
    const auto k_OwnKey = document.m_Key;
    std::erase_if(sites,
                  [&](const Site& site)
                  {
                      // Alias: its binding + uses in this file. Declaration: every site spelled
                      // like it (alias spellings keep their alias).
                      return (k_Renamed->m_Alias && site.m_Key != k_OwnKey) ||
                             Spelled(*site.m_Text, site.m_Span) != k_Renamed->m_Name;
                  });
    if (sites.empty())
    {
        return k_Refuse("no site of '" + k_Renamed->m_Name + "' found");
    }
    if (sites.size() > k_MaxRenameEdits)
    {
        return k_Refuse(std::to_string(sites.size()) + " edits exceed the limit of " +
                        std::to_string(k_MaxRenameEdits));
    }
    for (const auto& site : sites)
    {
        if (!Editable(site.m_Key))
        {
            return k_Refuse("'" + site.m_Path + "' is outside the workspace folders");
        }
    }
    if (name == k_Renamed->m_Name)
    {
        return m_DocumentChanges ? Json::Object().Set("documentChanges", Json::Array())
                                 : Json::Object().Set("changes", Json::Object());
    }
    // Collision (D250): another declaration's site spelled `name` in an affected
    // file. A local only looks inside its own item (from the item's start to the
    // next item's start).
    std::unordered_set<std::string> affected;
    for (const auto& site : sites)
    {
        affected.insert(site.m_Key);
    }
    std::optional<Span> scope;
    const Unit* ownUnit = nullptr;
    if (found.m_Kind == SymbolReference::Kind::Local && analysis.m_Program)
    {
        // The document's own unit (not necessarily units[0], e.g. under a package
        // entry).
        for (const auto& unit : analysis.m_Program->m_Units)
        {
            if (unit->m_Source->m_Path == analysis.m_Source->m_Path)
            {
                ownUnit = unit.get();
                break;
            }
        }
    }
    if (found.m_Kind == SymbolReference::Kind::Local)
    {
        static const Module k_None; // unit not found: the whole document is the item
        const auto& module = ownUnit ? ownUnit->m_Module : k_None;
        std::vector<size_t> starts;
        starts.reserve(module.m_Functions.size());
        for (const auto& function : module.m_Functions)
        { // methods `fn T.m` included
            starts.push_back(function.m_Span.m_Start);
        }
        for (const auto& structure : module.m_Structures)
        {
            starts.push_back(structure.m_Span.m_Start);
        }
        for (const auto& enumeration : module.m_Enumerations)
        {
            starts.push_back(enumeration.m_Span.m_Start);
        }
        for (const auto& constant : module.m_Constants)
        {
            starts.push_back(constant.m_Span.m_Start);
        }
        for (const auto& alias : module.m_Aliases)
        {
            starts.push_back(alias.m_Span.m_Start);
        }
        for (const auto& global : module.m_Globals)
        {
            starts.push_back(global.m_Span.m_Start);
        }
        std::sort(starts.begin(), starts.end());
        Span item{0, analysis.m_Source->m_Text.size()};
        for (const auto k_Start : starts)
        {
            if (k_Start <= found.m_Declaration.m_Start)
            {
                item.m_Start = k_Start;
            }
            else
            {
                item.m_End = k_Start;
                break;
            }
        }
        scope = item;
        affected = {k_OwnKey};
    }
    const auto k_TargetKey = PathKey(Fs::path(found.m_Target));
    const auto k_Identity = DeclarationIdentity(k_TargetKey, found.m_Declaration);
    std::unordered_map<std::string, std::string> keys;
    const auto k_KeyOf = [&](const std::string& path) -> const std::string&
    {
        auto known = keys.find(path);
        if (known == keys.end())
        {
            known = keys.emplace(path, PathKey(Fs::path(path))).first;
        }
        return known->second;
    };
    const auto k_InScope = [&](const std::string& key, Span span)
    {
        return affected.contains(key) && (!scope || (span.m_Start >= scope->m_Start && span.m_End <= scope->m_End));
    };
    const auto k_Collides = [&](const std::string& where)
    {
        return k_Refuse("'" + name + "' already names another symbol in " + where);
    };
    // One comment / text scan per file per request (c-debt-batch3), built on the
    // first site.
    std::unordered_map<const std::string*, TextScan> scans;
    const auto k_QualifiedSite = [&](const std::string& text, Span span)
    {
        auto found = scans.find(&text);
        if (found == scans.end())
        {
            found = scans.emplace(&text, ScanText(text)).first;
        }
        // A truncated scan reads past-cut comments as code (is1-c3 review): not
        // qualified, so the site counts as a collision and the rename refuses.
        return !found->second.m_Truncated && Qualified(text, found->second, span);
    };
    for (const auto& reference : analysis.m_Index.m_References)
    {
        const auto& key = k_KeyOf(reference.m_File);
        if (!k_InScope(key, reference.m_Span) || reference.m_Target.empty())
        {
            continue;
        }
        if (k_KeyOf(reference.m_Target) == k_TargetKey &&
            reference.m_Declaration.m_Start == found.m_Declaration.m_Start &&
            reference.m_Declaration.m_End == found.m_Declaration.m_End)
        {
            continue; // the renamed symbol itself
        }
        const auto* text = UnitText(analysis, reference.m_File);
        // D374: a qualified site resolving into another file than the renamed
        // symbol's keeps its meaning after the rename; same-file targets still
        // collide (two decls one module).
        if (text && Spelled(*text, reference.m_Span) == name &&
            !(k_KeyOf(reference.m_Target) != k_TargetKey && k_QualifiedSite(*text, reference.m_Span)))
        {
            return k_Collides(reference.m_File);
        }
    }
    if (k_Index && !scope)
    {
        for (const auto& [k_Other, k_Others] : k_Index->m_References)
        {
            if (k_Other == k_Identity)
            {
                continue;
            }
            const bool k_Elsewhere = k_Other.substr(0, k_Other.rfind('#')) != k_TargetKey;
            for (const auto& site : k_Others)
            {
                const auto& file = k_Index->m_Files[site.m_File];
                if (k_InScope(file.m_Key, site.m_Span) && Spelled(*file.m_Text, site.m_Span) == name &&
                    !(k_Elsewhere && k_QualifiedSite(*file.m_Text, site.m_Span)))
                {
                    return k_Collides(file.m_Path);
                }
            }
        }
    }
    // Versioned documentChanges: open documents carry their version, other files
    // null. A client without workspaceEdit.documentChanges gets the unversioned
    // `changes` map (uri -> edits).
    auto changes = Json::Array();
    auto byUri = Json::Object();
    const LineIndex* lines = nullptr;
    std::unique_ptr<LineIndex> owned;
    Json edits;
    std::string currentKey;
    const auto k_Flush = [&](const Site& last)
    {
        auto uri = PathUri(Fs::path(last.m_Path));
        Json version;
        if (const auto k_Open = m_Documents.find(last.m_Key); k_Open != m_Documents.end())
        {
            uri = k_Open->second.m_Uri;
            version = Json::Number(k_Open->second.m_Version);
        }
        if (!m_DocumentChanges)
        {
            byUri.Set(std::move(uri), std::move(edits));
            return;
        }
        changes.Push(
            Json::Object()
                .Set("textDocument",
                     Json::Object().Set("uri", Json::String(std::move(uri))).Set("version", std::move(version)))
                .Set("edits", std::move(edits)));
    };
    for (size_t i = 0; i < sites.size(); ++i)
    {
        const auto& site = sites[i];
        if (site.m_Key != currentKey)
        {
            if (i)
            {
                k_Flush(sites[i - 1]);
            }
            currentKey = site.m_Key;
            owned = std::make_unique<LineIndex>(*site.m_Text);
            lines = owned.get();
            edits = Json::Array();
        }
        edits.Push(Json::Object().Set("range", lines->Range(site.m_Span, m_Utf8)).Set("newText", Json::String(name)));
    }
    k_Flush(sites.back());
    if (m_DocumentChanges)
    {
        auto result = Json::Object();
        result.Set("documentChanges", std::move(changes));
        return result;
    }
    auto result = Json::Object();
    result.Set("changes", std::move(byUri));
    return result;
}
} // namespace Agni::Lsp
