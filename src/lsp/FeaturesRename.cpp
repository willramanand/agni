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
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "analysis/Resolution.hpp"
#include "analysis/ResolutionIndex.hpp"
#include "lsp/Bounds.hpp"
#include "lsp/Documents.hpp"
#include "lsp/DocumentsInternal.hpp"
#include "lsp/Positions.hpp"
#include "lsp/ProjectNavigation.hpp"
#include "lsp/Protocol.hpp"
#include "lsp/Server.hpp"
#include "lsp/TextScan.hpp"
#include "lsp/Workspace.hpp"
#include "model/Ast.hpp"
#include "model/Function.hpp"
#include "model/Module.hpp"
#include "model/Unit.hpp"
#include "protocol/Json.hpp"
#include "sema/NameLookup.hpp"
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
void SkipTriviaBack(const std::string& text, const TextScan& scan, size_t& at)
{
    while (true)
    {
        while (at > 0 && Blank(text[at - 1]))
        {
            --at;
        }
        if (scan.m_Truncated || at == 0)
        {
            return;
        }
        const auto k_Open = CommentHolding(scan, at - 1);
        if (k_Open == std::string::npos)
        {
            return;
        }
        at = k_Open;
    }
}
void SkipTriviaForward(const std::string& text, const TextScan& scan, size_t& at, size_t limit)
{
    while (true)
    {
        while (at < limit && Blank(text[at]))
        {
            ++at;
        }
        if (scan.m_Truncated || at >= limit)
        {
            return;
        }
        const auto* token = TokenFrom(scan, at);
        if (!token || token->m_Kind == ScanToken::Kind::String || at < token->m_Span.m_Start ||
            at >= token->m_Span.m_End)
        {
            return;
        }
        at = std::min(token->m_Span.m_End, limit);
    }
}
auto SkipTokenBack(const TextScan& scan, size_t& pos) -> bool
{
    if (scan.m_Truncated || pos == 0)
    {
        return false;
    }
    const auto* token = TokenFrom(scan, pos - 1);
    if (token && pos - 1 < token->m_Span.m_End)
    {
        pos = token->m_Span.m_Start;
        return true;
    }
    return false;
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
template <class Visitor>
void WalkExpressions(const std::string& fileKey, const Expr* root, Visitor&& onExpr, const Stmt* body = nullptr)
{
    if (!root && !body)
    {
        return;
    }
    std::vector<const Expr*> exprs;
    if (root)
    {
        exprs.push_back(root);
    }
    std::vector<const Stmt*> stmts;
    if (body)
    {
        stmts.push_back(body);
    }
    while (!exprs.empty() || !stmts.empty())
    {
        if (!stmts.empty())
        {
            const auto* s = stmts.back();
            stmts.pop_back();
            for (const auto* e : {&s->m_Expr, &s->m_Condition, &s->m_Place})
            {
                if (*e)
                {
                    exprs.push_back(e->Get());
                }
            }
            for (const auto& child : s->m_Statements)
            {
                if (child)
                {
                    stmts.push_back(child.Get());
                }
            }
            for (const auto* child : {&s->m_Body, &s->m_Otherwise, &s->m_Init, &s->m_Increment})
            {
                if (*child)
                {
                    stmts.push_back(child->Get());
                }
            }
            continue;
        }
        const auto* e = exprs.back();
        exprs.pop_back();
        onExpr(fileKey, *e);
        if (e->m_Count)
        {
            exprs.push_back(e->m_Count.get());
        }
        if (e->m_UpdateBase)
        {
            exprs.push_back(e->m_UpdateBase.Get());
        }
        for (const auto& arg : e->m_Args)
        {
            if (arg)
            {
                exprs.push_back(arg.Get());
            }
        }
        for (const auto& arm : e->m_Arms)
        {
            if (arm && arm->m_Guard)
            {
                exprs.push_back(arm->m_Guard.Get());
            }
            if (arm && arm->m_Expr)
            {
                exprs.push_back(arm->m_Expr.Get());
            }
            if (arm && arm->m_Body)
            {
                stmts.push_back(arm->m_Body.Get());
            }
        }
    }
}
} // namespace
auto DirectCallOffsets(const Module& module, const std::string& qualifiedName) -> std::vector<size_t>
{
    std::vector<size_t> result;
    for (const auto& fn : module.m_Functions)
    {
        WalkExpressions(
            {}, nullptr,
            [&](const std::string&, const Expr& expr)
            {
                if (expr.m_Kind == Expr::Kind::Call && expr.m_Text == qualifiedName)
                {
                    result.push_back(expr.m_Span.m_Start);
                }
            },
            fn.m_Body.Get());
    }
    std::sort(result.begin(), result.end());
    return result;
}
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
// A direct module call needs no inference if the loader can account for
// every use and the replacement is absent from all affected files. Any
// ambiguity goes through the normal checked rename and collision rules.
auto Server::CallIndex(Document& document, const Json& params) -> std::shared_ptr<const WorkspaceIndex>
{
    if (m_Interrupted || !document.m_Refused.empty() || m_Folders.empty() || WorkspaceFresh())
    {
        return nullptr;
    }
    const auto& text = document.m_Text;
    const LineIndex k_Lines(text);
    const auto k_Pos = k_Lines.Offset(params.Get("position"), m_Utf8);
    if (!k_Pos || *k_Pos >= text.size())
    {
        return nullptr;
    }
    size_t first = *k_Pos;
    size_t last = first;
    while (first && Word(text[first - 1]))
    {
        --first;
    }
    while (last < text.size() && Word(text[last]))
    {
        ++last;
    }
    if (first < 3 || first == last || last >= text.size() || text[last] != '(' ||
        (text.compare(first - 2, 2, "::") && text.compare(first - 3, 3, "fn ")))
    {
        return nullptr;
    }
    const auto k_Name = text.substr(first, last - first);
    if (!ValidIdentifier(k_Name))
    {
        return nullptr;
    }
    return CurrentWorkspace(RenameScope{document.m_Key, k_Name, first});
}
auto Server::CallRename(Document& document, const Json& params, const std::string* replacement) -> std::optional<Json>
{
    const auto k_Index = CallIndex(document, params);
    if (m_Interrupted)
    {
        return Json{};
    }
    if (!k_Index || k_Index->m_CallIdentity.empty() || !k_Index->m_Rename || !k_Index->m_Rename->m_Cursor)
    {
        return std::nullopt;
    }
    const auto k_First = *k_Index->m_Rename->m_Cursor;
    const auto& name = k_Index->m_Rename->m_Name;
    if (replacement && *replacement == name)
    {
        return std::nullopt;
    }
    const auto* found = k_Index->Sites(k_Index->m_CallIdentity);
    if (!found || found->empty() || found->size() > k_MaxRenameEdits)
    {
        return std::nullopt;
    }
    std::vector<Site> sites;
    for (const auto& hit : *found)
    {
        const auto& file = k_Index->m_Files[hit.m_File];
        if (!Editable(file.m_Key) || (replacement && file.m_Text->find(*replacement) != std::string::npos))
        {
            return std::nullopt;
        }
        sites.push_back({file.m_Key, file.m_Path, hit.m_Span, file.m_Text.get()});
    }
    if (!replacement)
    {
        return Json::Object()
            .Set("range", LineIndex(document.m_Text).Range({k_First, k_First + name.size()}, m_Utf8))
            .Set("placeholder", Json::String(name));
    }
    std::sort(sites.begin(), sites.end(),
              [](const Site& a, const Site& b)
              {
                  return std::tie(a.m_Key, a.m_Span.m_Start) < std::tie(b.m_Key, b.m_Span.m_Start);
              });
    return RenameEdits(sites,
                       [&](const Site&)
                       {
                           return *replacement;
                       });
}
auto Server::PrepareRename(Document& document, const Json& params) -> Json
{
    if (auto quick = CallRename(document, params, nullptr))
    {
        return std::move(*quick);
    }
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
    if (auto quick = CallRename(document, params, &name))
    {
        return std::move(*quick);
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
    const auto k_TargetKey = PathKey(Fs::path(found.m_Target));
    // A local's sites and collisions are confined to its enclosing item. Only
    // trust the document alone when its complete program is available.
    const bool k_LocalOnly = found.m_Kind == SymbolReference::Kind::Local && analysis.m_Program &&
                             !analysis.m_SyntaxFailed && analysis.m_Complete && k_TargetKey == document.m_Key;
    const auto k_Index = k_LocalOnly ? nullptr : CurrentWorkspace(RenameScope{k_TargetKey, k_Renamed->m_Name});
    if (m_Interrupted)
    {
        return {};
    }
    if (!k_LocalOnly && !m_Folders.empty() && !k_Index)
    {
        return k_Refuse("workspace analysis failed; cannot verify all uses");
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
        const auto k_LiveClean = [&](const std::string& key) -> bool
        {
            if (key == document.m_Key)
            {
                return analysis.m_Program && !analysis.m_SyntaxFailed && analysis.m_Complete;
            }
            if (analysis.m_Program)
            {
                for (const auto& unit : analysis.m_Program->m_Units)
                {
                    if (unit->m_Source && PathKey(Fs::path(unit->m_Source->m_Path)) == key)
                    {
                        const auto k_Open = m_Documents.find(key);
                        if (k_Open != m_Documents.end() && k_Open->second.m_Analysis &&
                            k_Open->second.m_Analysis->m_Version == k_Open->second.m_Version)
                        {
                            const auto& openAnalysis = *k_Open->second.m_Analysis;
                            return openAnalysis.m_Program && !openAnalysis.m_SyntaxFailed && openAnalysis.m_Complete;
                        }
                        return !analysis.m_SyntaxFailed && analysis.m_Complete;
                    }
                }
            }
            return false;
        };
        for (const auto& file : k_Index->m_Degraded)
        {
            if (k_LiveClean(file.m_Key))
            {
                continue;
            }
            const bool k_Mentions = !file.m_Text || file.m_Text->find(k_Renamed->m_Name) != std::string::npos;
            if (file.m_Key == document.m_Key || (k_Everywhere && k_Mentions))
            {
                return k_Refuse("'" + file.m_Path + "' has errors that hide its uses; fix them first");
            }
        }
    }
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
    // Collect Edition 3 shorthand field sites (`{ x }`), synthesized default
    // call-site argument spans, and constant references inside parameter defaults.
    struct SpanKey
    {
        std::string m_Key;
        size_t m_Start = 0;
        size_t m_End = 0;
        auto operator==(const SpanKey& other) const -> bool = default;
    };
    struct SpanKeyHash
    {
        auto operator()(const SpanKey& k) const noexcept -> size_t
        {
            size_t h = std::hash<std::string>{}(k.m_Key);
            h ^= std::hash<size_t>{}(k.m_Start) + 0x9e3779b9u + (h << 6u) + (h >> 2u);
            h ^= std::hash<size_t>{}(k.m_End) + 0x9e3779b9u + (h << 6u) + (h >> 2u);
            return h;
        }
    };
    struct ShorthandFieldRef
    {
        std::string m_Key;
        std::string m_Path;
        Span m_Span;
        const std::string* m_Text = nullptr;
        std::string m_TypeName;
        std::string m_FieldName;
    };
    std::unordered_set<SpanKey, SpanKeyHash> shorthandSpans;
    std::vector<ShorthandFieldRef> shorthandFieldRefs;
    std::unordered_set<SpanKey, SpanKeyHash> synthesizedDefaultSpans;
    std::unordered_set<std::string> programUnitKeys;
    if (analysis.m_Program)
    {
        const std::string* currentPath = nullptr;
        const std::string* currentText = nullptr;
        const auto k_RecordExpr = [&](const std::string& fileKey, const Expr& e)
        {
            if (e.m_FieldShorthand && e.m_Span.m_End > e.m_Span.m_Start)
            {
                shorthandSpans.insert({fileKey, e.m_Span.m_Start, e.m_Span.m_End});
            }
            if (e.m_Kind == Expr::Kind::Initializer && currentPath && currentText)
            {
                for (size_t idx = 0; idx < e.m_Args.size() && idx < e.m_FieldNames.size(); ++idx)
                {
                    const auto& arg = e.m_Args[idx];
                    if (arg && arg->m_FieldShorthand && arg->m_Span.m_End > arg->m_Span.m_Start)
                    {
                        shorthandFieldRefs.push_back({fileKey, *currentPath, arg->m_Span, currentText,
                                                      std::string(e.m_Type.m_Name), e.m_FieldNames[idx]});
                    }
                }
            }
            if (e.m_SynthesizedDefaults > 0 && !e.m_Args.empty())
            {
                const size_t k_Count = std::min<size_t>(e.m_SynthesizedDefaults, e.m_Args.size());
                const size_t k_First = e.m_Args.size() - k_Count;
                for (size_t i = k_First; i < e.m_Args.size(); ++i)
                {
                    WalkExpressions(fileKey, e.m_Args[i].Get(),
                                    [&](const std::string& fk, const Expr& sub)
                                    {
                                        if (sub.m_Span.m_End > sub.m_Span.m_Start)
                                        {
                                            synthesizedDefaultSpans.insert({fk, sub.m_Span.m_Start, sub.m_Span.m_End});
                                        }
                                    });
                }
            }
        };
        for (const auto& unit : analysis.m_Program->m_Units)
        {
            if (!unit->m_Source)
            {
                continue;
            }
            const auto& fileKey = k_KeyOf(unit->m_Source->m_Path);
            if (k_LocalOnly && fileKey != k_TargetKey)
            {
                continue;
            }
            currentPath = &unit->m_Source->m_Path;
            currentText = &unit->m_Source->m_Text;
            programUnitKeys.insert(fileKey);
            for (const auto& fn : unit->m_Module.m_Functions)
            {
                WalkExpressions(fileKey, nullptr, k_RecordExpr, fn.m_Body.Get());
                for (const auto& param : fn.m_Parameters)
                {
                    WalkExpressions(fileKey, param.m_DefaultExpr.get(), k_RecordExpr);
                }
            }
            for (const auto& synth : unit->m_Module.m_SynthesizedMethods)
            {
                if (synth)
                {
                    WalkExpressions(fileKey, nullptr, k_RecordExpr, synth->m_Body.Get());
                }
            }
            for (const auto& iface : unit->m_Module.m_Interfaces)
            {
                for (const auto& req : iface.m_Requirements)
                {
                    for (const auto& param : req.m_Parameters)
                    {
                        WalkExpressions(fileKey, param.m_DefaultExpr.get(), k_RecordExpr);
                    }
                }
            }
            for (const auto& c : unit->m_Module.m_Constants)
            {
                WalkExpressions(fileKey, c.m_Expr.Get(), k_RecordExpr);
            }
            for (const auto& g : unit->m_Module.m_Globals)
            {
                WalkExpressions(fileKey, g.m_Initializer.Get(), k_RecordExpr);
            }
            for (const auto& sa : unit->m_Module.m_StaticAsserts)
            {
                WalkExpressions(fileKey, sa.m_Expr.Get(), k_RecordExpr);
            }
        }
    }
    std::unordered_map<const std::string*, TextScan> scans;
    const auto k_ScanOf = [&](const std::string& text) -> const TextScan&
    {
        auto found = scans.find(&text);
        if (found == scans.end())
        {
            found = scans.emplace(&text, ScanText(text)).first;
        }
        return found->second;
    };
    auto sites = DeclarationSites(analysis, found, true, k_Index.get());
    // Edition 3 (§8.2): renaming a struct field also updates `Interface(field)`
    // delegation clauses on conformances of that struct.
    if (found.m_Kind == SymbolReference::Kind::Field && !k_Renamed->m_Alias && analysis.m_Program)
    {
        const Unit* ownerUnit = nullptr;
        size_t ownerStructIdx = 0;
        std::string ownerStructName;
        std::string ownerStructKey;
        for (const auto& unit : analysis.m_Program->m_Units)
        {
            if (!unit->m_Source || k_KeyOf(unit->m_Source->m_Path) != k_TargetKey)
            {
                continue;
            }
            for (size_t s = 0; s < unit->m_Module.m_Structures.size(); ++s)
            {
                const auto& st = unit->m_Module.m_Structures[s];
                for (const auto& field : st.m_Fields)
                {
                    const auto k_Decl = Describe(*unit, st, field).m_Declaration;
                    if (k_Decl.m_Start == found.m_Declaration.m_Start && k_Decl.m_End == found.m_Declaration.m_End)
                    {
                        ownerUnit = unit.get();
                        ownerStructIdx = s;
                        ownerStructName = st.m_Name;
                        ownerStructKey = unit->m_Module.m_Name + '.' + st.m_Name;
                        break;
                    }
                }
                if (ownerUnit)
                {
                    break;
                }
            }
            if (ownerUnit)
            {
                break;
            }
        }
        if (ownerUnit)
        {
            const auto* ownerStruct = &ownerUnit->m_Module.m_Structures[ownerStructIdx];
            for (const auto& sf : shorthandFieldRefs)
            {
                if (sf.m_FieldName != k_Renamed->m_Name)
                {
                    continue;
                }
                bool sameOwner = sf.m_TypeName == ownerStructKey;
                if (!sameOwner && analysis.m_Program->m_Structures)
                {
                    if (const auto k_It = analysis.m_Program->m_Structures->find(sf.m_TypeName);
                        k_It != analysis.m_Program->m_Structures->end() && k_It->second)
                    {
                        sameOwner = k_It->second == ownerStruct || k_It->second->m_InstanceOf == ownerStruct;
                    }
                }
                if (sameOwner && Spelled(*sf.m_Text, sf.m_Span) == k_Renamed->m_Name)
                {
                    sites.push_back({sf.m_Key, sf.m_Path, sf.m_Span, sf.m_Text});
                }
            }
            // Cross-file shorthand struct initializers in workspace files outside analysis.m_Program.
            if (k_Index)
            {
                const auto k_StructDecl = Describe(*ownerUnit, *ownerStruct).m_Declaration;
                if (k_StructDecl.m_End > k_StructDecl.m_Start)
                {
                    if (const auto* structSites = k_Index->Sites(DeclarationIdentity(k_TargetKey, k_StructDecl)))
                    {
                        for (const auto& stSite : *structSites)
                        {
                            const auto& file = k_Index->m_Files[stSite.m_File];
                            if (programUnitKeys.contains(file.m_Key) || !file.m_Text)
                            {
                                continue;
                            }
                            const auto& text = *file.m_Text;
                            const auto& scan = k_ScanOf(text);
                            size_t pos = stSite.m_Span.m_End;
                            SkipTriviaForward(text, scan, pos, text.size());
                            if (pos < text.size() && text[pos] == '<')
                            {
                                int angle = 0;
                                while (pos < text.size())
                                {
                                    SkipTriviaForward(text, scan, pos, text.size());
                                    if (pos >= text.size())
                                    {
                                        break;
                                    }
                                    if (text[pos] == '<')
                                    {
                                        ++angle;
                                    }
                                    else if (text[pos] == '>')
                                    {
                                        if (--angle == 0)
                                        {
                                            ++pos;
                                            break;
                                        }
                                    }
                                    ++pos;
                                }
                                SkipTriviaForward(text, scan, pos, text.size());
                            }
                            if (pos >= text.size() || text[pos] != '{')
                            {
                                continue;
                            }
                            int brace = 1;
                            int paren = 0;
                            int bracket = 0;
                            size_t itemStart = pos + 1;
                            for (size_t cur = pos + 1; cur < text.size() && brace > 0; ++cur)
                            {
                                const char k_Ch = text[cur];
                                if (k_Ch == '/' && cur + 1 < text.size() && text[cur + 1] == '/')
                                {
                                    cur += 2;
                                    while (cur < text.size() && text[cur] != '\n')
                                    {
                                        ++cur;
                                    }
                                    continue;
                                }
                                if (k_Ch == '/' && cur + 1 < text.size() && text[cur + 1] == '*')
                                {
                                    cur += 2;
                                    while (cur + 1 < text.size() && !(text[cur] == '*' && text[cur + 1] == '/'))
                                    {
                                        ++cur;
                                    }
                                    if (cur + 1 < text.size())
                                    {
                                        ++cur;
                                    }
                                    continue;
                                }
                                if (k_Ch == '"' || k_Ch == '\'')
                                {
                                    const char k_Quote = k_Ch;
                                    ++cur;
                                    while (cur < text.size() && text[cur] != k_Quote)
                                    {
                                        if (text[cur] == '\\' && cur + 1 < text.size())
                                        {
                                            ++cur;
                                        }
                                        ++cur;
                                    }
                                    continue;
                                }
                                if (k_Ch == '{')
                                {
                                    ++brace;
                                }
                                else if (k_Ch == '}')
                                {
                                    --brace;
                                }
                                else if (brace == 1 && k_Ch == '(')
                                {
                                    ++paren;
                                }
                                else if (brace == 1 && k_Ch == ')' && paren > 0)
                                {
                                    --paren;
                                }
                                else if (brace == 1 && k_Ch == '[')
                                {
                                    ++bracket;
                                }
                                else if (brace == 1 && k_Ch == ']' && bracket > 0)
                                {
                                    --bracket;
                                }
                                if (brace == 0 || (brace == 1 && paren == 0 && bracket == 0 && k_Ch == ','))
                                {
                                    size_t trimStart = itemStart;
                                    size_t trimEnd = cur;
                                    SkipTriviaForward(text, scan, trimStart, trimEnd);
                                    SkipTriviaBack(text, scan, trimEnd);
                                    if (trimEnd > trimStart && trimEnd - trimStart == k_Renamed->m_Name.size() &&
                                        text.compare(trimStart, trimEnd - trimStart, k_Renamed->m_Name) == 0)
                                    {
                                        sites.push_back(
                                            {file.m_Key, file.m_Path, {trimStart, trimEnd}, file.m_Text.get()});
                                        shorthandSpans.insert({file.m_Key, trimStart, trimEnd});
                                    }
                                    itemStart = cur + 1;
                                }
                            }
                        }
                    }
                }
            }
            for (const auto& unit : analysis.m_Program->m_Units)
            {
                if (!unit->m_Source)
                {
                    continue;
                }
                const auto& unitText = unit->m_Source->m_Text;
                const auto& unitKey = k_KeyOf(unit->m_Source->m_Path);
                for (const auto& conf : unit->m_Module.m_Conformances)
                {
                    if (conf.m_DelegateField.empty() || conf.m_DelegateField != k_Renamed->m_Name ||
                        conf.m_DelegateSpan.m_End <= conf.m_DelegateSpan.m_Start)
                    {
                        continue;
                    }
                    const bool k_SameOwner = (!conf.m_OwnerEnumeration && conf.m_Owner && unit.get() == ownerUnit &&
                                              *conf.m_Owner == ownerStructIdx) ||
                                             conf.m_Target.m_Name == ownerStructKey ||
                                             (unit.get() == ownerUnit && conf.m_Target.m_Name == ownerStructName);
                    if (k_SameOwner && Spelled(unitText, conf.m_DelegateSpan) == k_Renamed->m_Name)
                    {
                        sites.push_back({unitKey, unit->m_Source->m_Path, conf.m_DelegateSpan, &unitText});
                    }
                }
            }
        }
    }
    // Edition 3 (V12): renaming a constant includes references in
    // `Parameter::m_DefaultExpr` across functions and interface requirements.
    if (found.m_Kind == SymbolReference::Kind::Constant && !k_Renamed->m_Alias && analysis.m_Program)
    {
        const auto k_MatchesTargetConst = [&](const Unit& unit, const std::string& exprText, Span idSpan,
                                              const std::string& selfOwner) -> bool
        {
            const auto& unitKey = k_KeyOf(unit.m_Source->m_Path);
            bool sawRef = false;
            for (const auto& ref : analysis.m_Index.m_References)
            {
                if (k_KeyOf(ref.m_File) == unitKey && ref.m_Span.m_Start == idSpan.m_Start &&
                    ref.m_Span.m_End == idSpan.m_End)
                {
                    sawRef = true;
                    if (k_KeyOf(ref.m_Target) == k_TargetKey &&
                        ref.m_Declaration.m_Start == found.m_Declaration.m_Start &&
                        ref.m_Declaration.m_End == found.m_Declaration.m_End)
                    {
                        return true;
                    }
                }
            }
            if (sawRef)
            {
                return false;
            }
            const auto k_CheckUnit = [&](const Unit& u, const std::string& nm) -> std::optional<bool>
            {
                if (!u.m_Source)
                {
                    return std::nullopt;
                }
                for (const auto& c : u.m_Module.m_Constants)
                {
                    if (c.m_Name == nm)
                    {
                        const auto k_Decl = Describe(u, c).m_Declaration;
                        return k_KeyOf(u.m_Source->m_Path) == k_TargetKey &&
                               k_Decl.m_Start == found.m_Declaration.m_Start &&
                               k_Decl.m_End == found.m_Declaration.m_End;
                    }
                }
                return std::nullopt;
            };
            const Unit* targetUnit = &unit;
            std::string constName = exprText;
            std::string qualPath;
            const auto k_SepDot = constName.rfind('.');
            const auto k_SepCol = constName.rfind("::");
            if (k_SepCol != std::string::npos)
            {
                qualPath = constName.substr(0, k_SepCol);
                for (size_t pos = 0; (pos = qualPath.find("::", pos)) != std::string::npos; ++pos)
                {
                    qualPath.replace(pos, 2, ".");
                }
                constName = constName.substr(k_SepCol + 2);
                targetUnit = ExactUnit(*analysis.m_Program, unit, qualPath);
            }
            else if (k_SepDot != std::string::npos)
            {
                qualPath = constName.substr(0, k_SepDot);
                constName = constName.substr(k_SepDot + 1);
                targetUnit = ExactUnit(*analysis.m_Program, unit, qualPath);
            }
            if (!targetUnit || !targetUnit->m_Source)
            {
                if (!qualPath.empty())
                {
                    if (const auto k_Assoc = k_CheckUnit(unit, qualPath + "." + constName))
                    {
                        return *k_Assoc;
                    }
                    if (qualPath == "Self" && !selfOwner.empty())
                    {
                        if (const auto k_Self = k_CheckUnit(unit, selfOwner + "." + constName))
                        {
                            return *k_Self;
                        }
                    }
                    if (const auto k_OwnerDot = qualPath.rfind('.'); k_OwnerDot != std::string::npos)
                    {
                        const std::string k_ModPrefix = qualPath.substr(0, k_OwnerDot);
                        const std::string k_Owner = qualPath.substr(k_OwnerDot + 1);
                        if (const Unit* modUnit = ExactUnit(*analysis.m_Program, unit, k_ModPrefix))
                        {
                            if (const auto k_Res = k_CheckUnit(*modUnit, k_Owner + "." + constName))
                            {
                                return *k_Res;
                            }
                        }
                    }
                    else if (const auto k_Sym = unit.m_ImportedSymbols.find(qualPath);
                             k_Sym != unit.m_ImportedSymbols.end())
                    {
                        const auto& impUnit = *analysis.m_Program->m_Units.at(k_Sym->second.m_Unit);
                        if (const auto k_Res = k_CheckUnit(impUnit, k_Sym->second.m_Name + "." + constName))
                        {
                            return *k_Res;
                        }
                    }
                }
                return false;
            }
            if (const auto k_Local = k_CheckUnit(*targetUnit, constName))
            {
                return *k_Local;
            }
            if (targetUnit == &unit)
            {
                if (const auto k_Sym = unit.m_ImportedSymbols.find(constName);
                    k_Sym != unit.m_ImportedSymbols.end() &&
                    k_Sym->second.m_Kind == Unit::ImportedSymbol::Kind::Constant)
                {
                    const auto& impUnit = *analysis.m_Program->m_Units.at(k_Sym->second.m_Unit);
                    if (const auto k_Res = k_CheckUnit(impUnit, k_Sym->second.m_Name))
                    {
                        return *k_Res;
                    }
                }
            }
            return false;
        };
        const auto k_CollectDefaultConstRefs = [&](const Unit& unit, const Function& fn)
        {
            const auto& unitText = unit.m_Source->m_Text;
            const auto& unitKey = k_KeyOf(unit.m_Source->m_Path);
            const auto k_FnDot = fn.m_Name.rfind('.');
            const std::string k_SelfOwner = k_FnDot != std::string::npos ? fn.m_Name.substr(0, k_FnDot) : std::string();
            for (size_t p = 0; p < fn.m_Parameters.size(); ++p)
            {
                const auto& param = fn.m_Parameters[p];
                if (!param.m_HasDefault)
                {
                    continue;
                }
                bool shadowed = false;
                for (size_t prev = 0; prev < p; ++prev)
                {
                    if (fn.m_Parameters[prev].m_Name == k_Renamed->m_Name)
                    {
                        shadowed = true;
                        break;
                    }
                }
                if (param.m_DefaultExpr)
                {
                    std::vector<const Expr*> stack{param.m_DefaultExpr.get()};
                    while (!stack.empty())
                    {
                        const auto* e = stack.back();
                        stack.pop_back();
                        if (!e)
                        {
                            continue;
                        }
                        const bool k_Bare = e->m_Text == k_Renamed->m_Name;
                        const bool k_Qual = e->m_Text.ends_with("." + k_Renamed->m_Name) ||
                                            e->m_Text.ends_with("::" + k_Renamed->m_Name);
                        if (e->m_Kind == Expr::Kind::Name && (k_Qual || (k_Bare && !shadowed)) &&
                            e->m_Span.m_End > e->m_Span.m_Start &&
                            (param.m_DefaultSpan.m_End <= param.m_DefaultSpan.m_Start ||
                             (param.m_DefaultSpan.m_Start <= e->m_Span.m_Start &&
                              e->m_Span.m_End <= param.m_DefaultSpan.m_End)))
                        {
                            Span idSpan = e->m_Span;
                            if (k_Qual && idSpan.m_End - idSpan.m_Start >= k_Renamed->m_Name.size())
                            {
                                idSpan.m_Start = idSpan.m_End - k_Renamed->m_Name.size();
                            }
                            if (Spelled(unitText, idSpan) == k_Renamed->m_Name &&
                                k_MatchesTargetConst(unit, e->m_Text, idSpan, k_SelfOwner))
                            {
                                sites.push_back({unitKey, unit.m_Source->m_Path, idSpan, &unitText});
                            }
                        }
                        if (e->m_Count)
                        {
                            stack.push_back(e->m_Count.get());
                        }
                        if (e->m_UpdateBase)
                        {
                            stack.push_back(e->m_UpdateBase.Get());
                        }
                        for (const auto& arg : e->m_Args)
                        {
                            if (arg)
                            {
                                stack.push_back(arg.Get());
                            }
                        }
                    }
                }
                // `FunctionSignatures` constant-folds `param.m_DefaultExpr` in place
                // (e.g. `MAX_SCORE` -> `Literal(100)`), so also scan the raw
                // `param.m_DefaultSpan` source text for constant references.
                if (param.m_DefaultSpan.m_Start < param.m_DefaultSpan.m_End &&
                    param.m_DefaultSpan.m_End <= unitText.size())
                {
                    const size_t k_SpanEnd = param.m_DefaultSpan.m_End;
                    size_t scanPos = param.m_DefaultSpan.m_Start;
                    while (scanPos < k_SpanEnd)
                    {
                        const char k_Ch = unitText[scanPos];
                        if (k_Ch == '/' && scanPos + 1 < k_SpanEnd && unitText[scanPos + 1] == '/')
                        {
                            scanPos += 2;
                            while (scanPos < k_SpanEnd && unitText[scanPos] != '\n')
                            {
                                ++scanPos;
                            }
                            continue;
                        }
                        if (k_Ch == '/' && scanPos + 1 < k_SpanEnd && unitText[scanPos + 1] == '*')
                        {
                            scanPos += 2;
                            while (scanPos + 1 < k_SpanEnd &&
                                   !(unitText[scanPos] == '*' && unitText[scanPos + 1] == '/'))
                            {
                                ++scanPos;
                            }
                            scanPos = scanPos + 1 < k_SpanEnd ? scanPos + 2 : k_SpanEnd;
                            continue;
                        }
                        if (k_Ch == '"' || k_Ch == '\'')
                        {
                            const char k_Quote = k_Ch;
                            ++scanPos;
                            while (scanPos < k_SpanEnd && unitText[scanPos] != k_Quote)
                            {
                                if (unitText[scanPos] == '\\' && scanPos + 1 < k_SpanEnd)
                                {
                                    ++scanPos;
                                }
                                ++scanPos;
                            }
                            if (scanPos < k_SpanEnd)
                            {
                                ++scanPos;
                            }
                            continue;
                        }
                        if (k_Ch >= '0' && k_Ch <= '9')
                        {
                            while (scanPos < k_SpanEnd && Word(unitText[scanPos]))
                            {
                                ++scanPos;
                            }
                            continue;
                        }
                        if (!Word(k_Ch))
                        {
                            ++scanPos;
                            continue;
                        }
                        const size_t k_PathStart = scanPos;
                        size_t lastStart = scanPos;
                        size_t lastEnd = scanPos;
                        std::string fullPath;
                        while (scanPos < k_SpanEnd && Word(unitText[scanPos]))
                        {
                            ++scanPos;
                        }
                        lastEnd = scanPos;
                        fullPath.assign(unitText, lastStart, lastEnd - lastStart);
                        while (true)
                        {
                            size_t sepPos = scanPos;
                            while (sepPos < k_SpanEnd && Blank(unitText[sepPos]))
                            {
                                ++sepPos;
                            }
                            size_t sepLen = 0;
                            if (sepPos + 1 < k_SpanEnd && unitText[sepPos] == ':' && unitText[sepPos + 1] == ':')
                            {
                                sepLen = 2;
                            }
                            else if (sepPos < k_SpanEnd && unitText[sepPos] == '.' &&
                                     !(sepPos + 1 < k_SpanEnd && unitText[sepPos + 1] == '.'))
                            {
                                sepLen = 1;
                            }
                            else
                            {
                                break;
                            }
                            size_t nextWord = sepPos + sepLen;
                            while (nextWord < k_SpanEnd && Blank(unitText[nextWord]))
                            {
                                ++nextWord;
                            }
                            if (nextWord >= k_SpanEnd || !Word(unitText[nextWord]) ||
                                (unitText[nextWord] >= '0' && unitText[nextWord] <= '9'))
                            {
                                break;
                            }
                            const size_t k_SegStart = nextWord;
                            while (nextWord < k_SpanEnd && Word(unitText[nextWord]))
                            {
                                ++nextWord;
                            }
                            fullPath.append(sepLen == 2 ? "::" : ".");
                            fullPath.append(unitText, k_SegStart, nextWord - k_SegStart);
                            lastStart = k_SegStart;
                            lastEnd = nextWord;
                            scanPos = nextWord;
                        }
                        size_t afterPath = lastEnd;
                        while (afterPath < k_SpanEnd && Blank(unitText[afterPath]))
                        {
                            ++afterPath;
                        }
                        const bool k_IsFieldLabel = afterPath < k_SpanEnd && unitText[afterPath] == ':' &&
                                                    !(afterPath + 1 < k_SpanEnd && unitText[afterPath + 1] == ':');
                        const bool k_IsBare = lastStart == k_PathStart;
                        const Span k_IdSpan{lastStart, lastEnd};
                        if (!k_IsFieldLabel && (!k_IsBare || !shadowed) &&
                            Spelled(unitText, k_IdSpan) == k_Renamed->m_Name &&
                            k_MatchesTargetConst(unit, fullPath, k_IdSpan, k_SelfOwner))
                        {
                            sites.push_back({unitKey, unit.m_Source->m_Path, k_IdSpan, &unitText});
                        }
                    }
                }
            }
        };
        for (const auto& unit : analysis.m_Program->m_Units)
        {
            if (!unit->m_Source)
            {
                continue;
            }
            for (const auto& fn : unit->m_Module.m_Functions)
            {
                k_CollectDefaultConstRefs(*unit, fn);
            }
            for (const auto& iface : unit->m_Module.m_Interfaces)
            {
                for (const auto& req : iface.m_Requirements)
                {
                    k_CollectDefaultConstRefs(*unit, req);
                }
            }
        }
    }
    const auto k_OwnKey = document.m_Key;
    std::erase_if(sites,
                  [&](const Site& site)
                  {
                      // Alias: its binding + uses in this file. Declaration: every site spelled
                      // like it (alias spellings keep their alias). Exclude synthesized
                      // call-site default argument expansions (V12).
                      return (k_Renamed->m_Alias && site.m_Key != k_OwnKey) ||
                             Spelled(*site.m_Text, site.m_Span) != k_Renamed->m_Name ||
                             synthesizedDefaultSpans.contains({site.m_Key, site.m_Span.m_Start, site.m_Span.m_End});
                  });
    std::sort(sites.begin(), sites.end(),
              [](const Site& a, const Site& b)
              {
                  return std::tie(a.m_Key, a.m_Span.m_Start, a.m_Span.m_End) <
                         std::tie(b.m_Key, b.m_Span.m_Start, b.m_Span.m_End);
              });
    sites.erase(std::unique(sites.begin(), sites.end(),
                            [](const Site& a, const Site& b)
                            {
                                return a.m_Key == b.m_Key && a.m_Span.m_Start == b.m_Span.m_Start &&
                                       a.m_Span.m_End == b.m_Span.m_End;
                            }),
                sites.end());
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
        { // methods `fn T.m` included; closures share their enclosing item's scope
            if (!function.m_Closure)
            {
                starts.push_back(function.m_Span.m_Start);
            }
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
    const auto k_Identity = DeclarationIdentity(k_TargetKey, found.m_Declaration);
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
    const auto k_QualifiedSite = [&](const std::string& text, Span span)
    {
        const auto& scan = k_ScanOf(text);
        // A truncated scan reads past-cut comments as code (is1-c3 review): not
        // qualified, so the site counts as a collision and the rename refuses.
        return !scan.m_Truncated && Qualified(text, scan, span);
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
    return RenameEdits(
        sites,
        [&](const Site& site)
        {
            std::string newText = name;
            const auto k_IsShorthand = [&]() -> bool
            {
                if (shorthandSpans.contains({site.m_Key, site.m_Span.m_Start, site.m_Span.m_End}))
                {
                    return true;
                }
                if (programUnitKeys.contains(site.m_Key) || !site.m_Text)
                {
                    return false;
                }
                const auto& text = *site.m_Text;
                const auto& scan = k_ScanOf(text);
                size_t before = site.m_Span.m_Start;
                SkipTriviaBack(text, scan, before);
                size_t after = site.m_Span.m_End;
                SkipTriviaForward(text, scan, after, text.size());
                if (before == 0 || after >= text.size() || (text[before - 1] != '{' && text[before - 1] != ',') ||
                    (text[after] != ',' && text[after] != '}'))
                {
                    return false;
                }
                // Locate the enclosing `{` and check it opens a struct/value initializer.
                int depth = 0;
                size_t open = std::string::npos;
                for (size_t pos = before; pos > 0;)
                {
                    if (SkipTokenBack(scan, pos))
                    {
                        continue;
                    }
                    const char k_Ch = text[pos - 1];
                    --pos;
                    if (k_Ch == '}')
                    {
                        ++depth;
                    }
                    else if (k_Ch == '{')
                    {
                        if (depth == 0)
                        {
                            open = pos;
                            break;
                        }
                        --depth;
                    }
                }
                if (open == std::string::npos)
                {
                    return false;
                }
                size_t prev = open;
                SkipTriviaBack(text, scan, prev);
                if (prev == 0)
                {
                    return false;
                }
                const char k_Prev = text[prev - 1];
                if (k_Prev == '>' && prev >= 2 && text[prev - 2] == '=')
                {
                    return false;
                }
                if (k_Prev == ')')
                {
                    return false;
                }
                if (k_Prev == '=' || k_Prev == '(' || k_Prev == ',' || k_Prev == '[')
                {
                    return true;
                }
                const auto k_IsHeaderKeyword = [](std::string_view kw)
                {
                    return kw == "fn" || kw == "if" || kw == "else" || kw == "while" || kw == "for" || kw == "match" ||
                           kw == "struct" || kw == "enum" || kw == "interface" || kw == "unsafe" || kw == "loop" ||
                           kw == "defer";
                };
                // Reject control/declaration headers such as `fn f(): Ret { K }` or `if cond { K }`.
                size_t hdrStart = prev;
                int parenDepth = 0;
                while (hdrStart > 0)
                {
                    if (SkipTokenBack(scan, hdrStart))
                    {
                        continue;
                    }
                    const char k_H = text[hdrStart - 1];
                    if (k_H == ')')
                    {
                        ++parenDepth;
                    }
                    else if (k_H == '(')
                    {
                        if (parenDepth == 0)
                        {
                            break;
                        }
                        --parenDepth;
                    }
                    else if (parenDepth == 0)
                    {
                        if (k_H == ';' || k_H == '{' || k_H == '}' || k_H == ',' || k_H == '[')
                        {
                            break;
                        }
                        if (k_H == '>')
                        {
                            if (hdrStart >= 2 && text[hdrStart - 2] == '=')
                            {
                                break;
                            }
                        }
                        else if (k_H == '=')
                        {
                            const bool k_CompoundBefore =
                                hdrStart >= 2 && (text[hdrStart - 2] == '=' || text[hdrStart - 2] == '!' ||
                                                  text[hdrStart - 2] == '<' || text[hdrStart - 2] == '>');
                            const bool k_CompoundAfter =
                                hdrStart < prev && (text[hdrStart] == '=' || text[hdrStart] == '>');
                            if (!k_CompoundBefore && !k_CompoundAfter)
                            {
                                break;
                            }
                        }
                    }
                    --hdrStart;
                }
                size_t scanWord = hdrStart;
                while (scanWord < prev)
                {
                    SkipTriviaForward(text, scan, scanWord, prev);
                    size_t scanEnd = scanWord;
                    while (scanEnd < prev && Word(text[scanEnd]))
                    {
                        ++scanEnd;
                    }
                    if (scanEnd == scanWord)
                    {
                        break;
                    }
                    const std::string_view k_First(text.data() + scanWord, scanEnd - scanWord);
                    if (k_IsHeaderKeyword(k_First))
                    {
                        return false;
                    }
                    if (k_First == "pub")
                    {
                        // Consume balanced visibility arguments such as `pub(pkg)`
                        // or `pub(in a::b)` before checking the next keyword (CR-258).
                        scanWord = scanEnd;
                        SkipTriviaForward(text, scan, scanWord, prev);
                        if (scanWord < prev && text[scanWord] == '(')
                        {
                            int visDepth = 1;
                            ++scanWord;
                            while (scanWord < prev && visDepth > 0)
                            {
                                SkipTriviaForward(text, scan, scanWord, prev);
                                if (scanWord >= prev)
                                {
                                    break;
                                }
                                if (!scan.m_Truncated)
                                {
                                    if (const auto* tok = TokenFrom(scan, scanWord);
                                        tok && tok->m_Kind == ScanToken::Kind::String &&
                                        scanWord >= tok->m_Span.m_Start && scanWord < tok->m_Span.m_End)
                                    {
                                        scanWord = std::min(tok->m_Span.m_End, prev);
                                        continue;
                                    }
                                }
                                if (text[scanWord] == '(')
                                {
                                    ++visDepth;
                                }
                                else if (text[scanWord] == ')')
                                {
                                    --visDepth;
                                }
                                ++scanWord;
                            }
                            if (visDepth != 0)
                            {
                                return false;
                            }
                        }
                        continue;
                    }
                    if (k_First == "async" || k_First == "mut" || k_First == "move")
                    {
                        scanWord = scanEnd;
                        continue;
                    }
                    break;
                }
                if (k_Prev == '>')
                {
                    return true;
                }
                size_t wStart = prev;
                while (wStart > 0 && Word(text[wStart - 1]))
                {
                    --wStart;
                }
                if (wStart == prev)
                {
                    return false;
                }
                const std::string_view k_Kw(text.data() + wStart, prev - wStart);
                return !k_IsHeaderKeyword(k_Kw);
            };
            if (k_IsShorthand())
            {
                if (found.m_Kind == SymbolReference::Kind::Local || found.m_Kind == SymbolReference::Kind::Constant)
                {
                    newText = k_Renamed->m_Name + ": " + name;
                }
                else if (found.m_Kind == SymbolReference::Kind::Field)
                {
                    newText = name + ": " + k_Renamed->m_Name;
                }
            }
            return newText;
        });
}

auto Server::RenameEdits(const std::vector<Site>& sites, const std::function<std::string(const Site&)>& replacement)
    -> Json
{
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
        edits.Push(Json::Object()
                       .Set("range", lines->Range(site.m_Span, m_Utf8))
                       .Set("newText", Json::String(replacement(site))));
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
