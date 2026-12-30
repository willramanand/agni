#include "lsp/ActionsInternal.hpp"

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <filesystem>
#include <optional>
#include <ranges>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "analysis/ResolutionIndex.hpp"
#include "DiagnosticRules.hpp"
#include "diagnostics/Diagnostic.hpp"
#include "lsp/Documents.hpp"
#include "lsp/Positions.hpp"
#include "lsp/ReviewedEdit.hpp"
#include "lsp/Server.hpp"
#include "lsp/TextScan.hpp"
#include "lsp/Workspace.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Display.hpp"
#include "model/Interface.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "sema/NameLookup.hpp"
#include "source/PackageSpelling.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"

namespace Agni::Lsp
{

void EmitDiagnosticQuickFix(const ActionSink& sink, const Analysis& analysis, const Document& document,
                            const Unit* root, const Diagnostic& diagnostic, const ReviewedFix* facade,
                            std::optional<TextScan>& scan)
{
    const auto& source = *analysis.m_Source;
    const auto& text = source.m_Text;
    const auto k_Span = diagnostic.m_Span;

    if (diagnostic.m_Code == "E0310" && root)
    {
        const Expr* match = nullptr;
        for (const auto& function : root->m_Module.m_Functions)
        {
            match = MatchAt(function.m_Body.Get(), k_Span);
            if (match)
            {
                break;
            }
        }
        if (!match || match->m_Args.empty() || match->m_Arms.empty())
        {
            return;
        }
        const auto& scrutinee = match->m_Args[0]->m_Type;
        const auto& type = scrutinee.Reference() && scrutinee.m_Element ? *scrutinee.m_Element : scrutinee;
        if (!analysis.m_Program || !analysis.m_Program->m_Enumerations)
        {
            return;
        }
        const auto k_Found = analysis.m_Program->m_Enumerations->find(type.m_Name);
        if (type.m_Form == Type::Form::Result || k_Found == analysis.m_Program->m_Enumerations->end())
        {
            return;
        }
        std::set<std::string> covered;
        bool wildcard = false;
        for (const auto& arm : match->m_Arms)
        {
            wildcard = wildcard || arm->m_Wildcard;
            covered.insert(arm->m_Variant);
        }
        // A value match needs a value per arm: copy a binding-free arm's
        // expression.
        std::string value;
        if (!match->m_StatementMatch)
        {
            for (const auto& arm : match->m_Arms)
            {
                if (arm->m_Wildcard || !arm->m_Bindings.empty() || !arm->m_Expr || arm->m_Span.m_End > text.size())
                {
                    continue;
                }
                const auto k_ArmText = text.substr(arm->m_Span.m_Start, arm->m_Span.m_End - arm->m_Span.m_Start);
                const auto k_Arrow = k_ArmText.find("=>");
                if (k_Arrow != std::string::npos)
                {
                    auto rest = Trimmed(k_ArmText.substr(k_Arrow + 2));
                    if (rest.ends_with(','))
                    {
                        rest.pop_back();
                    }
                    value = Trimmed(rest);
                }
                break;
            }
            if (value.empty())
            {
                return;
            }
        }
        if (wildcard)
        {
            return;
        }
        const auto& last = *match->m_Arms.back();
        const auto k_Indent = LineIndent(text, last.m_Span.m_Start);
        std::string inserted;
        size_t missing = 0;
        bool unhandled = false;
        for (const auto& variant : k_Found->second->m_Variants)
        {
            if (covered.contains('.' + variant.m_Name))
            {
                continue;
            }
            ++missing;
            // c-debt-batch5: an owned scrutinee's result-bearing payload field
            // cannot be omitted (E0301), so the arm binds it and discards it
            // explicitly.
            std::vector<std::string> results;
            if (!scrutinee.Reference())
            {
                for (const auto& field : variant.m_Fields)
                {
                    if (field.m_Type.ContainsResult())
                    {
                        results.push_back(field.m_Name);
                    }
                }
            }
            inserted += '\n' + k_Indent + '.' + variant.m_Name;
            for (size_t i = 0; i < results.size(); ++i)
            {
                inserted += (i ? ", " : " { ") + results[i];
            }
            inserted += results.empty() ? " => " : " } => ";
            if (!match->m_StatementMatch)
            {
                unhandled = unhandled || !results.empty();
                inserted += value + ',';
                continue;
            }
            std::string body;
            for (const auto& name : results)
            {
                body += " discard " + name + ";";
            }
            inserted += body.empty() ? std::string("{}") : "{" + body + " }";
        }
        // A value arm has no statement to discard the payload in: offer nothing
        // rather than an edit that is E0301.
        if (!missing || unhandled)
        {
            return;
        }
        sink.m_Emit(missing == 1 ? "Add the missing match arm" : "Add the missing match arms", source.m_Path, text,
                    {{Span{last.m_Span.m_End, last.m_Span.m_End}, std::move(inserted)}}, true);
    }
    else if (diagnostic.m_Code == "E0100")
    {
        // The standard facade is a suggestion. A workspace declaration
        // with the same name is still a valid alternative.
        if (!root || !diagnostic.m_Facts || !PlainIdentifier(diagnostic.m_Facts->m_Place) ||
            !CanImportName(*root, diagnostic.m_Facts->m_Place) || source.m_Text != document.m_Text)
        {
            return;
        }
        const auto& name = diagnostic.m_Facts->m_Place;
        const auto k_Index = sink.m_Workspace();
        if (!k_Index)
        {
            return;
        }
        std::set<std::string> paths;
        const auto k_Place = FindImportInsertion(text, analysis.m_Imports);
        if (k_Place.m_Top || k_Place.m_At > k_Span.m_Start)
        {
            return;
        }
        std::set<std::string> imported;
        for (const auto& [k_Path, k_Where] : analysis.m_Imports)
        {
            (void)k_Where;
            // The parser stores dotted paths, including aliased imports.
            imported.insert(DisplayName(k_Path));
        }
        for (const auto& symbol : k_Index->m_Symbols)
        {
            if (symbol.m_Name != name || !symbol.m_PublicSymbol || symbol.m_Module.empty() ||
                symbol.m_Module == root->m_Module.m_Name || !ImportCandidate(*diagnostic.m_Facts, symbol.m_Kind))
            {
                continue;
            }
            const auto k_Path = ImportModulePath(symbol.m_Module, symbol.m_PackageEntry);
            if (!k_Path)
            {
                continue;
            }
            const auto k_Item = *k_Path + "::" + name;
            if ((facade && facade->m_Edits.front().second == k_Place.Line("import " + k_Item + ';')) ||
                imported.contains(k_Item))
            {
                continue;
            }
            paths.insert(k_Item);
            if (paths.size() + (facade ? 1 : 0) >= k_MaxImportCandidates)
            {
                break;
            }
        }
        for (const auto& path : paths)
        {
            sink.m_Emit("Import " + path, source.m_Path, text,
                        {{Span{k_Place.m_At, k_Place.m_At}, k_Place.Line("import " + path + ';')}},
                        !facade && paths.size() == 1);
        }
    }
    else if (root && diagnostic.m_Facts &&
             (diagnostic.m_Facts->m_Rule == DiagnosticRules::k_MissingUnsafe.m_Name ||
              diagnostic.m_Facts->m_Rule == DiagnosticRules::k_MissingStorageUnsafe.m_Name) &&
             source.m_Text == document.m_Text)
    {
        const auto k_Found = FindStmtInModule(root->m_Module, k_Span, text);
        if (!k_Found || !k_Found->m_Stmt || !k_Found->m_Function || k_Found->m_Function->m_ExpressionBody ||
            k_Found->m_InUnsafe || UnsafeWrapHidesBinding(*k_Found, analysis.m_Layout.m_Tokens))
        {
            return;
        }
        const auto k_StmtSpan = k_Found->m_Stmt->m_Span;
        if (k_StmtSpan.m_Start >= k_StmtSpan.m_End || k_StmtSpan.m_End > text.size())
        {
            return;
        }
        const std::string_view k_StmtView(text.data() + k_StmtSpan.m_Start, k_StmtSpan.m_End - k_StmtSpan.m_Start);
        if (k_StmtView.starts_with("unsafe") && k_StmtView.size() > 6 && !ActionIdentifierChar(k_StmtView[6]))
        {
            return;
        }
        auto before = k_StmtSpan.m_Start;
        while (before > 0 && std::isspace(static_cast<unsigned char>(text[before - 1])))
        {
            --before;
        }
        if (before > 0 && text[before - 1] == '{' && KeywordBefore(text, before - 1, "unsafe"))
        {
            return;
        }
        sink.m_Emit("Wrap statement in 'unsafe { ... }'", source.m_Path, text, UnsafeWrapEdits(text, k_StmtSpan),
                    false);
    }
    else if (diagnostic.m_Facts && root && diagnostic.m_Facts->m_Rule == DiagnosticRules::k_AmbiguousFunction.m_Name)
    {
        for (const auto& function : root->m_Module.m_Functions)
        {
            if (function.m_Span.m_Start != k_Span.m_Start || function.m_Span.m_End != k_Span.m_End ||
                !function.m_Body || function.m_Closure || function.m_PartialBody ||
                function.m_Body->m_Span.m_Start > text.size())
            {
                continue;
            }
            // Comments before `{` are skipped, so the edit lands after the
            // signature (c-debt-batch1); one scan per request, floored at the
            // function (c-debt-batch2).
            if (!scan)
            {
                scan = ScanText(text);
            }
            if (scan->m_Truncated)
            {
                break;
            }
            const auto k_At = scan->CodeEndBefore(text, function.m_Body->m_Span.m_Start, function.m_Span.m_Start);
            // A candidate alone gives no evidence of a return path.
            // Offer the complete set of direct inputs as one reviewed choice.
            std::set<size_t> direct;
            for (const auto& origin : diagnostic.m_Facts->m_Origin)
            {
                if (origin.m_Role == "direct-input")
                {
                    direct.insert(origin.m_Location.m_Bytes.m_Start);
                }
            }
            std::string list;
            size_t listed = 0;
            for (const auto& parameter : function.m_Parameters)
            {
                if (!parameter.m_Type.ContainsBorrow() || !PlainIdentifier(parameter.m_Name))
                {
                    continue;
                }
                if (direct.contains(parameter.m_Span.m_Start))
                {
                    list += (list.empty() ? "" : ", ") + parameter.m_Name;
                    ++listed;
                }
            }
            if (!direct.empty() && listed == direct.size())
            {
                sink.m_Emit("Return a borrow from '" + list + "'", source.m_Path, text,
                            {{Span{k_At, k_At}, " from " + list}}, false);
            }
            break;
        }
    }
    else if (diagnostic.m_Code == "E0104")
    {
        const auto k_Found = sink.m_ResolveAt(k_Span.m_Start);
        if (!k_Found || k_Found->m_Kind != SymbolReference::Kind::Local ||
            PathKey(Fs::path(k_Found->m_Target)) != PathKey(source.m_Path) ||
            k_Found->m_Declaration.m_Start > text.size())
        {
            return;
        }
        auto at = k_Found->m_Declaration.m_Start;
        while (at > 0 && std::isspace(static_cast<unsigned char>(text[at - 1])))
        {
            --at;
        }
        if (at < 3 || text.compare(at - 3, 3, "let") != 0 || (at > 3 && ActionIdentifierChar(text[at - 4])))
        {
            return;
        }
        // `if let` / `while let` bind patterns, not `let` statements.
        if (KeywordBefore(text, at - 3, "if") || KeywordBefore(text, at - 3, "while"))
        {
            return;
        }
        sink.m_Emit("Make '" +
                        text.substr(k_Found->m_Declaration.m_Start,
                                    k_Found->m_Declaration.m_End - k_Found->m_Declaration.m_Start) +
                        "' mutable (var)",
                    source.m_Path, text, {{Span{at - 3, at}, "var"}}, true);
    }
    else if (diagnostic.m_Code == "E0108" && root)
    {
        // D278: a `return` stub of the result type's zero value before the body's
        // `}`; types with no obvious zero get no action.
        for (const auto& function : root->m_Module.m_Functions)
        {
            if (function.m_Span.m_Start != k_Span.m_Start || function.m_Span.m_End != k_Span.m_End || !function.m_Body)
            {
                continue;
            }
            const auto& result = function.m_Result;
            std::string value;
            if (result.m_Form == Type::Form::Optional)
            {
                value = "null";
            }
            else if (result.m_Form == Type::Form::Named && result.Integer())
            {
                value = "0";
            }
            else if (result.m_Form == Type::Form::Named && result.Floating())
            {
                value = "0.0";
            }
            else if (result.m_Form == Type::Form::Named && result.m_Name == "bool")
            {
                value = "false";
            }
            auto close = std::min(function.m_Body->m_Span.m_End, text.size());
            while (close > 0 && std::isspace(static_cast<unsigned char>(text[close - 1])))
            {
                --close;
            }
            if (value.empty() || close == 0 || text[close - 1] != '}')
            {
                break;
            }
            --close; // the `}`
            auto line = close;
            while (line > 0 && (text[line - 1] == ' ' || text[line - 1] == '\t'))
            {
                --line;
            }
            const bool k_OwnLine = line == 0 || text[line - 1] == '\n';
            const auto k_Stub = "return " + value + ";";
            if (k_OwnLine)
            {
                sink.m_Emit("Add a 'return " + value + ";' stub", source.m_Path, text,
                            {{Span{line, line}, LineIndent(text, close) + "    " + k_Stub + "\n"}}, true);
            }
            else
            {
                sink.m_Emit("Add a 'return " + value + ";' stub", source.m_Path, text,
                            {{Span{close, close}, k_Stub + " "}}, true);
            }
            break;
        }
    }
    else if (diagnostic.m_Code == "E0101" && std::get_if<DuplicateBinding>(diagnostic.m_Subject.get()))
    {
        // D278: the fix is a choice of name, so the action starts the editor's
        // rename on the binding (`editor.action.rename`, a client command; no
        // `executeCommand` here, D265).
        sink.m_EmitCommand("Rename the duplicate name", "editor.action.rename");
    }
    else if (diagnostic.m_Code == "E0110")
    {
        // D278: import the module the workspace knows under the written path.
        const auto* missing = std::get_if<MissingModule>(diagnostic.m_Subject.get());
        if (!missing || missing->m_Path.empty() || !root)
        {
            return;
        }
        const auto k_Index = sink.m_Workspace();
        if (!k_Index)
        {
            return;
        }
        const auto k_Written = DisplayName(missing->m_Path);
        std::set<std::string> paths;
        for (const auto& symbol : k_Index->m_Symbols)
        {
            if (symbol.m_Module.empty() || symbol.m_Module == root->m_Module.m_Name)
            {
                continue;
            }
            const auto k_Path = ImportModulePath(symbol.m_Module, symbol.m_PackageEntry);
            if (k_Path && *k_Path == k_Written)
            {
                paths.insert(*k_Path);
            }
        }
        const auto k_Place = FindImportInsertion(text, analysis.m_Imports);
        for (const auto& path : paths)
        {
            sink.m_Emit("Import " + path, source.m_Path, text,
                        {{Span{k_Place.m_At, k_Place.m_At}, k_Place.Line("import " + path + ';')}}, paths.size() == 1);
        }
    }
    else if (diagnostic.m_Code == "E0311" && k_Span.m_Start < k_Span.m_End)
    {
        // The arm span runs to its trailing comma; an arm alone on its line(s)
        // takes the whole lines with it.
        auto start = k_Span.m_Start;
        auto end = k_Span.m_End;
        while (end < text.size() && (text[end] == ' ' || text[end] == '\t'))
        {
            ++end;
        }
        auto lineStart = start;
        while (lineStart > 0 && (text[lineStart - 1] == ' ' || text[lineStart - 1] == '\t'))
        {
            --lineStart;
        }
        const bool k_OwnLineBefore = lineStart == 0 || text[lineStart - 1] == '\n';
        size_t lineAfter = end;
        // A trailing block comment closed on the same line (`.a => 1, /* why */`)
        // belongs to the arm's line too; one spanning lines stays.
        while (k_OwnLineBefore && text.compare(lineAfter, 2, "/*") == 0)
        {
            const auto k_Close = text.find("*/", lineAfter + 2);
            if (k_Close == std::string::npos || text.find_first_of("\r\n", lineAfter) < k_Close)
            {
                break;
            }
            lineAfter = k_Close + 2;
            while (lineAfter < text.size() && (text[lineAfter] == ' ' || text[lineAfter] == '\t'))
            {
                ++lineAfter;
            }
        }
        // A trailing line comment (`.a => 1, // why`) belongs to the arm's line.
        if (k_OwnLineBefore && text.compare(lineAfter, 2, "//") == 0)
        {
            while (lineAfter < text.size() && text[lineAfter] != '\n' && text[lineAfter] != '\r')
            {
                ++lineAfter;
            }
        }
        if (lineAfter < text.size() && text[lineAfter] == '\r')
        {
            ++lineAfter;
        }
        const bool k_OwnLineAfter = lineAfter >= text.size() || text[lineAfter] == '\n';
        if (k_OwnLineBefore && k_OwnLineAfter)
        {
            const std::string_view k_Indent(text.data() + lineStart, start - lineStart);
            start = lineStart;
            end = std::min(text.size(), lineAfter + 1);
            // `//` comment lines right above the arm (no blank line between)
            // describe it: they go too (D356). Only lines at the arm's own indent
            // that are not code: a commented-out arm (`// .b => 2,`) or a
            // less-indented note stays (D359).
            while (start > 0)
            {
                const size_t k_Newline = start - 1;
                size_t begin = k_Newline;
                while (begin > 0 && text[begin - 1] != '\n')
                {
                    --begin;
                }
                size_t first = begin;
                while (first < k_Newline && (text[first] == ' ' || text[first] == '\t'))
                {
                    ++first;
                }
                // c-debt-batch1: a one-line `/* note */` (the whole line) counts too.
                std::string_view content(text.data() + first, k_Newline - first);
                while (!content.empty() && (content.back() == '\r' || content.back() == ' ' || content.back() == '\t'))
                {
                    content.remove_suffix(1);
                }
                const bool k_BlockLine = content.size() >= 4 && content.starts_with("/*") && content.ends_with("*/") &&
                                         content.find("*/") == content.size() - 2;
                if ((!content.starts_with("//") && !k_BlockLine) ||
                    std::string_view(text.data() + begin, first - begin) != k_Indent ||
                    content.find("=>") != std::string_view::npos)
                {
                    break;
                }
                start = begin;
            }
        }
        else if (k_OwnLineAfter)
        {
            // The last arm on a line shared with another arm: the spacing before it
            // goes, so no trailing whitespace is left (D356).
            start = lineStart;
        }
        sink.m_Emit("Remove the unreachable match arm", source.m_Path, text, {{Span{start, end}, ""}}, true);
    }
    else if (diagnostic.m_Code == "E0412" && root && analysis.m_Program)
    {
        const auto* subject = std::get_if<MissingRequirement>(diagnostic.m_Subject.get());
        if (!subject)
        {
            return;
        }
        const auto& name = subject->m_Member;
        // Statement conformances (`u32 impl Hash;`) validate their target
        // spelling so compound / generic / parser-recovered targets get no stub.
        const auto k_Matched =
            std::ranges::find_if(root->m_Module.m_Conformances,
                                 [&](const auto& c)
                                 {
                                     return c.m_Span.m_Start <= k_Span.m_Start && k_Span.m_Start < c.m_Span.m_End;
                                 });
        if (k_Matched == root->m_Module.m_Conformances.end())
        {
            return;
        }
        std::string owner;
        if (k_Matched->m_Statement)
        {
            if (k_Matched->m_TargetSpan.m_Start >= k_Matched->m_TargetSpan.m_End ||
                k_Matched->m_TargetSpan.m_End > text.size())
            {
                return;
            }
            // c-debt-batch6/7/8: only a plain or `a::B` path target gets a stub;
            // a compound (`[4]u8`, `&T`) or generic instance (`Holder<u8>`) target
            // gets none.
            auto before = k_Matched->m_TargetSpan.m_Start;
            while (before > 0 && (text[before - 1] == ' ' || text[before - 1] == '\t' || text[before - 1] == '\r'))
            {
                --before;
            }
            const bool k_ItemStart = before == 0 || text[before - 1] == '\n' || text[before - 1] == ';' ||
                                     text[before - 1] == '}' ||
                                     (before >= 2 && text[before - 1] == '/' && text[before - 2] == '*');
            if (!k_ItemStart || k_Matched->m_Target.m_Form != Type::Form::Named ||
                (k_Matched->m_Target.m_Args && !k_Matched->m_Target.m_Args->empty()))
            {
                return;
            }
            for (const char k_Ch : std::string_view(text).substr(
                     k_Matched->m_TargetSpan.m_Start, k_Matched->m_TargetSpan.m_End - k_Matched->m_TargetSpan.m_Start))
            {
                if (ActionIdentifierChar(k_Ch) || k_Ch == ':')
                {
                    owner += k_Ch;
                }
                else if (!std::isspace(static_cast<unsigned char>(k_Ch)))
                {
                    owner.clear();
                    break;
                }
            }
            if (owner.empty())
            {
                return;
            }
        }
        else
        {
            owner = subject->m_Owner;
            if (!PlainIdentifier(owner))
            {
                return;
            }
        }
        // Resolve the checked interface, including imports under an alias.
        const Unit* home = nullptr;
        const Interface* declared = nullptr;
        for (const auto& unit : analysis.m_Program->m_Units)
        {
            if (unit->m_Module.m_Name != subject->m_Module)
            {
                continue;
            }
            for (const auto& interface : unit->m_Module.m_Interfaces)
            {
                if (interface.m_Name == subject->m_InterfaceName)
                {
                    declared = &interface;
                    home = unit.get();
                    break;
                }
            }
            break;
        }
        if (!declared)
        {
            return;
        }
        // After the struct / enum whose list holds the item, else after the
        // statement.
        const auto k_InsertionAt = [&]()
        {
            size_t at = std::string::npos;
            for (const auto& s : root->m_Module.m_Structures)
            {
                if (s.m_Span.m_Start <= k_Span.m_Start && k_Span.m_End <= s.m_Span.m_End)
                {
                    at = s.m_Span.m_End;
                }
            }
            for (const auto& e : root->m_Module.m_Enumerations)
            {
                if (e.m_Span.m_Start <= k_Span.m_Start && k_Span.m_End <= e.m_Span.m_End)
                {
                    at = e.m_Span.m_End;
                }
            }
            if (at == std::string::npos)
            {
                const auto k_Semicolon = text.find(';', k_Span.m_End);
                at = k_Semicolon == std::string::npos ? text.size() : k_Semicolon + 1;
            }
            return at;
        };
        const bool k_Beta = root->m_Module.m_LanguageMode == LanguageMode::Beta2026;
        const std::string_view k_AssocSep = k_Beta ? "::" : ".";
        auto member = owner;
        member.append(k_AssocSep).append(name);
        if (subject->m_Kind == MissingRequirement::Kind::AssocType)
        {
            const bool k_HasType = std::ranges::any_of(declared->m_Types,
                                                       [&](const AssociatedType& r)
                                                       {
                                                           return r.m_Name == name;
                                                       });
            if (!k_HasType)
            {
                return;
            }
            const auto k_At = k_InsertionAt();
            sink.m_Emit("Add `type " + member + "` stub", source.m_Path, text,
                        {{Span{k_At, k_At}, "\n\ntype " + member + " = i32;"}}, true);
            return;
        }
        if (subject->m_Kind == MissingRequirement::Kind::AssocConst)
        {
            const AssociatedConst* assocConst = nullptr;
            for (const auto& r : declared->m_Constants)
            {
                if (r.m_Name == name)
                {
                    assocConst = &r;
                    break;
                }
            }
            if (!assocConst)
            {
                return;
            }
            const auto k_Stub = AssocConstStub(*analysis.m_Program, *root, *home, assocConst->m_Type);
            if (!k_Stub)
            {
                return;
            }
            const auto k_At = k_InsertionAt();
            auto declaration = "\n\nconst " + member;
            declaration.append(": ").append(*k_Stub).append(";");
            sink.m_Emit("Add `const " + member + "` stub", source.m_Path, text,
                        {{Span{k_At, k_At}, std::move(declaration)}}, true);
            return;
        }
        const Function* requirement = nullptr;
        for (const auto& r : declared->m_Requirements)
        {
            if (r.m_Name == name)
            {
                requirement = &r;
            }
        }
        if (!requirement)
        {
            return;
        }
        const auto k_Signature =
            RequirementSignature(*analysis.m_Program, *root, *home, *declared, *k_Matched, *requirement, owner);
        if (!k_Signature)
        {
            return;
        }
        const auto k_At = k_InsertionAt();
        const std::string_view k_MethodSep = (k_Beta && requirement->m_AssociatedSyntax) ? "::" : ".";
        auto methodMember = owner;
        methodMember.append(k_MethodSep).append(name);
        sink.m_Emit("Add `fn " + methodMember + "` stub", source.m_Path, text,
                    {{Span{k_At, k_At}, "\n\n" + *k_Signature + " {\n}"}}, true);
    }
    else if (diagnostic.m_Code == "E0419" && k_Span.m_Start < k_Span.m_End && k_Span.m_End <= text.size() &&
             text[k_Span.m_Start] == '<' && text[k_Span.m_End - 1] == '>')
    {
        // IS1 A8 (D727): a generic owner's params are implicit; drop the written
        // `<..>`.
        sink.m_Emit("Remove the owner's parameters", source.m_Path, text, {{Span{k_Span.m_Start, k_Span.m_End}, ""}},
                    true);
    }
    else if (diagnostic.m_Code == "E0006")
    {
        sink.m_Emit("Close the block comment", source.m_Path, text, {{Span{text.size(), text.size()}, "*/"}}, true);
    }
    else if (diagnostic.m_Code == "E0111" && analysis.m_Program)
    {
        const auto* item = std::get_if<PrivateDeclaration>(diagnostic.m_Subject.get());
        if (!item || !PlainIdentifier(item->m_Name))
        {
            return;
        }
        for (const auto& unit : analysis.m_Program->m_Units)
        {
            if (unit->m_Module.m_Name != item->m_Module)
            {
                continue;
            }
            const auto& unitText = unit->m_Source->m_Text;
            const auto k_Key = PathKey(Fs::path(unit->m_Source->m_Path));
            if (item->m_Span.m_Start >= item->m_Span.m_End || item->m_Span.m_End > unitText.size() ||
                !sink.m_CanMakePublic(k_Key, unitText))
            {
                break;
            }
            // Other declarations may share the line. Start at the checked
            // declaration.
            auto at = item->m_Span.m_Start;
            const auto k_Blanks = [&]
            {
                while (at < unitText.size() && std::isspace(static_cast<unsigned char>(unitText[at])))
                {
                    ++at;
                }
            };
            k_Blanks();
            // `pub` goes after leading annotations (`@target::os("linux") fn f`),
            // never before the `@` (c-debt-batch2). The declaration span starts at
            // its first annotation.
            while (at < item->m_Span.m_End && unitText[at] == '@')
            {
                ++at;
                while (at < unitText.size() && (ActionIdentifierChar(unitText[at]) || unitText[at] == ':'))
                {
                    ++at;
                }
                if (at < unitText.size() && unitText[at] == '(')
                {
                    size_t depth = 0;
                    for (bool quoted = false; at < unitText.size(); ++at)
                    {
                        const char k_C = unitText[at];
                        if (quoted)
                        {
                            if (k_C == '\\')
                            {
                                ++at;
                            }
                            else if (k_C == '"')
                            {
                                quoted = false;
                            }
                        }
                        else if (k_C == '"')
                        {
                            quoted = true;
                        }
                        else if (k_C == '(')
                        {
                            ++depth;
                        }
                        else if (k_C == ')' && --depth == 0)
                        {
                            ++at;
                            break;
                        }
                    }
                }
                k_Blanks();
            }
            sink.m_Emit("Make '" + item->m_Name + "' public", unit->m_Source->m_Path, unitText,
                        {{Span{at, at}, "pub "}}, true);
            break;
        }
    }
    else if (diagnostic.m_Fix && (!diagnostic.m_Facts || diagnostic.m_Facts->m_Reviews.empty()))
    {
        const auto k_EditSpan = diagnostic.EditRange(k_Span);
        if (k_EditSpan.m_Start <= k_EditSpan.m_End && k_EditSpan.m_End <= text.size() &&
            (!diagnostic.m_Fix->empty() || k_EditSpan.m_Start < k_EditSpan.m_End))
        {
            const std::string k_Title = diagnostic.m_Fix->empty() ? "Remove this code"
                                        : diagnostic.m_Fix->find('\n') == std::string::npos
                                            ? "Replace with '" + *diagnostic.m_Fix + "'"
                                            : "Apply suggested fix";
            sink.m_Emit(k_Title, source.m_Path, text, {{k_EditSpan, *diagnostic.m_Fix}}, true);
        }
    }
}

} // namespace Agni::Lsp
