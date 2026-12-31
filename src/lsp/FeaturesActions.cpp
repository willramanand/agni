// textDocument/codeAction (history.md#editor-tooling-r3 R3c.6, D215, D253):
// quick fixes computed in the server from the document's own analysis (its
// diagnostics, syntax tree and resolution index) plus the workspace index; the
// client's `context.diagnostics` are never read (Security).
//   - E0310 fill the missing enum match arms;
//   - E0100 import the pub symbol, one action per workspace candidate;
//   - E0104 `let` -> `var` on the binding the immutable place names;
//   - E0212 source contract choices for ambiguous returned borrows;
//   - reviewed edits from the compiler, including consuming arguments;
//   - E0301 `discard` an unhandled Result statement, or propagate with `try` in
//   a `fails` fn;
//   - E0111 make the private declaration `pub` (only inside the workspace roots
//   / open files);
//   - E0108 `return` stub, E0101 start rename, E0110 import the module;
//   - E0102 numeric `as` (D278), `ok(...)`/`err(...)` Result wrap,
//   `&`/`&mut`/`*` ref/deref;
//   - E0412 `fn` / `type` / `const` requirement stubs on list and statement
//   conformances;
//   - E0830 / E0601 wrap enclosing statement in `unsafe { ... }`;
//   - E0311 remove the unreachable / duplicate arm, E0006 close the block
//   comment at EOF (D346);
//   - lint & doc warnings: W0920 range `for`, W0921 redundant cast, W0922
//   unused import,
//     W0701 `///` -> `//`, W0703 / W0707 / E0702 remove the tag (D377).
#include <algorithm>
#include <cstddef>
#include <filesystem>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "diagnostics/Diagnostic.hpp"
#include "ImportInsertion.hpp"
#include "lsp/ActionsInternal.hpp"
#include "lsp/ActionsRefactor.hpp"
#include "lsp/Documents.hpp"
#include "lsp/Positions.hpp"
#include "lsp/ReviewedEdit.hpp"
#include "lsp/Server.hpp"
#include "lsp/TextScan.hpp"
#include "model/Program.hpp"
#include "model/Unit.hpp"
#include "protocol/Json.hpp"
#include "source/PackageSpelling.hpp"
#include "source/Span.hpp"

namespace Agni::Lsp
{
using Agni::Protocol::Json;

auto ImportModulePath(const std::string& module, bool packageEntry) -> std::optional<std::string>
{
    auto path = DisplayName(module);
    // A package this plan can only spell by an internal label is not importable.
    if (path.find_first_of("#@") != std::string::npos)
    {
        return std::nullopt;
    }
    // Another package's entry module is imported by the package name alone.
    if (const auto k_Last = path.rfind("::"); packageEntry && k_Last != std::string::npos)
    {
        path.erase(k_Last);
    }
    return path;
}

auto FindImportInsertion(const std::string& text, const std::vector<std::pair<std::string, Span>>& imports)
    -> ImportInsertion
{
    size_t last = 0;
    for (const auto& [k_Path, k_Where] : imports)
    {
        (void)k_Path;
        last = std::max(last, k_Where.m_End);
    }
    return ImportPosition(text, last);
}

auto Server::CodeActions(Document& document, const Json& params) -> Json
{
    auto* analysis = Current(document);
    // A syntax error (E0006) leaves no program: its text-only fixes still apply.
    if (!analysis || !analysis->m_Source)
    {
        return Json::Array();
    }
    const auto& source = *analysis->m_Source;
    const auto& text = source.m_Text;
    const LineIndex k_Lines(text);
    const auto* range = params.Get("range");
    const auto k_From = k_Lines.Offset(range->Get("start"), m_Utf8);
    const auto k_To = k_Lines.Offset(range->Get("end"), m_Utf8);
    auto actions = Json::Array();
    if (!k_From || !k_To || *k_To < *k_From)
    {
        return actions;
    }
    std::vector<std::string> onlyKinds;
    if (const auto* context = params.Get("context"); context && context->IsObject())
    {
        if (const auto* only = context->Get("only"); only && only->IsArray())
        {
            for (const auto& entry : only->Items())
            {
                if (entry.IsString() && !entry.Text().empty())
                {
                    onlyKinds.push_back(entry.Text());
                }
            }
        }
    }
    const bool k_WantQuickFix = CodeActionKindAllowed(onlyKinds, "quickfix");
    std::optional<TextScan> scan; // lazily, once per request
    const Unit* root = nullptr;
    if (analysis->m_Program)
    {
        for (const auto& unit : analysis->m_Program->m_Units)
        {
            if (unit->m_Source->m_Path == source.m_Path)
            {
                root = unit.get();
            }
        }
    }
    // One single-file edit: open documents carry their version (as rename does).
    const auto k_Action = [&](std::string title, const std::string& path, const std::string& fileText,
                              std::vector<std::pair<Span, std::string>> edits, bool preferred)
    {
        const auto k_Key = PathKey(Fs::path(path));
        auto uri = PathUri(Fs::path(path));
        Json version;
        if (const auto k_Open = m_Documents.find(k_Key); k_Open != m_Documents.end())
        {
            uri = k_Open->second.m_Uri;
            version = Json::Number(k_Open->second.m_Version);
        }
        const LineIndex k_FileLines(fileText);
        auto list = Json::Array();
        for (auto& [span, replacement] : edits)
        {
            list.Push(Json::Object()
                          .Set("range", k_FileLines.Range(span, m_Utf8))
                          .Set("newText", Json::String(std::move(replacement))));
        }
        // A client without workspaceEdit.documentChanges gets the unversioned
        // `changes` map (uri -> edits), as rename answers (D346, D355).
        Json edit;
        if (m_DocumentChanges)
        {
            auto change =
                Json::Object()
                    .Set("textDocument",
                         Json::Object().Set("uri", Json::String(std::move(uri))).Set("version", std::move(version)))
                    .Set("edits", std::move(list));
            edit = Json::Object().Set("documentChanges", Json::Array().Push(std::move(change)));
        }
        else
        {
            edit = Json::Object().Set("changes", Json::Object().Set(std::move(uri), std::move(list)));
        }
        auto item = Json::Object()
                        .Set("title", Json::String(std::move(title)))
                        .Set("kind", Json::String("quickfix"))
                        .Set("edit", std::move(edit));
        if (preferred)
        {
            item.Set("isPreferred", Json::Boolean(true));
        }
        actions.Push(std::move(item));
    };
    // A quick fix that is a client command (no edit).
    const auto k_ActionCommand = [&](std::string title, std::string command)
    {
        actions.Push(Json::Object()
                         .Set("title", Json::String(title))
                         .Set("kind", Json::String("quickfix"))
                         .Set("command", Json::Object()
                                             .Set("title", Json::String(std::move(title)))
                                             .Set("command", Json::String(std::move(command)))));
    };
    const ActionSink k_Sink{
        k_Action,
        k_ActionCommand,
        [&]
        {
            return CurrentWorkspace();
        },
        [&](const std::string& key, const std::string& unitText)
        {
            if (!Editable(key))
            {
                return false;
            }
            if (const auto k_Open = m_Documents.find(key);
                k_Open != m_Documents.end() && (k_Open->second.m_Text != unitText || !k_Open->second.m_Refused.empty()))
            {
                return false;
            }
            return true;
        },
        [&](size_t offset)
        {
            return ResolveAt(*analysis, offset);
        },
    };
    ReviewedEdits reviewed(source.m_Path, document.m_Text);
    if (k_WantQuickFix)
    {
        for (const auto& diagnostic : source.m_Diagnostics)
        {
            if (diagnostic.m_Location && PathKey(diagnostic.m_Location->m_File) != PathKey(source.m_Path))
            {
                continue; // another module's error: its own document offers the fix
            }
            const auto k_Span = diagnostic.m_Span;
            if (k_Span.m_End < *k_From || k_Span.m_Start > *k_To || k_Span.m_End > text.size())
            {
                continue;
            }
            const ReviewedFix* facade = nullptr;
            if (diagnostic.m_Facts && !diagnostic.m_Facts->m_Reviews.empty())
            {
                for (const auto& fix : diagnostic.m_Facts->m_Reviews)
                {
                    if (reviewed.Matches(fix))
                    {
                        k_Action(fix.m_Title, fix.m_File, text, fix.m_Edits, false);
                        if (diagnostic.m_Code == "E0100")
                        {
                            facade = &fix;
                        }
                    }
                }
                if (!facade)
                {
                    continue;
                }
            }
            EmitDiagnosticQuickFix(k_Sink, *analysis, document, root, diagnostic, facade, scan);
            if (m_Interrupted)
            {
                return {};
            }
        }
        EmitWarningActions(k_Sink, *analysis, *k_From, *k_To);
        if (m_Interrupted)
        {
            return {};
        }
    }
    if (root)
    {
        if (k_WantQuickFix)
        {
            EmitReceiverViewActions(k_Sink, *analysis, *root, *k_From, *k_To);
        }
        EmitEnterpriseRefactorActions(document, *analysis, *k_From, *k_To, onlyKinds, actions);
    }
    return actions;
}

} // namespace Agni::Lsp
