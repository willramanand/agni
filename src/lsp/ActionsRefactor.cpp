#include "lsp/ActionsRefactor.hpp"
#include "lsp/ActionsInternal.hpp"

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "analysis/Resolution.hpp"
#include "analysis/ResolutionIndex.hpp"
#include "ir/DataLayout.hpp"
#include "ir/RecordLayout.hpp"
#include "ir/TypeStorage.hpp"
#include "lsp/Documents.hpp"
#include "lsp/FeaturesTypeHierarchy.hpp"
#include "lsp/NavigationConformance.hpp"
#include "lsp/Positions.hpp"
#include "lsp/Protocol.hpp"
#include "lsp/Server.hpp"
#include "lsp/Transport.hpp"
#include "lsp/Workspace.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Display.hpp"
#include "model/Function.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/StorageLayout.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "protocol/Json.hpp"
#include "sema/ReceiverView.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"
#include "syntax/Identifier.hpp"
#include "syntax/Parser.hpp"
#include "syntax/Token.hpp"

namespace Agni::Lsp
{
using Agni::Protocol::Json;

void EmitWarningActions(const ActionSink& sink, const Analysis& analysis, size_t from, size_t to)
{
    const auto& source = *analysis.m_Source;
    const auto& text = source.m_Text;
    // Doc-check warnings of the open file (D347, D377): W0701 turns the stray
    // `///` block into plain `//` comments; a tag the check rejects (W0703
    // @returns on nothing, W0707 unknown tag, E0702 bad @param) is removed with
    // its continuation lines (the `///` lines up to the next tag or the block
    // end, as the doc parser groups them).
    const auto k_LineStart = [&](size_t at)
    {
        while (at > 0 && text[at - 1] != '\n')
        {
            --at;
        }
        return at;
    };
    const auto k_FirstNonBlank = [&](size_t at)
    {
        while (at < text.size() && (text[at] == ' ' || text[at] == '\t'))
        {
            ++at;
        }
        return at;
    };
    for (const auto& warning : source.m_Warnings)
    {
        const auto k_Span = warning.m_Span;
        if (k_Span.m_End < from || k_Span.m_Start > to || k_Span.m_End > text.size() || k_Span.m_Start >= k_Span.m_End)
        {
            continue;
        }
        if (warning.m_Code == "W0920" && warning.m_Fix)
        {
            sink.m_Emit("Rewrite as a range `for`", source.m_Path, text, {{k_Span, *warning.m_Fix}}, true);
        }
        else if (warning.m_Code == "W0921" && warning.m_Fix)
        {
            sink.m_Emit("Remove redundant cast", source.m_Path, text, {{k_Span, *warning.m_Fix}}, true);
        }
        else if (warning.m_Code == "W0923" && warning.m_Fix)
        {
            sink.m_Emit("Prefix unused variable with '_'", source.m_Path, text, {{k_Span, *warning.m_Fix}}, true);
        }
        else if (warning.m_Code == "W0924" && warning.m_Fix)
        {
            sink.m_Emit("Prefix unused parameter with '_'", source.m_Path, text, {{k_Span, *warning.m_Fix}}, true);
        }
        else if (warning.m_Code == "W0929" && warning.m_Fix)
        {
            sink.m_Emit("Narrow receiver view", source.m_Path, text, {{k_Span, *warning.m_Fix}}, true);
        }
        else if (warning.m_Code == "W0922" && warning.m_Fix)
        {
            const auto& fix = *warning.m_Fix;
            // Include the line break only when the edit removes the whole line.
            auto removed = warning.EditRange(k_Span);
            const auto k_Start = k_LineStart(removed.m_Start);
            auto end = removed.m_End;
            while (end < text.size() && (text[end] == ' ' || text[end] == '\t' || text[end] == '\r'))
            {
                ++end;
            }
            if (k_FirstNonBlank(k_Start) == removed.m_Start && (end == text.size() || text[end] == '\n'))
            {
                removed = {k_Start, end == text.size() ? end : end + 1};
            }
            sink.m_Emit("Remove unused import", source.m_Path, text, {{removed, fix}}, true);
        }
        else if (warning.m_Code == "W0701")
        {
            std::vector<std::pair<Span, std::string>> edits;
            for (auto at = k_Span.m_Start; at < k_Span.m_End;)
            {
                const auto k_Mark = k_FirstNonBlank(at);
                if (text.compare(k_Mark, 3, "///") == 0)
                {
                    edits.emplace_back(Span{k_Mark, k_Mark + 3}, "//");
                }
                const auto k_Next = text.find('\n', k_Mark);
                if (k_Next == std::string::npos)
                {
                    break;
                }
                at = k_Next + 1;
            }
            if (!edits.empty())
            {
                sink.m_Emit("Make it a plain comment", source.m_Path, text, std::move(edits), true);
            }
        }
        else if (warning.m_Code == "W0703" || warning.m_Code == "W0707" || warning.m_Code == "E0702")
        {
            const auto k_Start = k_LineStart(k_Span.m_Start);
            const auto k_Own = k_FirstNonBlank(k_Start);
            if (text.compare(k_Own, 3, "///") != 0)
            {
                continue; // a tag not at the start of its doc line: leave it
            }
            auto end = text.find('\n', k_Span.m_Start);
            end = end == std::string::npos ? text.size() : end + 1;
            bool fence = false;
            while (end < text.size())
            {
                const auto k_Mark = k_FirstNonBlank(end);
                if (text.compare(k_Mark, 3, "///") != 0)
                {
                    break; // the block ends
                }
                const auto k_Rest = k_FirstNonBlank(k_Mark + 3);
                if (text.compare(k_Rest, 3, "```") == 0)
                {
                    fence = !fence;
                }
                if (!fence && k_Rest + 1 < text.size() && text[k_Rest] == '@' &&
                    std::isalpha(static_cast<unsigned char>(text[k_Rest + 1])))
                {
                    break; // the next tag
                }
                const auto k_Next = text.find('\n', k_Mark);
                end = k_Next == std::string::npos ? text.size() : k_Next + 1;
            }
            const auto k_TagEnd = text.find_first_of(" \t\r\n", k_Span.m_Start);
            const auto k_Tag = text.substr(k_Span.m_Start, std::min(k_TagEnd, k_Span.m_End) - k_Span.m_Start);
            sink.m_Emit("Remove the " + k_Tag + " tag", source.m_Path, text, {{Span{k_Start, end}, ""}}, true);
        }
    }
}

void EmitReceiverViewActions(const ActionSink& sink, const Analysis& analysis, const Unit& root, size_t from, size_t to)
{
    if (!analysis.m_Program || analysis.m_Layout.m_Tokens.empty())
    {
        return;
    }
    const auto& source = *analysis.m_Source;
    const auto& text = source.m_Text;
    const auto& lexed = analysis.m_Layout.m_Tokens;
    for (const auto& f : root.m_Module.m_Functions)
    {
        if (!f.m_PublicSymbol || f.m_ReceiverViewWritten || !f.m_InferredReceiverView.m_Active ||
            f.m_Parameters.empty() || f.m_Span.m_Start >= f.m_Span.m_End)
        {
            continue;
        }
        const size_t k_HeaderEnd = f.m_Body ? f.m_Body->m_Span.m_Start : f.m_Span.m_End;
        if (to < f.m_Span.m_Start || from > k_HeaderEnd)
        {
            continue;
        }
        const std::string k_Suffix = FormatReceiverView(*analysis.m_Program, f, f.m_InferredReceiverView);
        if (k_Suffix.empty())
        {
            continue;
        }
        if (HasSynthesizedSelfParam(f) && !f.m_Parameters.front().m_Pinning)
        {
            if (f.m_WrittenReceiverMode != Function::WrittenReceiverMode::Shared &&
                f.m_WrittenReceiverMode != Function::WrittenReceiverMode::Mutable)
            {
                continue;
            }
            const auto k_Dot = f.m_Name.rfind('.');
            if (k_Dot == std::string::npos || k_Dot == 0)
            {
                continue;
            }
            const auto k_Owner = f.m_OwnerGenerics > 0 ? std::string("Self") : f.m_Name.substr(0, k_Dot);
            const auto k_Start = std::partition_point(lexed.begin(), lexed.end(),
                                                      [&](const Agni::Token& t)
                                                      {
                                                          return t.m_Span.m_Start < f.m_Span.m_Start;
                                                      });
            auto fnTok = lexed.end();
            auto openParen = lexed.end();
            for (auto t = k_Start; t != lexed.end() && t->m_Span.m_Start < k_HeaderEnd; ++t)
            {
                if (fnTok == lexed.end() && t->m_Text == "fn")
                {
                    fnTok = t;
                }
                else if (fnTok != lexed.end() && t->m_Text == "(")
                {
                    openParen = t;
                    break;
                }
            }
            if (fnTok == lexed.end() || openParen == lexed.end() || openParen->m_Span.m_End > text.size())
            {
                continue;
            }
            std::vector<std::pair<Span, std::string>> edits;
            const bool k_Mut = f.m_WrittenReceiverMode == Function::WrittenReceiverMode::Mutable;
            if (k_Mut)
            {
                if (fnTok != lexed.begin() && fnTok[-1].m_Text == "mut" &&
                    fnTok[-1].m_Span.m_Start <= fnTok->m_Span.m_Start)
                {
                    edits.emplace_back(Span{fnTok[-1].m_Span.m_Start, fnTok->m_Span.m_Start}, "");
                }
                else
                {
                    continue;
                }
            }
            std::string inserted = "self: ";
            inserted += (k_Mut ? "&mut " : "&");
            inserted += k_Owner;
            inserted += k_Suffix;
            if (f.m_Parameters.size() > 1)
            {
                inserted += ", ";
            }
            edits.emplace_back(Span{openParen->m_Span.m_End, openParen->m_Span.m_End}, std::move(inserted));
            sink.m_Emit("Write inferred receiver view", source.m_Path, text, std::move(edits), false);
            continue;
        }
        const size_t k_SearchFrom = f.m_Parameters[0].m_Span.m_End;
        auto it = std::partition_point(lexed.begin(), lexed.end(),
                                       [&](const Agni::Token& t)
                                       {
                                           return t.m_Span.m_Start < k_SearchFrom;
                                       });
        if (it == lexed.end() || it->m_Text != ":")
        {
            continue;
        }
        ++it;
        size_t depth = 0;
        std::optional<size_t> insertAt;
        for (; it != lexed.end() && it->m_Span.m_Start < k_HeaderEnd; ++it)
        {
            if (depth == 0 && (it->m_Text == "," || it->m_Text == ")"))
            {
                break;
            }
            if (it->m_Text == "(" || it->m_Text == "[" || it->m_Text == "<")
            {
                ++depth;
            }
            else if (it->m_Text == ")" || it->m_Text == "]")
            {
                if (depth > 0)
                {
                    --depth;
                }
            }
            else if (!it->m_Text.empty() && it->m_Text[0] == '>')
            {
                for (const char k_C : it->m_Text)
                {
                    if (k_C == '>' && depth > 0)
                    {
                        --depth;
                    }
                    else
                    {
                        break;
                    }
                }
            }
            insertAt = it->m_Span.m_End;
        }
        if (!insertAt || *insertAt > text.size())
        {
            continue;
        }
        sink.m_Emit("Write inferred receiver view", source.m_Path, text, {{Span{*insertAt, *insertAt}, k_Suffix}},
                    false);
    }
}

namespace
{
auto TrimSpan(const std::string& text, Span span) -> Span
{
    size_t start = std::min(span.m_Start, text.size());
    size_t end = std::min(span.m_End, text.size());
    while (start < end && std::isspace(static_cast<unsigned char>(text[start])))
    {
        ++start;
    }
    while (end > start && std::isspace(static_cast<unsigned char>(text[end - 1])))
    {
        --end;
    }
    return {start, end};
}

auto TrimmedView(std::string_view sv) -> std::string_view
{
    size_t s = 0;
    size_t e = sv.size();
    while (s < e && std::isspace(static_cast<unsigned char>(sv[s])))
    {
        ++s;
    }
    while (e > s && std::isspace(static_cast<unsigned char>(sv[e - 1])))
    {
        --e;
    }
    return sv.substr(s, e - s);
}

auto StripGenericsName(const std::string& name) -> std::string
{
    const auto k_Angle = name.find('<');
    return k_Angle == std::string::npos ? name : name.substr(0, k_Angle);
}

auto FormatTypeForUnit(const Type& type, const Unit& unit) -> std::string
{
    std::string rendered = DisplayType(type);
    if (!unit.m_Module.m_Name.empty())
    {
        const std::string k_Prefix = unit.m_Module.m_Name + ".";
        size_t pos = 0;
        while ((pos = rendered.find(k_Prefix, pos)) != std::string::npos)
        {
            const bool k_LeftOk = pos == 0 || (!std::isalnum(static_cast<unsigned char>(rendered[pos - 1])) &&
                                               rendered[pos - 1] != '_' && rendered[pos - 1] != '.');
            if (k_LeftOk)
            {
                rendered.erase(pos, k_Prefix.size());
            }
            else
            {
                pos += k_Prefix.size();
            }
        }
    }
    return rendered;
}

auto IsVoidType(const Type& type) -> bool
{
    return type.m_Name.Empty() || type.m_Name == "void";
}

auto IsPrimitiveCopyType(const Type& type) -> bool
{
    if (type.Reference() || type.m_Form == Type::Form::Owner || type.m_Form == Type::Form::Result ||
        type.m_Form == Type::Form::Optional || type.m_Form == Type::Form::Array || type.Slice() ||
        type.InterfaceReference() || IsOwnedInterfaceType(type))
    {
        return false;
    }
    if (type.Pointer() || type.FnPointer())
    {
        return true;
    }
    if (type.Bits() > 0)
    {
        return true;
    }
    const auto k_Name = type.m_Name.Str();
    return k_Name == "bool" || k_Name == "char" || k_Name == "StringView" || k_Name == "CStr" || k_Name == "WStr" ||
           k_Name == "usize" || k_Name == "isize" || k_Name == "f32" || k_Name == "f64";
}

auto LineStartAt(const std::string& text, size_t at) -> size_t
{
    size_t pos = std::min(at, text.size());
    while (pos > 0 && text[pos - 1] != '\n')
    {
        --pos;
    }
    return pos;
}

auto LineEndWithNewline(const std::string& text, size_t at) -> size_t
{
    size_t pos = std::min(at, text.size());
    while (pos < text.size() && text[pos] != '\n')
    {
        ++pos;
    }
    if (pos < text.size() && text[pos] == '\n')
    {
        ++pos;
    }
    return pos;
}

auto BuildWorkspaceEditJson(const std::vector<FileEditBatch>& batches, const std::map<std::string, Document>& documents,
                            bool documentChanges, bool utf8) -> Json
{
    auto changes = Json::Object();
    auto docChanges = Json::Array();

    // Group batches by path key so each file appears at most once.
    std::map<std::string, std::tuple<std::string, const std::string*, std::vector<std::pair<Span, std::string>>>>
        grouped;
    for (const auto& batch : batches)
    {
        if (!batch.m_Text || batch.m_Edits.empty())
        {
            continue;
        }
        const auto k_Key = PathKey(Fs::path(batch.m_Path));
        auto& slot = grouped[k_Key];
        if (std::get<0>(slot).empty())
        {
            std::get<0>(slot) = batch.m_Path;
            std::get<1>(slot) = batch.m_Text;
        }
        auto& dest = std::get<2>(slot);
        dest.insert(dest.end(), batch.m_Edits.begin(), batch.m_Edits.end());
    }

    for (auto& [k_FileKey, entry] : grouped)
    {
        const auto& path = std::get<0>(entry);
        const auto* fileText = std::get<1>(entry);
        auto& edits = std::get<2>(entry);
        if (!fileText || edits.empty())
        {
            continue;
        }
        // Sort descending by start/end so non-overlapping edits apply cleanly.
        std::sort(edits.begin(), edits.end(),
                  [](const auto& a, const auto& b)
                  {
                      return std::tie(a.first.m_Start, a.first.m_End) > std::tie(b.first.m_Start, b.first.m_End);
                  });
        std::vector<std::pair<Span, std::string>> filtered;
        size_t lastStart = fileText->size() + 1;
        for (auto& editPair : edits)
        {
            const Span k_Sp = editPair.first;
            if (k_Sp.m_End > fileText->size() || k_Sp.m_Start > k_Sp.m_End)
            {
                continue;
            }
            if (k_Sp.m_End > lastStart)
            {
                continue; // skip overlap
            }
            if (k_Sp.m_Start == k_Sp.m_End && editPair.second.empty())
            {
                continue;
            }
            if (k_Sp.m_End <= fileText->size() &&
                fileText->compare(k_Sp.m_Start, k_Sp.m_End - k_Sp.m_Start, editPair.second) == 0)
            {
                continue; // no-op edit
            }
            lastStart = k_Sp.m_Start;
            filtered.push_back(std::move(editPair));
        }
        if (filtered.empty())
        {
            continue;
        }
        auto uri = PathUri(Fs::path(path));
        Json version;
        if (const auto k_Open = documents.find(k_FileKey); k_Open != documents.end())
        {
            uri = k_Open->second.m_Uri;
            version = Json::Number(k_Open->second.m_Version);
        }
        const LineIndex k_Lines(*fileText);
        auto editList = Json::Array();
        for (auto& [span, newText] : filtered)
        {
            editList.Push(Json::Object()
                              .Set("range", k_Lines.Range(span, utf8))
                              .Set("newText", Json::String(std::move(newText))));
        }
        if (documentChanges)
        {
            docChanges.Push(
                Json::Object()
                    .Set("textDocument",
                         Json::Object().Set("uri", Json::String(std::move(uri))).Set("version", std::move(version)))
                    .Set("edits", std::move(editList)));
        }
        else
        {
            changes.Set(std::move(uri), std::move(editList));
        }
    }
    if (documentChanges)
    {
        return Json::Object().Set("documentChanges", std::move(docChanges));
    }
    return Json::Object().Set("changes", std::move(changes));
}

auto HasAnyEdit(const Json& workspaceEdit) -> bool
{
    if (const auto* dc = workspaceEdit.Get("documentChanges"); dc && dc->IsArray())
    {
        return !dc->Items().empty();
    }
    if (const auto* ch = workspaceEdit.Get("changes"); ch && ch->IsObject())
    {
        return !ch->Members().empty();
    }
    return false;
}

auto FindUnitByKey(const Program& program, const std::string& fileKey) -> const Unit*
{
    for (const auto& unit : program.m_Units)
    {
        if (unit && unit->m_Source && PathKey(Fs::path(unit->m_Source->m_Path)) == fileKey)
        {
            return unit.get();
        }
    }
    return nullptr;
}

// Find matching closing delimiter starting from the opening delimiter at `openPos`,
// skipping strings, chars, and comments.
auto FindMatchingDelimiter(const std::string& text, size_t openPos, char openCh, char closeCh) -> std::optional<size_t>
{
    if (openPos >= text.size() || text[openPos] != openCh)
    {
        return std::nullopt;
    }
    size_t depth = 0;
    for (size_t idx = openPos; idx < text.size(); ++idx)
    {
        const char k_C = text[idx];
        if (k_C == '/' && idx + 1 < text.size() && text[idx + 1] == '/')
        {
            idx += 2;
            while (idx < text.size() && text[idx] != '\n')
            {
                ++idx;
            }
            continue;
        }
        if (k_C == '/' && idx + 1 < text.size() && text[idx + 1] == '*')
        {
            idx += 2;
            while (idx + 1 < text.size() && !(text[idx] == '*' && text[idx + 1] == '/'))
            {
                ++idx;
            }
            ++idx;
            continue;
        }
        if (k_C == '"' || k_C == '\'')
        {
            const char k_Quote = k_C;
            ++idx;
            while (idx < text.size() && text[idx] != k_Quote)
            {
                if (text[idx] == '\\' && idx + 1 < text.size())
                {
                    ++idx;
                }
                ++idx;
            }
            continue;
        }
        if (k_C == openCh)
        {
            ++depth;
        }
        else if (k_C == closeCh)
        {
            if (depth == 0)
            {
                return std::nullopt;
            }
            --depth;
            if (depth == 0)
            {
                return idx;
            }
        }
    }
    return std::nullopt;
}

// Split top-level comma-separated slices inside (openPos, closePos), respecting
// nested delimiters, strings, chars, and comments.
auto SplitTopLevelComma(const std::string& text, size_t openPos, size_t closePos) -> std::vector<Span>
{
    std::vector<Span> parts;
    if (openPos + 1 >= closePos || closePos > text.size())
    {
        return parts;
    }
    size_t parenDepth = 0;
    size_t bracketDepth = 0;
    size_t braceDepth = 0;
    size_t angleDepth = 0;
    size_t partStart = openPos + 1;
    for (size_t idx = openPos + 1; idx < closePos; ++idx)
    {
        const char k_C = text[idx];
        if (k_C == '/' && idx + 1 < closePos && text[idx + 1] == '/')
        {
            idx += 2;
            while (idx < closePos && text[idx] != '\n')
            {
                ++idx;
            }
            continue;
        }
        if (k_C == '/' && idx + 1 < closePos && text[idx + 1] == '*')
        {
            idx += 2;
            while (idx + 1 < closePos && !(text[idx] == '*' && text[idx + 1] == '/'))
            {
                ++idx;
            }
            ++idx;
            continue;
        }
        if (k_C == '"' || k_C == '\'')
        {
            const char k_Quote = k_C;
            ++idx;
            while (idx < closePos && text[idx] != k_Quote)
            {
                if (text[idx] == '\\' && idx + 1 < closePos)
                {
                    ++idx;
                }
                ++idx;
            }
            continue;
        }
        if (k_C == '(')
        {
            ++parenDepth;
        }
        else if (k_C == ')' && parenDepth > 0)
        {
            --parenDepth;
        }
        else if (k_C == '[')
        {
            ++bracketDepth;
        }
        else if (k_C == ']' && bracketDepth > 0)
        {
            --bracketDepth;
        }
        else if (k_C == '{')
        {
            ++braceDepth;
        }
        else if (k_C == '}' && braceDepth > 0)
        {
            --braceDepth;
        }
        else if (k_C == '<' &&
                 (idx + 1 < closePos && text[idx + 1] != '=' && text[idx + 1] != '<' && text[idx + 1] != ' '))
        {
            ++angleDepth;
        }
        else if (k_C == '>' && angleDepth > 0)
        {
            --angleDepth;
        }
        else if (k_C == ',' && parenDepth == 0 && bracketDepth == 0 && braceDepth == 0 && angleDepth == 0)
        {
            const Span k_Trimmed = TrimSpan(text, {partStart, idx});
            if (k_Trimmed.m_End > k_Trimmed.m_Start)
            {
                parts.push_back(k_Trimmed);
            }
            partStart = idx + 1;
        }
    }
    const Span k_Tail = TrimSpan(text, {partStart, closePos});
    if (k_Tail.m_End > k_Tail.m_Start)
    {
        parts.push_back(k_Tail);
    }
    return parts;
}

auto FindTopLevelChar(const std::string& text, Span span, char target) -> std::optional<size_t>
{
    size_t parenDepth = 0;
    size_t bracketDepth = 0;
    size_t braceDepth = 0;
    for (size_t idx = span.m_Start; idx < span.m_End && idx < text.size(); ++idx)
    {
        const char k_C = text[idx];
        if (k_C == '/' && idx + 1 < span.m_End && text[idx + 1] == '/')
        {
            idx += 2;
            while (idx < span.m_End && text[idx] != '\n')
            {
                ++idx;
            }
            continue;
        }
        if (k_C == '/' && idx + 1 < span.m_End && text[idx + 1] == '*')
        {
            idx += 2;
            while (idx + 1 < span.m_End && !(text[idx] == '*' && text[idx + 1] == '/'))
            {
                ++idx;
            }
            ++idx;
            continue;
        }
        if (k_C == '"' || k_C == '\'')
        {
            const char k_Quote = k_C;
            ++idx;
            while (idx < span.m_End && text[idx] != k_Quote)
            {
                if (text[idx] == '\\' && idx + 1 < span.m_End)
                {
                    ++idx;
                }
                ++idx;
            }
            continue;
        }
        if (parenDepth == 0 && bracketDepth == 0 && braceDepth == 0 && k_C == target)
        {
            return idx;
        }
        if (k_C == '(')
        {
            ++parenDepth;
        }
        else if (k_C == ')' && parenDepth > 0)
        {
            --parenDepth;
        }
        else if (k_C == '[')
        {
            ++bracketDepth;
        }
        else if (k_C == ']' && bracketDepth > 0)
        {
            --bracketDepth;
        }
        else if (k_C == '{')
        {
            ++braceDepth;
        }
        else if (k_C == '}' && braceDepth > 0)
        {
            --braceDepth;
        }
    }
    return std::nullopt;
}

auto FindCallParens(const std::string& text, size_t afterName) -> std::optional<std::pair<size_t, size_t>>
{
    size_t pos = afterName;
    while (pos < text.size() && std::isspace(static_cast<unsigned char>(text[pos])))
    {
        ++pos;
    }
    if (pos < text.size() && text[pos] == '<')
    {
        const auto k_AngleClose = FindMatchingDelimiter(text, pos, '<', '>');
        if (!k_AngleClose)
        {
            return std::nullopt;
        }
        pos = *k_AngleClose + 1;
        while (pos < text.size() && std::isspace(static_cast<unsigned char>(text[pos])))
        {
            ++pos;
        }
    }
    if (pos >= text.size() || text[pos] != '(')
    {
        return std::nullopt;
    }
    const auto k_Close = FindMatchingDelimiter(text, pos, '(', ')');
    if (!k_Close)
    {
        return std::nullopt;
    }
    return std::pair<size_t, size_t>{pos, *k_Close};
}

auto IsMethodCallSite(const std::string& text, size_t nameStart) -> bool
{
    size_t pos = nameStart;
    while (pos > 0 && std::isspace(static_cast<unsigned char>(text[pos - 1])))
    {
        --pos;
    }
    return pos > 0 && text[pos - 1] == '.';
}

// =========================================================================
// AST walkers for Extract Function & Inline Variable
// =========================================================================

struct LocalMeta
{
    int m_Symbol = -1;
    std::string m_Name;
    Type m_Type;
    bool m_Mutable = false;
    bool m_IsParam = false;
    Span m_DeclSpan;
};

void CollectLocalsInStmt(const Stmt* stmt, std::map<int, LocalMeta>& out);
void CollectLocalsInExpr(const Expr* expr, std::map<int, LocalMeta>& out);

void CollectLocalsInExpr(const Expr* expr, std::map<int, LocalMeta>& out)
{
    if (!expr)
    {
        return;
    }
    for (const auto& arg : expr->m_Args)
    {
        CollectLocalsInExpr(arg.Get(), out);
    }
    CollectLocalsInExpr(expr->m_UpdateBase.Get(), out);
    for (const auto& arm : expr->m_Arms)
    {
        if (!arm)
        {
            continue;
        }
        for (size_t idx = 0; idx < arm->m_Symbols.size(); ++idx)
        {
            const int k_Sym = arm->m_Symbols[idx];
            if (k_Sym >= 0 && !out.contains(k_Sym))
            {
                LocalMeta meta;
                meta.m_Symbol = k_Sym;
                if (idx < arm->m_Bindings.size())
                {
                    meta.m_Name = arm->m_Bindings[idx];
                }
                if (idx < arm->m_Types.size())
                {
                    meta.m_Type = arm->m_Types[idx];
                }
                meta.m_DeclSpan = arm->m_Span;
                out.emplace(k_Sym, std::move(meta));
            }
        }
        CollectLocalsInExpr(arm->m_Guard.Get(), out);
        CollectLocalsInExpr(arm->m_Expr.Get(), out);
        CollectLocalsInStmt(arm->m_Body.Get(), out);
    }
}

void CollectLocalsInStmt(const Stmt* stmt, std::map<int, LocalMeta>& out)
{
    if (!stmt)
    {
        return;
    }
    if (stmt->m_Kind == Stmt::Kind::Binding && stmt->m_Symbol >= 0)
    {
        LocalMeta meta;
        meta.m_Symbol = stmt->m_Symbol;
        meta.m_Name = stmt->m_Name.Str();
        meta.m_Type = stmt->m_Annotation ? *stmt->m_Annotation : stmt->m_Type;
        if (!stmt->m_Type.m_Name.Empty() && stmt->m_Type.m_Name != "void")
        {
            meta.m_Type = stmt->m_Type;
        }
        meta.m_Mutable = stmt->m_MutableBinding;
        meta.m_DeclSpan = stmt->m_Span;
        out[stmt->m_Symbol] = std::move(meta);
    }
    CollectLocalsInExpr(stmt->m_Expr.Get(), out);
    CollectLocalsInExpr(stmt->m_Condition.Get(), out);
    CollectLocalsInExpr(stmt->m_Place.Get(), out);
    for (const auto& child : stmt->m_Statements)
    {
        CollectLocalsInStmt(child.Get(), out);
    }
    CollectLocalsInStmt(stmt->m_Body.Get(), out);
    CollectLocalsInStmt(stmt->m_Otherwise.Get(), out);
    CollectLocalsInStmt(stmt->m_Init.Get(), out);
    CollectLocalsInStmt(stmt->m_Increment.Get(), out);
}

auto PlaceRootSymbol(const Expr* expr) -> std::optional<int>
{
    while (expr)
    {
        switch (expr->m_Kind)
        {
        case Expr::Kind::Name:
            return expr->m_Symbol >= 0 ? std::optional<int>(expr->m_Symbol) : std::nullopt;
        case Expr::Kind::Member:
        case Expr::Kind::Index:
        case Expr::Kind::Dereference:
        case Expr::Kind::Borrow:
        case Expr::Kind::Move:
        case Expr::Kind::PlaceValue:
            expr = expr->m_Args.empty() ? nullptr : expr->m_Args[0].Get();
            break;
        case Expr::Kind::Integer:
        case Expr::Kind::Float:
        case Expr::Kind::Boolean:
        case Expr::Kind::Call:
        case Expr::Kind::Unary:
        case Expr::Kind::Binary:
        case Expr::Kind::Cast:
        case Expr::Kind::Initializer:
        case Expr::Kind::Null:
        case Expr::Kind::Present:
        case Expr::Kind::OptionalTest:
        case Expr::Kind::MethodCall:
        case Expr::Kind::Temporary:
        case Expr::Kind::New:
        case Expr::Kind::Variant:
        case Expr::Kind::Match:
        case Expr::Kind::Try:
        case Expr::Kind::Await:
        case Expr::Kind::ArrayLiteral:
        case Expr::Kind::ArrayRepeat:
        case Expr::Kind::Length:
        case Expr::Kind::Subslice:
        case Expr::Kind::RawAddress:
        case Expr::Kind::PointerMethod:
            return std::nullopt;
        }
    }
    return std::nullopt;
}

struct UsageInfo
{
    std::vector<int> m_UseOrder;
    std::set<int> m_Used;
    std::set<int> m_Defined;
    std::set<int> m_Mutated;
    bool m_HasReturn = false;
    bool m_HasConditionalReturn = false;
    size_t m_ReturnCount = 0;
    Type m_ReturnType;

    void MarkUse(int sym)
    {
        if (sym >= 0 && m_Used.insert(sym).second)
        {
            m_UseOrder.push_back(sym);
        }
    }
};

void WalkUsageExpr(const Expr* expr, UsageInfo& info, bool inControlFlow = false);
void WalkUsageStmt(const Stmt* stmt, UsageInfo& info, bool inControlFlow = false);

void WalkUsageExpr(const Expr* expr, UsageInfo& info, bool inControlFlow)
{
    if (!expr)
    {
        return;
    }
    if (expr->m_Kind == Expr::Kind::Name && expr->m_Symbol >= 0)
    {
        info.MarkUse(expr->m_Symbol);
    }
    if (expr->m_Kind == Expr::Kind::Borrow && (expr->m_Text == "&mut" || expr->m_MutablePlace) && !expr->m_Args.empty())
    {
        if (const auto k_RootSym = PlaceRootSymbol(expr->m_Args[0].Get()))
        {
            info.m_Mutated.insert(*k_RootSym);
        }
    }
    if (expr->m_Kind == Expr::Kind::MethodCall && expr->m_Autoref && expr->m_MutablePlace && !expr->m_Args.empty())
    {
        if (const auto k_RootSym = PlaceRootSymbol(expr->m_Args[0].Get()))
        {
            info.m_Mutated.insert(*k_RootSym);
        }
    }
    for (const auto& arg : expr->m_Args)
    {
        WalkUsageExpr(arg.Get(), info, inControlFlow);
    }
    WalkUsageExpr(expr->m_UpdateBase.Get(), info, inControlFlow);
    for (const auto& arm : expr->m_Arms)
    {
        if (!arm)
        {
            continue;
        }
        for (const int k_Sym : arm->m_Symbols)
        {
            if (k_Sym >= 0)
            {
                info.m_Defined.insert(k_Sym);
            }
        }
        WalkUsageExpr(arm->m_Guard.Get(), info, true);
        WalkUsageExpr(arm->m_Expr.Get(), info, true);
        WalkUsageStmt(arm->m_Body.Get(), info, true);
    }
}

void WalkUsageStmt(const Stmt* stmt, UsageInfo& info, bool inControlFlow)
{
    if (!stmt)
    {
        return;
    }
    if (stmt->m_Kind == Stmt::Kind::Binding && stmt->m_Symbol >= 0)
    {
        info.m_Defined.insert(stmt->m_Symbol);
    }
    if (stmt->m_Kind == Stmt::Kind::Assign)
    {
        if (const auto k_RootSym = PlaceRootSymbol(stmt->m_Place.Get()))
        {
            info.MarkUse(*k_RootSym);
            info.m_Mutated.insert(*k_RootSym);
        }
    }
    if (stmt->m_Kind == Stmt::Kind::Return)
    {
        info.m_HasReturn = true;
        ++info.m_ReturnCount;
        if (inControlFlow)
        {
            info.m_HasConditionalReturn = true;
        }
        if (stmt->m_Expr)
        {
            info.m_ReturnType = stmt->m_Expr->m_Type;
        }
    }
    const bool k_ChildControlFlow = inControlFlow || stmt->m_Kind == Stmt::Kind::If ||
                                    stmt->m_Kind == Stmt::Kind::IfLet || stmt->m_Kind == Stmt::Kind::While ||
                                    stmt->m_Kind == Stmt::Kind::For || stmt->m_Kind == Stmt::Kind::Match ||
                                    stmt->m_Kind == Stmt::Kind::ConstFor;
    WalkUsageExpr(stmt->m_Expr.Get(), info, k_ChildControlFlow);
    WalkUsageExpr(stmt->m_Condition.Get(), info, k_ChildControlFlow);
    WalkUsageExpr(stmt->m_Place.Get(), info, k_ChildControlFlow);
    for (const auto& child : stmt->m_Statements)
    {
        WalkUsageStmt(child.Get(), info, k_ChildControlFlow);
    }
    WalkUsageStmt(stmt->m_Body.Get(), info, k_ChildControlFlow);
    WalkUsageStmt(stmt->m_Otherwise.Get(), info, k_ChildControlFlow);
    WalkUsageStmt(stmt->m_Init.Get(), info, k_ChildControlFlow);
    WalkUsageStmt(stmt->m_Increment.Get(), info, k_ChildControlFlow);
}

void CollectUsedAfter(const Stmt* stmt, size_t afterOffset, const std::set<int>& targets, std::set<int>& liveOut);
void CollectUsedAfterExpr(const Expr* expr, size_t afterOffset, const std::set<int>& targets, std::set<int>& liveOut)
{
    if (!expr)
    {
        return;
    }
    if (expr->m_Kind == Expr::Kind::Name && expr->m_Symbol >= 0 && expr->m_Span.m_Start >= afterOffset &&
        targets.contains(expr->m_Symbol))
    {
        liveOut.insert(expr->m_Symbol);
    }
    for (const auto& arg : expr->m_Args)
    {
        CollectUsedAfterExpr(arg.Get(), afterOffset, targets, liveOut);
    }
    CollectUsedAfterExpr(expr->m_UpdateBase.Get(), afterOffset, targets, liveOut);
    for (const auto& arm : expr->m_Arms)
    {
        if (!arm)
        {
            continue;
        }
        CollectUsedAfterExpr(arm->m_Guard.Get(), afterOffset, targets, liveOut);
        CollectUsedAfterExpr(arm->m_Expr.Get(), afterOffset, targets, liveOut);
        CollectUsedAfter(arm->m_Body.Get(), afterOffset, targets, liveOut);
    }
}

void CollectUsedAfter(const Stmt* stmt, size_t afterOffset, const std::set<int>& targets, std::set<int>& liveOut)
{
    if (!stmt)
    {
        return;
    }
    if (stmt->m_Span.m_End <= afterOffset)
    {
        return;
    }
    CollectUsedAfterExpr(stmt->m_Expr.Get(), afterOffset, targets, liveOut);
    CollectUsedAfterExpr(stmt->m_Condition.Get(), afterOffset, targets, liveOut);
    CollectUsedAfterExpr(stmt->m_Place.Get(), afterOffset, targets, liveOut);
    for (const auto& child : stmt->m_Statements)
    {
        CollectUsedAfter(child.Get(), afterOffset, targets, liveOut);
    }
    CollectUsedAfter(stmt->m_Body.Get(), afterOffset, targets, liveOut);
    CollectUsedAfter(stmt->m_Otherwise.Get(), afterOffset, targets, liveOut);
    CollectUsedAfter(stmt->m_Init.Get(), afterOffset, targets, liveOut);
    CollectUsedAfter(stmt->m_Increment.Get(), afterOffset, targets, liveOut);
}

struct ExtractMatch
{
    const Function* m_Function = nullptr;
    std::vector<const Stmt*> m_Stmts;
    const Expr* m_Expr = nullptr;
    Span m_ReplaceSpan;
};

auto FindExactExpr(const Expr* expr, Span target) -> const Expr*
{
    if (!expr)
    {
        return nullptr;
    }
    if (expr->m_Span.m_Start == target.m_Start && expr->m_Span.m_End == target.m_End)
    {
        return expr;
    }
    if (expr->m_Span.m_Start > target.m_Start || expr->m_Span.m_End < target.m_End)
    {
        return nullptr;
    }
    for (const auto& arg : expr->m_Args)
    {
        if (const auto* hit = FindExactExpr(arg.Get(), target))
        {
            return hit;
        }
    }
    if (const auto* hit = FindExactExpr(expr->m_UpdateBase.Get(), target))
    {
        return hit;
    }
    for (const auto& arm : expr->m_Arms)
    {
        if (!arm)
        {
            continue;
        }
        if (const auto* hit = FindExactExpr(arm->m_Guard.Get(), target))
        {
            return hit;
        }
        if (const auto* hit = FindExactExpr(arm->m_Expr.Get(), target))
        {
            return hit;
        }
    }
    return nullptr;
}

auto FindExtractMatchInStmt(const Stmt* stmt, Span target, const std::string& text, const Function* fn)
    -> std::optional<ExtractMatch>
{
    if (!stmt || target.m_End <= target.m_Start)
    {
        return std::nullopt;
    }
    // Statement sequence inside a block.
    if (!stmt->m_Statements.empty())
    {
        size_t first = stmt->m_Statements.size();
        size_t last = stmt->m_Statements.size();
        for (size_t idx = 0; idx < stmt->m_Statements.size(); ++idx)
        {
            const auto* child = stmt->m_Statements[idx].Get();
            if (!child || child->m_DestructurePart || child->m_DestructureEnd)
            {
                continue;
            }
            const Span k_Trimmed = TrimSpan(text, child->m_Span);
            if (k_Trimmed.m_Start >= target.m_Start && k_Trimmed.m_End <= target.m_End)
            {
                if (first == stmt->m_Statements.size())
                {
                    first = idx;
                }
                last = idx;
            }
        }
        if (first < stmt->m_Statements.size())
        {
            const Span k_FirstTrim = TrimSpan(text, stmt->m_Statements[first]->m_Span);
            const Span k_LastTrim = TrimSpan(text, stmt->m_Statements[last]->m_Span);
            if (k_FirstTrim.m_Start == target.m_Start && k_LastTrim.m_End == target.m_End)
            {
                ExtractMatch match;
                match.m_Function = fn;
                for (size_t idx = first; idx <= last; ++idx)
                {
                    match.m_Stmts.push_back(stmt->m_Statements[idx].Get());
                }
                match.m_ReplaceSpan = {k_FirstTrim.m_Start, k_LastTrim.m_End};
                return match;
            }
        }
        // Recurse into children.
        for (const auto& child : stmt->m_Statements)
        {
            if (auto sub = FindExtractMatchInStmt(child.Get(), target, text, fn))
            {
                return sub;
            }
        }
    }
    // Check nested block bodies.
    for (const Stmt* sub : {stmt->m_Body.Get(), stmt->m_Otherwise.Get(), stmt->m_Init.Get(), stmt->m_Increment.Get()})
    {
        if (auto hit = FindExtractMatchInStmt(sub, target, text, fn))
        {
            return hit;
        }
    }
    // Check exact expression match.
    for (const Expr* subExpr : {stmt->m_Expr.Get(), stmt->m_Condition.Get(), stmt->m_Place.Get()})
    {
        if (const Expr* hit = FindExactExpr(subExpr, target))
        {
            ExtractMatch match;
            match.m_Function = fn;
            match.m_Expr = hit;
            match.m_ReplaceSpan = TrimSpan(text, hit->m_Span);
            return match;
        }
        if (subExpr)
        {
            for (const auto& arm : subExpr->m_Arms)
            {
                if (arm && arm->m_Body)
                {
                    if (auto hit = FindExtractMatchInStmt(arm->m_Body.Get(), target, text, fn))
                    {
                        return hit;
                    }
                }
            }
        }
    }
    return std::nullopt;
}

auto MakeUniqueExtractedName(const Unit& root, const Function& enclosing, const std::optional<std::string>& requested)
    -> std::string
{
    std::set<std::string> existing;
    for (const auto& fn : root.m_Module.m_Functions)
    {
        existing.insert(fn.m_Name);
    }
    if (requested && !requested->empty() && ValidIdentifier(*requested) && !existing.contains(*requested))
    {
        return *requested;
    }
    std::string base = enclosing.m_Name;
    if (const auto k_Dot = base.rfind('.'); k_Dot != std::string::npos)
    {
        base = base.substr(k_Dot + 1);
    }
    if (base.empty() || base.starts_with('$'))
    {
        base = "helper";
    }
    std::string candidate = "extracted_" + base;
    if (!existing.contains(candidate))
    {
        return candidate;
    }
    for (size_t suffix = 2; suffix < 1000; ++suffix)
    {
        std::string next = candidate + "_" + std::to_string(suffix);
        if (!existing.contains(next))
        {
            return next;
        }
    }
    return candidate + "_fn";
}

auto IsSideEffectSafeExpr(const Expr* expr) -> bool
{
    if (!expr)
    {
        return true;
    }
    switch (expr->m_Kind)
    {
    case Expr::Kind::Integer:
    case Expr::Kind::Float:
    case Expr::Kind::Boolean:
    case Expr::Kind::Name:
    case Expr::Kind::Null:
        return true;
    case Expr::Kind::Unary:
    case Expr::Kind::Binary:
    case Expr::Kind::Cast:
    case Expr::Kind::Member:
    case Expr::Kind::Present:
    case Expr::Kind::OptionalTest:
    case Expr::Kind::Dereference:
    case Expr::Kind::Index:
    case Expr::Kind::Length:
    case Expr::Kind::Subslice:
    case Expr::Kind::ArrayLiteral:
    case Expr::Kind::ArrayRepeat:
    case Expr::Kind::Initializer:
    case Expr::Kind::Variant:
    case Expr::Kind::PlaceValue:
    case Expr::Kind::Temporary:
    case Expr::Kind::RawAddress:
        for (const auto& arg : expr->m_Args)
        {
            if (!IsSideEffectSafeExpr(arg.Get()))
            {
                return false;
            }
        }
        return IsSideEffectSafeExpr(expr->m_UpdateBase.Get());
    case Expr::Kind::Borrow:
        if (expr->m_Text == "&mut")
        {
            return false;
        }
        for (const auto& arg : expr->m_Args)
        {
            if (!IsSideEffectSafeExpr(arg.Get()))
            {
                return false;
            }
        }
        return true;
    case Expr::Kind::Call:
    case Expr::Kind::MethodCall:
    case Expr::Kind::Move:
    case Expr::Kind::New:
    case Expr::Kind::Match:
    case Expr::Kind::Try:
    case Expr::Kind::Await:
    case Expr::Kind::PointerMethod:
        return false;
    }
    return false;
}

auto ExprNeedsParensWhenInlined(const Expr* initExpr, const std::string& text, Span useSpan) -> bool
{
    if (!initExpr)
    {
        return false;
    }
    const bool k_Compound = initExpr->m_Kind == Expr::Kind::Binary || initExpr->m_Kind == Expr::Kind::Unary ||
                            initExpr->m_Kind == Expr::Kind::Cast || initExpr->m_Kind == Expr::Kind::Borrow ||
                            initExpr->m_Kind == Expr::Kind::Dereference || initExpr->m_Kind == Expr::Kind::Move ||
                            initExpr->m_Kind == Expr::Kind::Try || initExpr->m_Kind == Expr::Kind::Await ||
                            initExpr->m_Kind == Expr::Kind::RawAddress || initExpr->m_Kind == Expr::Kind::Match;
    if (!k_Compound)
    {
        return false;
    }
    // Check surrounding non-whitespace tokens; if already sole arg/rhs inside parens/brackets/braces/comma/semicolon,
    // no extra parens are needed.
    size_t left = useSpan.m_Start;
    while (left > 0 && std::isspace(static_cast<unsigned char>(text[left - 1])))
    {
        --left;
    }
    size_t right = useSpan.m_End;
    while (right < text.size() && std::isspace(static_cast<unsigned char>(text[right])))
    {
        ++right;
    }
    const char k_Before = left > 0 ? text[left - 1] : '\0';
    const char k_After = right < text.size() ? text[right] : '\0';
    const bool k_LeftDelim = k_Before == '=' || k_Before == '(' || k_Before == ',' || k_Before == '[' ||
                             k_Before == '{' || k_Before == ';' || k_Before == ':' || k_Before == '\0';
    const bool k_RightDelim =
        k_After == ';' || k_After == ')' || k_After == ',' || k_After == ']' || k_After == '}' || k_After == '\0';
    return !(k_LeftDelim && k_RightDelim);
}

struct BindingSearch
{
    const Function* m_Function = nullptr;
    const Stmt* m_Stmt = nullptr;
    Span m_NameSpan;
};

auto FindBindingDeclSpan(const std::string& text, const Stmt& stmt) -> Span
{
    if (stmt.m_Span.m_End > text.size() || stmt.m_Span.m_Start >= stmt.m_Span.m_End)
    {
        return {};
    }
    const std::string k_Name = stmt.m_Name.Str();
    if (k_Name.empty())
    {
        return {};
    }
    size_t pos = stmt.m_Span.m_Start;
    while (pos < stmt.m_Span.m_End)
    {
        const auto k_Found = text.find(k_Name, pos);
        if (k_Found == std::string::npos || k_Found + k_Name.size() > stmt.m_Span.m_End)
        {
            break;
        }
        const bool k_LeftOk =
            k_Found == 0 || (!std::isalnum(static_cast<unsigned char>(text[k_Found - 1])) && text[k_Found - 1] != '_');
        const size_t k_After = k_Found + k_Name.size();
        const bool k_RightOk = k_After >= text.size() ||
                               (!std::isalnum(static_cast<unsigned char>(text[k_After])) && text[k_After] != '_');
        if (k_LeftOk && k_RightOk && k_Found > stmt.m_Span.m_Start)
        {
            return {k_Found, k_After};
        }
        pos = k_Found + 1;
    }
    return {};
}

auto FindBindingByDeclSpan(const Stmt* stmt, const std::string& text, Span declSpan, const Function* fn)
    -> std::optional<BindingSearch>
{
    if (!stmt)
    {
        return std::nullopt;
    }
    if (stmt->m_Kind == Stmt::Kind::Binding && !stmt->m_DestructurePart && !stmt->m_DestructureEnd && !stmt->m_AsyncLet)
    {
        const Span k_NameSpan = FindBindingDeclSpan(text, *stmt);
        if (k_NameSpan.m_Start == declSpan.m_Start && k_NameSpan.m_End == declSpan.m_End)
        {
            return BindingSearch{fn, stmt, k_NameSpan};
        }
    }
    for (const auto& child : stmt->m_Statements)
    {
        if (auto hit = FindBindingByDeclSpan(child.Get(), text, declSpan, fn))
        {
            return hit;
        }
    }
    for (const Stmt* sub : {stmt->m_Body.Get(), stmt->m_Otherwise.Get(), stmt->m_Init.Get(), stmt->m_Increment.Get()})
    {
        if (auto hit = FindBindingByDeclSpan(sub, text, declSpan, fn))
        {
            return hit;
        }
    }
    if (stmt->m_Expr)
    {
        for (const auto& arm : stmt->m_Expr->m_Arms)
        {
            if (arm && arm->m_Body)
            {
                if (auto hit = FindBindingByDeclSpan(arm->m_Body.Get(), text, declSpan, fn))
                {
                    return hit;
                }
            }
        }
    }
    return std::nullopt;
}

auto FindBindingContainingOffset(const Stmt* stmt, const std::string& text, size_t offset, const Function* fn)
    -> std::optional<BindingSearch>
{
    if (!stmt)
    {
        return std::nullopt;
    }
    if (stmt->m_Kind == Stmt::Kind::Binding && !stmt->m_DestructurePart && !stmt->m_DestructureEnd &&
        !stmt->m_AsyncLet && stmt->m_Span.m_Start <= offset && offset <= stmt->m_Span.m_End)
    {
        const Span k_NameSpan = FindBindingDeclSpan(text, *stmt);
        if (k_NameSpan.m_End > k_NameSpan.m_Start && k_NameSpan.m_Start <= offset && offset <= k_NameSpan.m_End)
        {
            return BindingSearch{fn, stmt, k_NameSpan};
        }
    }
    for (const auto& child : stmt->m_Statements)
    {
        if (auto hit = FindBindingContainingOffset(child.Get(), text, offset, fn))
        {
            return hit;
        }
    }
    for (const Stmt* sub : {stmt->m_Body.Get(), stmt->m_Otherwise.Get(), stmt->m_Init.Get(), stmt->m_Increment.Get()})
    {
        if (auto hit = FindBindingContainingOffset(sub, text, offset, fn))
        {
            return hit;
        }
    }
    if (stmt->m_Expr)
    {
        for (const auto& arm : stmt->m_Expr->m_Arms)
        {
            if (arm && arm->m_Body)
            {
                if (auto hit = FindBindingContainingOffset(arm->m_Body.Get(), text, offset, fn))
                {
                    return hit;
                }
            }
        }
    }
    return std::nullopt;
}

// =========================================================================
// Safe struct layout computation (never calls .at() on m_NominalLayouts!)
// =========================================================================

struct ComputedFieldLayout
{
    size_t m_Index = 0;
    StorageLayout m_Storage;
    uint64_t m_Offset = 0;
};

struct ComputedRecordLayout
{
    uint64_t m_Size = 0;
    uint64_t m_Align = 1;
    uint64_t m_Padding = 0;
    std::vector<ComputedFieldLayout> m_Fields;
};

auto SafeTypeStorage(const Program& program, const Type& type, bool& ok) -> StorageLayout
{
    return Layout::LayoutWith(type,
                              [&](const Type& named) -> StorageLayout
                              {
                                  if (!program.m_NominalLayouts)
                                  {
                                      ok = false;
                                      return {};
                                  }
                                  const auto k_It = program.m_NominalLayouts->find(named.m_Name.Str());
                                  if (k_It == program.m_NominalLayouts->end())
                                  {
                                      ok = false;
                                      return {};
                                  }
                                  return k_It->second;
                              });
}

auto ComputeOrderLayout(const Program& program, const Structure& structure, const std::vector<size_t>& order)
    -> std::optional<ComputedRecordLayout>
{
    if (!program.m_Target || !program.m_NominalLayouts)
    {
        return std::nullopt;
    }
    ComputedRecordLayout out;
    StorageLayout running;
    uint64_t sumFieldBytes = 0;
    out.m_Fields.reserve(order.size());
    for (const size_t k_Idx : order)
    {
        if (k_Idx >= structure.m_Fields.size())
        {
            return std::nullopt;
        }
        const auto& field = structure.m_Fields[k_Idx];
        bool ok = true;
        const StorageLayout k_Nat = SafeTypeStorage(program, field.m_Type, ok);
        if (!ok || k_Nat.m_Align == 0)
        {
            return std::nullopt;
        }
        const StorageLayout k_Own = Layout::FieldLayout(k_Nat, structure, field, *program.m_Target);
        const uint64_t k_Offset = Layout::AppendField(running, k_Own);
        sumFieldBytes += k_Own.m_Size;
        out.m_Fields.push_back({k_Idx, k_Own, k_Offset});
    }
    StorageLayout whole = Layout::FinishRecord(running);
    const uint64_t k_RecAlign = Layout::RecordAlignment(structure.m_Annotations);
    if (k_RecAlign > 0)
    {
        whole = Layout::Aligned(whole, k_RecAlign);
    }
    out.m_Size = whole.m_Size;
    out.m_Align = whole.m_Align;
    out.m_Padding = whole.m_Size > sumFieldBytes ? whole.m_Size - sumFieldBytes : 0;
    return out;
}

auto StructMatchesCanonical(const Unit& unit, const Type& exprType, const std::string& targetCanonical,
                            const std::string& targetShort) -> bool
{
    const std::string k_Name = StripGenericsName(exprType.m_Name.Str());
    if (k_Name.empty())
    {
        return false;
    }
    if (k_Name == targetCanonical)
    {
        return true;
    }
    if (!unit.m_Module.m_Name.empty() && unit.m_Module.m_Name + "." + k_Name == targetCanonical)
    {
        return true;
    }
    if (k_Name == targetShort && unit.m_Module.m_Name + "." + targetShort == targetCanonical)
    {
        return true;
    }
    // For syntax-parsed closed workspace files, match explicit symbol/module imports and aliases.
    const auto k_OwnerDot = targetCanonical.rfind('.');
    if (k_OwnerDot != std::string::npos)
    {
        const std::string k_OwnerModule = targetCanonical.substr(0, k_OwnerDot);
        const std::string k_QualifiedDot = k_OwnerModule + "." + targetShort;
        const std::string k_QualifiedColon = [&]()
        {
            std::string out = k_OwnerModule;
            size_t pos = 0;
            while ((pos = out.find('.', pos)) != std::string::npos)
            {
                out.replace(pos, 1, "::");
                pos += 2;
            }
            return out;
        }();
        for (const auto& imp : unit.m_Module.m_Imports)
        {
            const std::string k_ImpNorm = imp.m_Path;
            if (k_Name == targetShort)
            {
                if (k_ImpNorm == k_QualifiedDot)
                {
                    return true;
                }
                std::string qualifiedColonTarget;
                qualifiedColonTarget.reserve(k_QualifiedColon.size() + 2 + targetShort.size());
                qualifiedColonTarget += k_QualifiedColon;
                qualifiedColonTarget += "::";
                qualifiedColonTarget += targetShort;
                if (k_ImpNorm == qualifiedColonTarget)
                {
                    return true;
                }
            }
            if (!imp.m_Alias.empty() && (k_ImpNorm == k_OwnerModule || k_ImpNorm == k_QualifiedColon) &&
                k_Name == imp.m_Alias + "." + targetShort)
            {
                return true;
            }
        }
    }
    return false;
}

auto ReorderBracedEntries(const std::string& text, Span braceSpan,
                          const std::vector<std::pair<std::string, std::string>>& entries,
                          const std::unordered_map<std::string, size_t>& rankMap, bool hasRest,
                          const std::string& restText) -> std::optional<std::string>
{
    if (braceSpan.m_Start >= text.size() || braceSpan.m_End > text.size() || text[braceSpan.m_Start] != '{')
    {
        return std::nullopt;
    }
    if (entries.size() < 2)
    {
        return std::nullopt;
    }
    bool changed = false;
    std::vector<size_t> order(entries.size());
    for (size_t idx = 0; idx < entries.size(); ++idx)
    {
        order[idx] = idx;
    }
    const auto k_RankOf = [&](const std::string& name) -> size_t
    {
        const auto k_It = rankMap.find(name);
        return k_It == rankMap.end() ? rankMap.size() + 1000 : k_It->second;
    };
    std::stable_sort(order.begin(), order.end(),
                     [&](size_t a, size_t b)
                     {
                         return k_RankOf(entries[a].first) < k_RankOf(entries[b].first);
                     });
    for (size_t idx = 0; idx < order.size(); ++idx)
    {
        if (order[idx] != idx)
        {
            changed = true;
            break;
        }
    }
    if (!changed)
    {
        return std::nullopt;
    }
    std::string rebuilt = "{ ";
    for (size_t idx = 0; idx < order.size(); ++idx)
    {
        if (idx > 0)
        {
            rebuilt += ", ";
        }
        rebuilt += entries[order[idx]].second;
    }
    if (hasRest)
    {
        rebuilt += ", " + restText;
    }
    rebuilt += " }";
    return rebuilt;
}

void CollectStructSiteEditsInExpr(const Expr* expr, const Unit& unit, const Structure& targetStruct,
                                  const std::string& targetCanonical,
                                  const std::unordered_map<std::string, size_t>& rankMap,
                                  const std::vector<Span>* resolvedSites,
                                  std::vector<std::pair<Span, std::string>>& edits,
                                  std::set<std::pair<size_t, size_t>>& seenSpans);
void CollectStructSiteEditsInStmt(const Stmt* stmt, const Unit& unit, const Structure& targetStruct,
                                  const std::string& targetCanonical,
                                  const std::unordered_map<std::string, size_t>& rankMap,
                                  const std::vector<Span>* resolvedSites,
                                  std::vector<std::pair<Span, std::string>>& edits,
                                  std::set<std::pair<size_t, size_t>>& seenSpans);

void TryRewriteBraceList(const std::string& text, Span nodeSpan, const std::vector<std::string>& fallbackNames,
                         const std::vector<size_t>& fallbackIndices, const Structure& targetStruct,
                         const std::unordered_map<std::string, size_t>& rankMap,
                         std::vector<std::pair<Span, std::string>>& edits,
                         std::set<std::pair<size_t, size_t>>& seenSpans)
{
    if (nodeSpan.m_End > text.size() || nodeSpan.m_Start >= nodeSpan.m_End)
    {
        return;
    }
    const auto k_Open = text.find('{', nodeSpan.m_Start);
    if (k_Open == std::string::npos || k_Open >= nodeSpan.m_End)
    {
        return;
    }
    const auto k_Close = FindMatchingDelimiter(text, k_Open, '{', '}');
    if (!k_Close || *k_Close >= nodeSpan.m_End)
    {
        return;
    }
    if (!seenSpans.emplace(k_Open, *k_Close + 1).second)
    {
        return;
    }
    const auto k_Parts = SplitTopLevelComma(text, k_Open, *k_Close);
    std::vector<std::pair<std::string, std::string>> entries;
    bool hasRest = false;
    std::string restText;
    size_t nonRestIdx = 0;
    for (const Span k_Part : k_Parts)
    {
        const std::string k_Raw = text.substr(k_Part.m_Start, k_Part.m_End - k_Part.m_Start);
        if (k_Raw.starts_with(".."))
        {
            hasRest = true;
            restText = k_Raw;
            continue;
        }
        std::string fieldName;
        if (const auto k_Colon = FindTopLevelChar(text, k_Part, ':'))
        {
            const std::string_view k_Key =
                TrimmedView(std::string_view(text).substr(k_Part.m_Start, *k_Colon - k_Part.m_Start));
            fieldName = std::string(k_Key);
        }
        else if (ValidIdentifier(k_Raw) && rankMap.contains(k_Raw))
        {
            fieldName = k_Raw; // shorthand `{ x }`
        }
        else if (nonRestIdx < fallbackNames.size() && !fallbackNames[nonRestIdx].empty())
        {
            fieldName = fallbackNames[nonRestIdx];
        }
        else if (nonRestIdx < fallbackIndices.size() && fallbackIndices[nonRestIdx] < targetStruct.m_Fields.size())
        {
            fieldName = targetStruct.m_Fields[fallbackIndices[nonRestIdx]].m_Name;
        }
        else
        {
            return; // ambiguous entry, skip safely
        }
        entries.emplace_back(std::move(fieldName), k_Raw);
        ++nonRestIdx;
    }
    // Compose any already-collected inner edits (post-order walk) into each outer entry's text.
    std::vector<size_t> absorbed;
    size_t partIdx = 0;
    for (size_t eIdx = 0; eIdx < entries.size(); ++eIdx)
    {
        while (partIdx < k_Parts.size())
        {
            const std::string_view k_Sv = std::string_view(text).substr(
                k_Parts[partIdx].m_Start, k_Parts[partIdx].m_End - k_Parts[partIdx].m_Start);
            if (!k_Sv.starts_with(".."))
            {
                break;
            }
            ++partIdx;
        }
        if (partIdx >= k_Parts.size())
        {
            break;
        }
        const Span k_EntrySpan = k_Parts[partIdx++];
        std::vector<size_t> innerForEntry;
        for (size_t idx = 0; idx < edits.size(); ++idx)
        {
            const Span k_Es = edits[idx].first;
            if (k_Es.m_Start >= k_EntrySpan.m_Start && k_Es.m_End <= k_EntrySpan.m_End)
            {
                innerForEntry.push_back(idx);
            }
        }
        if (!innerForEntry.empty())
        {
            std::sort(innerForEntry.begin(), innerForEntry.end(),
                      [&](size_t a, size_t b)
                      {
                          return std::tie(edits[a].first.m_Start, edits[a].first.m_End) >
                                 std::tie(edits[b].first.m_Start, edits[b].first.m_End);
                      });
            for (const size_t k_Idx : innerForEntry)
            {
                const Span k_Es = edits[k_Idx].first;
                const size_t k_RelS = k_Es.m_Start - k_EntrySpan.m_Start;
                const size_t k_RelE = k_Es.m_End - k_EntrySpan.m_Start;
                if (k_RelE <= entries[eIdx].second.size() && k_RelS <= k_RelE)
                {
                    entries[eIdx].second.replace(k_RelS, k_RelE - k_RelS, edits[k_Idx].second);
                    absorbed.push_back(k_Idx);
                }
            }
        }
    }
    if (hasRest)
    {
        for (const Span k_Part : k_Parts)
        {
            const std::string_view k_Sv = std::string_view(text).substr(k_Part.m_Start, k_Part.m_End - k_Part.m_Start);
            if (!k_Sv.starts_with(".."))
            {
                continue;
            }
            std::vector<size_t> innerForRest;
            for (size_t idx = 0; idx < edits.size(); ++idx)
            {
                const Span k_Es = edits[idx].first;
                if (k_Es.m_Start >= k_Part.m_Start && k_Es.m_End <= k_Part.m_End)
                {
                    innerForRest.push_back(idx);
                }
            }
            std::sort(innerForRest.begin(), innerForRest.end(),
                      [&](size_t a, size_t b)
                      {
                          return std::tie(edits[a].first.m_Start, edits[a].first.m_End) >
                                 std::tie(edits[b].first.m_Start, edits[b].first.m_End);
                      });
            for (const size_t k_Idx : innerForRest)
            {
                const Span k_Es = edits[k_Idx].first;
                const size_t k_RelS = k_Es.m_Start - k_Part.m_Start;
                const size_t k_RelE = k_Es.m_End - k_Part.m_Start;
                if (k_RelE <= restText.size() && k_RelS <= k_RelE)
                {
                    restText.replace(k_RelS, k_RelE - k_RelS, edits[k_Idx].second);
                    absorbed.push_back(k_Idx);
                }
            }
        }
    }
    if (auto rebuilt = ReorderBracedEntries(text, {k_Open, *k_Close + 1}, entries, rankMap, hasRest, restText))
    {
        // Remove absorbed inner edits before emitting the outer replacement so there are zero overlaps.
        if (!absorbed.empty())
        {
            std::sort(absorbed.begin(), absorbed.end(), std::greater<size_t>());
            absorbed.erase(std::unique(absorbed.begin(), absorbed.end()), absorbed.end());
            for (const size_t k_Idx : absorbed)
            {
                edits.erase(edits.begin() + static_cast<std::ptrdiff_t>(k_Idx));
            }
        }
        edits.emplace_back(Span{k_Open, *k_Close + 1}, std::move(*rebuilt));
    }
}

auto PrefixHasResolvedSite(const std::string& text, Span nodeSpan, const std::vector<Span>& resolvedSites) -> bool
{
    if (nodeSpan.m_End > text.size() || nodeSpan.m_Start >= nodeSpan.m_End)
    {
        return false;
    }
    const auto k_Open = text.find('{', nodeSpan.m_Start);
    if (k_Open == std::string::npos || k_Open >= nodeSpan.m_End)
    {
        return false;
    }
    for (const Span k_Site : resolvedSites)
    {
        if (k_Site.m_End > k_Site.m_Start && nodeSpan.m_Start <= k_Site.m_Start && k_Site.m_End <= k_Open)
        {
            return true;
        }
    }
    return false;
}

void CollectStructSiteEditsInPattern(const MatchPattern* pat, const Unit& unit, const Structure& targetStruct,
                                     const std::string& targetCanonical,
                                     const std::unordered_map<std::string, size_t>& rankMap,
                                     const std::vector<Span>* resolvedSites,
                                     std::vector<std::pair<Span, std::string>>& edits,
                                     std::set<std::pair<size_t, size_t>>& seenSpans)
{
    if (!pat || !unit.m_Source)
    {
        return;
    }
    // Post-order: rewrite nested patterns first so outer pattern composes them cleanly.
    for (const auto& entry : pat->m_Entries)
    {
        CollectStructSiteEditsInPattern(entry.m_Sub.get(), unit, targetStruct, targetCanonical, rankMap, resolvedSites,
                                        edits, seenSpans);
    }
    const bool k_Matched =
        resolvedSites ? (pat->m_Kind == MatchPattern::Kind::Struct &&
                         PrefixHasResolvedSite(unit.m_Source->m_Text, pat->m_Span, *resolvedSites))
                      : (pat->m_Kind == MatchPattern::Kind::Struct && pat->m_StructType &&
                         StructMatchesCanonical(unit, *pat->m_StructType, targetCanonical, targetStruct.m_Name));
    if (k_Matched)
    {
        std::vector<std::string> names;
        names.reserve(pat->m_Entries.size());
        for (const auto& entry : pat->m_Entries)
        {
            names.push_back(entry.m_Key);
        }
        TryRewriteBraceList(unit.m_Source->m_Text, pat->m_Span, names, {}, targetStruct, rankMap, edits, seenSpans);
    }
}

void CollectStructSiteEditsInExpr(const Expr* expr, const Unit& unit, const Structure& targetStruct,
                                  const std::string& targetCanonical,
                                  const std::unordered_map<std::string, size_t>& rankMap,
                                  const std::vector<Span>* resolvedSites,
                                  std::vector<std::pair<Span, std::string>>& edits,
                                  std::set<std::pair<size_t, size_t>>& seenSpans)
{
    if (!expr || !unit.m_Source)
    {
        return;
    }
    // Post-order: collect nested initializer/pattern edits before rewriting the enclosing initializer.
    for (const auto& arg : expr->m_Args)
    {
        CollectStructSiteEditsInExpr(arg.Get(), unit, targetStruct, targetCanonical, rankMap, resolvedSites, edits,
                                     seenSpans);
    }
    CollectStructSiteEditsInExpr(expr->m_UpdateBase.Get(), unit, targetStruct, targetCanonical, rankMap, resolvedSites,
                                 edits, seenSpans);
    for (const auto& arm : expr->m_Arms)
    {
        if (!arm)
        {
            continue;
        }
        if (arm->m_Pattern)
        {
            CollectStructSiteEditsInPattern(arm->m_Pattern.get(), unit, targetStruct, targetCanonical, rankMap,
                                            resolvedSites, edits, seenSpans);
        }
        for (const auto& subPat : arm->m_PayloadPatterns)
        {
            CollectStructSiteEditsInPattern(subPat.get(), unit, targetStruct, targetCanonical, rankMap, resolvedSites,
                                            edits, seenSpans);
        }
        for (const auto& alt : arm->m_Alternatives)
        {
            for (const auto& altPat : alt.m_PayloadPatterns)
            {
                CollectStructSiteEditsInPattern(altPat.get(), unit, targetStruct, targetCanonical, rankMap,
                                                resolvedSites, edits, seenSpans);
            }
        }
        CollectStructSiteEditsInExpr(arm->m_Guard.Get(), unit, targetStruct, targetCanonical, rankMap, resolvedSites,
                                     edits, seenSpans);
        CollectStructSiteEditsInExpr(arm->m_Expr.Get(), unit, targetStruct, targetCanonical, rankMap, resolvedSites,
                                     edits, seenSpans);
        CollectStructSiteEditsInStmt(arm->m_Body.Get(), unit, targetStruct, targetCanonical, rankMap, resolvedSites,
                                     edits, seenSpans);
    }
    if (expr->m_Kind == Expr::Kind::Initializer)
    {
        const bool k_Matched = resolvedSites
                                   ? PrefixHasResolvedSite(unit.m_Source->m_Text, expr->m_Span, *resolvedSites)
                                   : StructMatchesCanonical(unit, expr->m_Type, targetCanonical, targetStruct.m_Name);
        if (k_Matched)
        {
            TryRewriteBraceList(unit.m_Source->m_Text, expr->m_Span, expr->m_FieldNames, expr->m_FieldIndices,
                                targetStruct, rankMap, edits, seenSpans);
        }
    }
}

void CollectStructSiteEditsInStmt(const Stmt* stmt, const Unit& unit, const Structure& targetStruct,
                                  const std::string& targetCanonical,
                                  const std::unordered_map<std::string, size_t>& rankMap,
                                  const std::vector<Span>* resolvedSites,
                                  std::vector<std::pair<Span, std::string>>& edits,
                                  std::set<std::pair<size_t, size_t>>& seenSpans)
{
    if (!stmt || !unit.m_Source)
    {
        return;
    }
    if (stmt->m_Destructure)
    {
        const bool k_Matched =
            resolvedSites
                ? PrefixHasResolvedSite(unit.m_Source->m_Text, stmt->m_Span, *resolvedSites)
                : StructMatchesCanonical(unit, stmt->m_Destructure->m_Type, targetCanonical, targetStruct.m_Name);
        if (k_Matched)
        {
            TryRewriteBraceList(unit.m_Source->m_Text, stmt->m_Span, stmt->m_Destructure->m_Fields,
                                stmt->m_Destructure->m_Indices, targetStruct, rankMap, edits, seenSpans);
        }
    }
    CollectStructSiteEditsInExpr(stmt->m_Expr.Get(), unit, targetStruct, targetCanonical, rankMap, resolvedSites, edits,
                                 seenSpans);
    CollectStructSiteEditsInExpr(stmt->m_Condition.Get(), unit, targetStruct, targetCanonical, rankMap, resolvedSites,
                                 edits, seenSpans);
    CollectStructSiteEditsInExpr(stmt->m_Place.Get(), unit, targetStruct, targetCanonical, rankMap, resolvedSites,
                                 edits, seenSpans);
    for (const auto& child : stmt->m_Statements)
    {
        CollectStructSiteEditsInStmt(child.Get(), unit, targetStruct, targetCanonical, rankMap, resolvedSites, edits,
                                     seenSpans);
    }
    CollectStructSiteEditsInStmt(stmt->m_Body.Get(), unit, targetStruct, targetCanonical, rankMap, resolvedSites, edits,
                                 seenSpans);
    CollectStructSiteEditsInStmt(stmt->m_Otherwise.Get(), unit, targetStruct, targetCanonical, rankMap, resolvedSites,
                                 edits, seenSpans);
    CollectStructSiteEditsInStmt(stmt->m_Init.Get(), unit, targetStruct, targetCanonical, rankMap, resolvedSites, edits,
                                 seenSpans);
    CollectStructSiteEditsInStmt(stmt->m_Increment.Get(), unit, targetStruct, targetCanonical, rankMap, resolvedSites,
                                 edits, seenSpans);
}

auto ComputeStructReorderImpl(const Analysis& primaryAnalysis, const std::map<std::string, Document>& documents,
                              const WorkspaceIndex* workspace, const Unit& ownerUnit, const Structure& targetStruct,
                              const std::optional<std::vector<std::string>>& explicitOrder, bool documentChanges,
                              bool utf8, const std::function<bool(const std::string&)>& isEditable) -> RefactorResult
{
    RefactorResult res;
    if (!primaryAnalysis.m_Program || !ownerUnit.m_Source)
    {
        res.m_Error = "no checked program available";
        return res;
    }
    const auto k_OwnerKey = PathKey(Fs::path(ownerUnit.m_Source->m_Path));
    if (isEditable && !isEditable(k_OwnerKey))
    {
        res.m_Error = "cannot reorder struct declared outside the editable workspace";
        return res;
    }
    if (targetStruct.m_Fields.size() < 2)
    {
        res.m_Error = "struct must have at least two fields to reorder";
        return res;
    }
    if (targetStruct.m_CUnion || targetStruct.m_CLayout || targetStruct.m_Tuple || targetStruct.m_Distinct ||
        targetStruct.m_CEnum || targetStruct.m_COpaque || Layout::HasBitfields(targetStruct))
    {
        res.m_Error = "cannot safely reorder c struct, c union, tuple, distinct, opaque, or bitfield record";
        return res;
    }

    const size_t k_Count = targetStruct.m_Fields.size();
    std::vector<size_t> oldOrder(k_Count);
    for (size_t idx = 0; idx < k_Count; ++idx)
    {
        oldOrder[idx] = idx;
    }
    const auto k_OldLayout = ComputeOrderLayout(*primaryAnalysis.m_Program, targetStruct, oldOrder);
    if (!k_OldLayout)
    {
        res.m_Error = "layout information unavailable for struct fields";
        return res;
    }

    std::vector<size_t> newOrder;
    if (explicitOrder && !explicitOrder->empty())
    {
        if (explicitOrder->size() != k_Count)
        {
            res.m_Error = "explicit field order must list every field exactly once";
            return res;
        }
        std::set<size_t> used;
        for (const auto& name : *explicitOrder)
        {
            bool found = false;
            for (size_t idx = 0; idx < k_Count; ++idx)
            {
                if (targetStruct.m_Fields[idx].m_Name == name)
                {
                    if (!used.insert(idx).second)
                    {
                        res.m_Error = "duplicate field name in order: " + name;
                        return res;
                    }
                    newOrder.push_back(idx);
                    found = true;
                    break;
                }
            }
            if (!found)
            {
                res.m_Error = "unknown field name in order: " + name;
                return res;
            }
        }
    }
    else
    {
        // Optimal alignment-descending, then size-descending, preserving tie order.
        newOrder = oldOrder;
        std::stable_sort(newOrder.begin(), newOrder.end(),
                         [&](size_t a, size_t b)
                         {
                             const auto& fa = k_OldLayout->m_Fields[a].m_Storage;
                             const auto& fb = k_OldLayout->m_Fields[b].m_Storage;
                             if (fa.m_Align != fb.m_Align)
                             {
                                 return fa.m_Align > fb.m_Align;
                             }
                             if (fa.m_Size != fb.m_Size)
                             {
                                 return fa.m_Size > fb.m_Size;
                             }
                             return a < b;
                         });
    }

    bool orderChanged = false;
    for (size_t idx = 0; idx < k_Count; ++idx)
    {
        if (newOrder[idx] != idx)
        {
            orderChanged = true;
            break;
        }
    }
    if (!orderChanged)
    {
        res.m_Error = "struct fields are already in the requested order";
        return res;
    }

    const auto k_NewLayout = ComputeOrderLayout(*primaryAnalysis.m_Program, targetStruct, newOrder);
    if (!k_NewLayout)
    {
        res.m_Error = "failed to compute reordered struct layout";
        return res;
    }

    // Build rank map: fieldName -> new position.
    std::unordered_map<std::string, size_t> rankMap;
    auto orderArray = Json::Array();
    for (size_t newPos = 0; newPos < newOrder.size(); ++newPos)
    {
        const auto& fname = targetStruct.m_Fields[newOrder[newPos]].m_Name;
        rankMap.emplace(fname, newPos);
        orderArray.Push(Json::String(fname));
    }

    // Reorder field declarations inside `struct S { ... }`.
    const auto& ownerText = ownerUnit.m_Source->m_Text;
    const auto k_OpenBrace = ownerText.find('{', targetStruct.m_Span.m_Start);
    if (k_OpenBrace == std::string::npos || k_OpenBrace >= targetStruct.m_Span.m_End)
    {
        res.m_Error = "could not locate struct body braces";
        return res;
    }
    const auto k_CloseBrace = FindMatchingDelimiter(ownerText, k_OpenBrace, '{', '}');
    if (!k_CloseBrace || *k_CloseBrace > targetStruct.m_Span.m_End)
    {
        res.m_Error = "could not locate closing struct brace";
        return res;
    }

    std::vector<std::string> fieldTexts;
    fieldTexts.reserve(k_Count);
    bool lineOriented = true;
    for (size_t idx = 0; idx < k_Count; ++idx)
    {
        const Span k_FSpan = targetStruct.m_Fields[idx].m_Span;
        if (k_FSpan.m_End > ownerText.size() || k_FSpan.m_Start >= k_FSpan.m_End)
        {
            res.m_Error = "invalid field span in struct declaration";
            return res;
        }
        size_t sliceStart = k_FSpan.m_Start;
        size_t sliceEnd = k_FSpan.m_End;
        // Include trailing ';' or ',' on the same line.
        while (sliceEnd < *k_CloseBrace && (ownerText[sliceEnd] == ' ' || ownerText[sliceEnd] == '\t'))
        {
            ++sliceEnd;
        }
        if (sliceEnd < *k_CloseBrace && (ownerText[sliceEnd] == ';' || ownerText[sliceEnd] == ','))
        {
            ++sliceEnd;
        }
        const size_t k_Ls = LineStartAt(ownerText, sliceStart);
        bool onlyIndentBefore = true;
        for (size_t pos = k_Ls; pos < sliceStart; ++pos)
        {
            if (ownerText[pos] != ' ' && ownerText[pos] != '\t')
            {
                onlyIndentBefore = false;
                break;
            }
        }
        if (onlyIndentBefore)
        {
            sliceStart = k_Ls;
            const size_t k_Le = LineEndWithNewline(ownerText, sliceEnd);
            bool onlyTriviaAfter = true;
            for (size_t pos = sliceEnd; pos < k_Le; ++pos)
            {
                if (ownerText[pos] != ' ' && ownerText[pos] != '\t' && ownerText[pos] != '\r' && ownerText[pos] != '\n')
                {
                    onlyTriviaAfter = false;
                    break;
                }
            }
            if (onlyTriviaAfter && k_Le <= *k_CloseBrace + 1)
            {
                sliceEnd = k_Le;
            }
            else
            {
                lineOriented = false;
            }
        }
        else
        {
            lineOriented = false;
        }
        fieldTexts.push_back(ownerText.substr(sliceStart, sliceEnd - sliceStart));
    }

    Span declReplaceSpan;
    std::string declReplacement;
    if (lineOriented)
    {
        const size_t k_FirstStart = LineStartAt(ownerText, targetStruct.m_Fields.front().m_Span.m_Start);
        size_t lastEnd = targetStruct.m_Fields.back().m_Span.m_End;
        while (lastEnd < *k_CloseBrace && (ownerText[lastEnd] == ' ' || ownerText[lastEnd] == '\t'))
        {
            ++lastEnd;
        }
        if (lastEnd < *k_CloseBrace && (ownerText[lastEnd] == ';' || ownerText[lastEnd] == ','))
        {
            ++lastEnd;
        }
        lastEnd = LineEndWithNewline(ownerText, lastEnd);
        if (lastEnd > *k_CloseBrace)
        {
            lastEnd = *k_CloseBrace;
        }
        declReplaceSpan = {k_FirstStart, lastEnd};
        for (const size_t k_Idx : newOrder)
        {
            declReplacement += fieldTexts[k_Idx];
            if (!declReplacement.empty() && declReplacement.back() != '\n')
            {
                declReplacement += '\n';
            }
        }
    }
    else
    {
        declReplaceSpan = {k_OpenBrace + 1, *k_CloseBrace};
        declReplacement = " ";
        for (size_t idx = 0; idx < newOrder.size(); ++idx)
        {
            if (idx > 0)
            {
                declReplacement += ' ';
            }
            declReplacement += TrimmedView(fieldTexts[newOrder[idx]]);
        }
        declReplacement += ' ';
    }

    const std::string k_TargetCanonical = !targetStruct.m_Type.m_Name.Empty()
                                              ? StripGenericsName(targetStruct.m_Type.m_Name.Str())
                                              : (ownerUnit.m_Module.m_Name + "." + targetStruct.m_Name);

    std::vector<FileEditBatch> batches;
    batches.push_back({ownerUnit.m_Source->m_Path, &ownerUnit.m_Source->m_Text, {{declReplaceSpan, declReplacement}}});

    // Scan all units in primary analysis + all open documents for initializers & destructuring patterns.
    std::set<std::string> visitedUnits;
    std::vector<const Unit*> allUnits;
    const auto k_CollectUnits = [&](const Program& prog)
    {
        for (const auto& u : prog.m_Units)
        {
            if (!u || !u->m_Source)
            {
                continue;
            }
            const auto k_Key = PathKey(Fs::path(u->m_Source->m_Path));
            if (visitedUnits.insert(k_Key).second)
            {
                allUnits.push_back(u.get());
            }
        }
    };
    k_CollectUnits(*primaryAnalysis.m_Program);
    for (const auto& [k_DocKey, k_Doc] : documents)
    {
        (void)k_DocKey;
        if (k_Doc.m_Analysis && k_Doc.m_Analysis->m_Program && k_Doc.m_Analysis->m_Version == k_Doc.m_Version)
        {
            k_CollectUnits(*k_Doc.m_Analysis->m_Program);
        }
    }

    // Scan closed workspace files using semantically resolved site spans from workspace->Sites().
    std::vector<std::unique_ptr<Unit>> parsedWorkspaceUnits;
    std::vector<std::unique_ptr<Source>> parsedWorkspaceSources;
    std::unordered_map<std::string, std::vector<Span>> resolvedSitesByFile;
    if (workspace)
    {
        const Span k_DeclSpan = StructureSelectionSpan(ownerUnit, targetStruct);
        if (k_DeclSpan.m_End > k_DeclSpan.m_Start)
        {
            const std::string k_StructIdentity = DeclarationIdentity(k_OwnerKey, k_DeclSpan);
            if (const auto* sites = workspace->Sites(k_StructIdentity))
            {
                std::unordered_map<uint32_t, std::vector<Span>> byFileId;
                for (const auto& site : *sites)
                {
                    if (!site.m_Declaration && site.m_File < workspace->m_Files.size())
                    {
                        byFileId[site.m_File].push_back(site.m_Span);
                    }
                }
                for (auto& [k_FileId, spans] : byFileId)
                {
                    const auto& file = workspace->m_Files[k_FileId];
                    if (!file.m_Text || visitedUnits.contains(file.m_Key))
                    {
                        continue;
                    }
                    if (isEditable && !isEditable(file.m_Key))
                    {
                        res.m_Error = "cannot edit struct usage outside the editable workspace: " + file.m_Path;
                        return res;
                    }
                    auto src = std::make_unique<Source>(Source{file.m_Path, *file.m_Text, {}});
                    auto unit = std::make_unique<Unit>();
                    if (TryValidateLexParse(*src, nullptr, {}, unit->m_Module))
                    {
                        unit->m_Source = src.get();
                        visitedUnits.insert(file.m_Key);
                        resolvedSitesByFile.emplace(file.m_Key, std::move(spans));
                        allUnits.push_back(unit.get());
                        parsedWorkspaceSources.push_back(std::move(src));
                        parsedWorkspaceUnits.push_back(std::move(unit));
                    }
                }
            }
        }
    }

    for (const auto* u : allUnits)
    {
        const auto k_UnitKey = PathKey(Fs::path(u->m_Source->m_Path));
        const auto k_SiteIt = resolvedSitesByFile.find(k_UnitKey);
        const std::vector<Span>* resolvedSites = k_SiteIt != resolvedSitesByFile.end() ? &k_SiteIt->second : nullptr;
        std::vector<std::pair<Span, std::string>> unitEdits;
        std::set<std::pair<size_t, size_t>> seenSpans;
        for (const auto& fn : u->m_Module.m_Functions)
        {
            CollectStructSiteEditsInStmt(fn.m_Body.Get(), *u, targetStruct, k_TargetCanonical, rankMap, resolvedSites,
                                         unitEdits, seenSpans);
        }
        for (const auto& c : u->m_Module.m_Constants)
        {
            CollectStructSiteEditsInExpr(c.m_Expr.Get(), *u, targetStruct, k_TargetCanonical, rankMap, resolvedSites,
                                         unitEdits, seenSpans);
        }
        for (const auto& g : u->m_Module.m_Globals)
        {
            CollectStructSiteEditsInExpr(g.m_Initializer.Get(), *u, targetStruct, k_TargetCanonical, rankMap,
                                         resolvedSites, unitEdits, seenSpans);
        }
        if (!unitEdits.empty())
        {
            if (isEditable && !isEditable(k_UnitKey))
            {
                res.m_Error = "cannot edit struct usage outside the editable workspace: " + u->m_Source->m_Path;
                return res;
            }
            batches.push_back({u->m_Source->m_Path, &u->m_Source->m_Text, std::move(unitEdits)});
        }
    }

    const uint64_t k_Savings =
        k_OldLayout->m_Size > k_NewLayout->m_Size ? k_OldLayout->m_Size - k_NewLayout->m_Size : 0;
    res.m_Ok = true;
    res.m_Kind = "refactor.rewrite";
    res.m_Title = k_Savings > 0 ? "Reorder fields of `" + targetStruct.m_Name + "` (save " + std::to_string(k_Savings) +
                                      (k_Savings == 1 ? " byte)" : " bytes)")
                                : "Reorder fields of `" + targetStruct.m_Name + "`";
    res.m_Edit = BuildWorkspaceEditJson(batches, documents, documentChanges, utf8);
    res.m_Metadata = Json::Object()
                         .Set("structName", Json::String(targetStruct.m_Name))
                         .Set("oldSize", Json::Number(static_cast<int64_t>(k_OldLayout->m_Size)))
                         .Set("newSize", Json::Number(static_cast<int64_t>(k_NewLayout->m_Size)))
                         .Set("oldAlign", Json::Number(static_cast<int64_t>(k_OldLayout->m_Align)))
                         .Set("newAlign", Json::Number(static_cast<int64_t>(k_NewLayout->m_Align)))
                         .Set("oldPadding", Json::Number(static_cast<int64_t>(k_OldLayout->m_Padding)))
                         .Set("newPadding", Json::Number(static_cast<int64_t>(k_NewLayout->m_Padding)))
                         .Set("savingsBytes", Json::Number(static_cast<int64_t>(k_Savings)))
                         .Set("fieldOrder", std::move(orderArray));
    return res;
}

struct ChangeParamSpec
{
    std::string m_Name;
    std::string m_Type;
    int m_OldIndex = -1;
    std::string m_DefaultValue;
};

auto ComputeChangeSignatureImpl(const Analysis& analysis, const std::map<std::string, Document>& documents,
                                const WorkspaceIndex* workspace, const Unit& ownerUnit, const Function& targetFn,
                                const std::optional<std::string>& newNameOpt,
                                const std::vector<ChangeParamSpec>& newParams, bool documentChanges, bool utf8,
                                const std::function<bool(const std::string&)>& isEditable) -> RefactorResult
{
    RefactorResult res;
    if (!ownerUnit.m_Source || targetFn.m_Test || targetFn.m_Closure || !targetFn.m_DestructorTarget.empty())
    {
        res.m_Error = "cannot change signature of this declaration";
        return res;
    }
    const auto k_OwnerKeyCheck = PathKey(Fs::path(ownerUnit.m_Source->m_Path));
    if (isEditable && !isEditable(k_OwnerKeyCheck))
    {
        res.m_Error = "cannot change signature of declaration outside the editable workspace";
        return res;
    }
    const auto k_DeclSpan = Describe(ownerUnit, targetFn).m_Declaration;
    if (k_DeclSpan.m_End <= k_DeclSpan.m_Start)
    {
        res.m_Error = "function declaration span unavailable";
        return res;
    }
    const auto& ownerText = ownerUnit.m_Source->m_Text;
    const auto k_HeaderParens = FindCallParens(ownerText, k_DeclSpan.m_End);
    if (!k_HeaderParens)
    {
        res.m_Error = "could not locate function parameter list";
        return res;
    }

    const std::string k_OldFull = targetFn.m_Name;
    const auto k_Dot = k_OldFull.rfind('.');
    const std::string k_OldShort = k_Dot == std::string::npos ? k_OldFull : k_OldFull.substr(k_Dot + 1);
    const std::string k_NewShort = newNameOpt && !newNameOpt->empty() ? *newNameOpt : k_OldShort;
    if (!ValidIdentifier(k_NewShort))
    {
        res.m_Error = "invalid function name: " + k_NewShort;
        return res;
    }

    const bool k_HasSelf = !targetFn.m_Parameters.empty() && targetFn.m_Parameters.front().m_Name == "self";
    const bool k_ParamsIncludeSelf =
        !newParams.empty() && (newParams.front().m_OldIndex == 0 || newParams.front().m_Name == "self");
    const bool k_PreserveSelf = k_HasSelf && !k_ParamsIncludeSelf;

    // Validate new parameter specs.
    std::vector<ChangeParamSpec> finalParams;
    if (k_PreserveSelf)
    {
        ChangeParamSpec selfSpec;
        selfSpec.m_Name = "self";
        selfSpec.m_Type = FormatTypeForUnit(targetFn.m_Parameters.front().m_Type, ownerUnit);
        selfSpec.m_OldIndex = 0;
        finalParams.push_back(std::move(selfSpec));
    }
    std::set<std::string> seenParamNames;
    for (const auto& sp : newParams)
    {
        if (!ValidIdentifier(sp.m_Name))
        {
            res.m_Error = "invalid parameter name: " + sp.m_Name;
            return res;
        }
        if (!seenParamNames.insert(sp.m_Name).second)
        {
            res.m_Error = "duplicate parameter name: " + sp.m_Name;
            return res;
        }
        ChangeParamSpec resolved = sp;
        if (resolved.m_OldIndex >= 0)
        {
            if (static_cast<size_t>(resolved.m_OldIndex) >= targetFn.m_Parameters.size())
            {
                res.m_Error = "oldIndex out of range for parameter: " + resolved.m_Name;
                return res;
            }
            if (resolved.m_Type.empty())
            {
                resolved.m_Type = FormatTypeForUnit(
                    targetFn.m_Parameters[static_cast<size_t>(resolved.m_OldIndex)].m_Type, ownerUnit);
            }
        }
        else
        {
            if (resolved.m_Type.empty())
            {
                res.m_Error = "new parameter requires a type: " + resolved.m_Name;
                return res;
            }
            if (resolved.m_DefaultValue.empty())
            {
                res.m_Error = "new parameter requires a defaultValue for call sites: " + resolved.m_Name;
                return res;
            }
        }
        finalParams.push_back(std::move(resolved));
    }

    // Build edits for the declaration file.
    std::vector<FileEditBatch> batches;
    std::vector<std::pair<Span, std::string>> declEdits;
    if (k_NewShort != k_OldShort)
    {
        declEdits.emplace_back(k_DeclSpan, k_NewShort);
    }

    // Render updated declaration parameter list.
    const bool k_OmitImplicitSelf = HasSynthesizedSelfParam(targetFn) && k_PreserveSelf;
    std::string newParamText;
    bool first = true;
    for (const auto& sp : finalParams)
    {
        if (k_OmitImplicitSelf && sp.m_OldIndex == 0 && sp.m_Name == "self")
        {
            continue;
        }
        if (!first)
        {
            newParamText += ", ";
        }
        first = false;
        if (sp.m_OldIndex >= 0)
        {
            const auto& orig = targetFn.m_Parameters[static_cast<size_t>(sp.m_OldIndex)];
            if (orig.m_Params)
            {
                newParamText += "params ";
            }
            if (orig.m_Pinning)
            {
                newParamText += "pin ";
            }
            if (orig.m_MutableBinding)
            {
                newParamText += "var ";
            }
        }
        newParamText += sp.m_Name + ": " + sp.m_Type;
    }
    declEdits.emplace_back(Span{k_HeaderParens->first + 1, k_HeaderParens->second}, newParamText);

    // Update renamed parameter uses inside the function body.
    const auto k_OwnerKey = PathKey(Fs::path(ownerUnit.m_Source->m_Path));
    for (const auto& sp : finalParams)
    {
        if (sp.m_OldIndex < 0)
        {
            continue;
        }
        const auto& orig = targetFn.m_Parameters[static_cast<size_t>(sp.m_OldIndex)];
        if (sp.m_Name == orig.m_Name)
        {
            continue;
        }
        const Span k_ParamDecl = orig.m_Span;
        if (k_ParamDecl.m_End <= k_ParamDecl.m_Start)
        {
            continue;
        }
        const auto k_ScanParamRefs = [&](const ResolutionIndex& idx)
        {
            for (const auto& ref : idx.m_References)
            {
                if (ref.m_Kind != SymbolReference::Kind::Local || ref.m_Target.empty())
                {
                    continue;
                }
                if (PathKey(Fs::path(ref.m_Target)) != k_OwnerKey)
                {
                    continue;
                }
                if (ref.m_Declaration.m_Start == k_ParamDecl.m_Start && ref.m_Declaration.m_End == k_ParamDecl.m_End &&
                    !(ref.m_Span.m_Start == k_ParamDecl.m_Start && ref.m_Span.m_End == k_ParamDecl.m_End))
                {
                    declEdits.emplace_back(ref.m_Span, sp.m_Name);
                }
            }
        };
        k_ScanParamRefs(analysis.m_Index);
        if (const auto k_Open = documents.find(k_OwnerKey);
            k_Open != documents.end() && k_Open->second.m_Analysis && k_Open->second.m_Analysis.get() != &analysis &&
            k_Open->second.m_Analysis->m_Version == k_Open->second.m_Version)
        {
            k_ScanParamRefs(k_Open->second.m_Analysis->m_Index);
        }
    }
    batches.push_back({ownerUnit.m_Source->m_Path, &ownerText, std::move(declEdits)});

    // Gather all call sites across workspace index + analysis + open documents.
    struct CallSite
    {
        std::string m_Path;
        std::string m_Key;
        const std::string* m_Text = nullptr;
        Span m_Span;
    };
    std::vector<CallSite> callSites;
    std::set<std::tuple<std::string, size_t, size_t>> seenCalls;
    std::map<std::string, const std::string*> textsByKey;
    textsByKey.emplace(k_OwnerKey, &ownerText);
    if (analysis.m_Program)
    {
        for (const auto& u : analysis.m_Program->m_Units)
        {
            if (u && u->m_Source)
            {
                textsByKey.try_emplace(PathKey(Fs::path(u->m_Source->m_Path)), &u->m_Source->m_Text);
            }
        }
    }
    for (const auto& [k_DocKey, k_Doc] : documents)
    {
        textsByKey[k_DocKey] = &k_Doc.m_Text;
        if (k_Doc.m_Analysis && k_Doc.m_Analysis->m_Program)
        {
            for (const auto& u : k_Doc.m_Analysis->m_Program->m_Units)
            {
                if (u && u->m_Source)
                {
                    textsByKey.try_emplace(PathKey(Fs::path(u->m_Source->m_Path)), &u->m_Source->m_Text);
                }
            }
        }
    }
    const auto k_AddCall =
        [&](const std::string& path, const std::string& fileKey, const std::string* fileText, Span span)
    {
        if (!fileText ||
            (fileKey == k_OwnerKey && span.m_Start == k_DeclSpan.m_Start && span.m_End == k_DeclSpan.m_End))
        {
            return;
        }
        if (seenCalls.emplace(fileKey, span.m_Start, span.m_End).second)
        {
            callSites.push_back({path, fileKey, fileText, span});
        }
    };
    const auto k_Identity = DeclarationIdentity(k_OwnerKey, k_DeclSpan);
    if (workspace)
    {
        if (const auto* sites = workspace->Sites(k_Identity))
        {
            for (const auto& site : *sites)
            {
                if (!site.m_Declaration && site.m_File < workspace->m_Files.size())
                {
                    const auto& file = workspace->m_Files[site.m_File];
                    const auto k_TextIt = textsByKey.find(file.m_Key);
                    const std::string* fText =
                        k_TextIt != textsByKey.end() ? k_TextIt->second : (file.m_Text ? file.m_Text.get() : nullptr);
                    k_AddCall(file.m_Path, file.m_Key, fText, site.m_Span);
                }
            }
        }
    }
    const auto k_ScanRefs = [&](const ResolutionIndex& idx)
    {
        for (const auto& ref : idx.m_References)
        {
            if (ref.m_Target.empty() || ref.m_Declaration.m_Start != k_DeclSpan.m_Start ||
                ref.m_Declaration.m_End != k_DeclSpan.m_End)
            {
                continue;
            }
            if (PathKey(Fs::path(ref.m_Target)) != k_OwnerKey)
            {
                continue;
            }
            const auto k_FileKey = PathKey(Fs::path(ref.m_File));
            const auto k_TextIt = textsByKey.find(k_FileKey);
            if (k_TextIt != textsByKey.end())
            {
                k_AddCall(ref.m_File, k_FileKey, k_TextIt->second, ref.m_Span);
            }
        }
    };
    k_ScanRefs(analysis.m_Index);
    for (const auto& [k_DocKey, k_Doc] : documents)
    {
        (void)k_DocKey;
        if (k_Doc.m_Analysis && k_Doc.m_Analysis.get() != &analysis && k_Doc.m_Analysis->m_Version == k_Doc.m_Version)
        {
            k_ScanRefs(k_Doc.m_Analysis->m_Index);
        }
    }

    size_t updatedCalls = 0;
    for (const auto& site : callSites)
    {
        if (isEditable && !isEditable(site.m_Key))
        {
            res.m_Error = "cannot edit call site outside the editable workspace: " + site.m_Path;
            return res;
        }
        const auto& callText = *site.m_Text;
        std::vector<std::pair<Span, std::string>> callEdits;
        if (k_NewShort != k_OldShort)
        {
            callEdits.emplace_back(site.m_Span, k_NewShort);
        }
        if (const auto k_Parens = FindCallParens(callText, site.m_Span.m_End))
        {
            const auto k_ArgSpans = SplitTopLevelComma(callText, k_Parens->first, k_Parens->second);
            const bool k_IsMethod = IsMethodCallSite(callText, site.m_Span.m_Start) && k_HasSelf;
            std::string rebuiltArgs;
            bool firstArg = true;
            for (const auto& sp : finalParams)
            {
                if (k_IsMethod && sp.m_OldIndex == 0)
                {
                    continue; // receiver stays before `.`
                }
                std::string argText;
                if (sp.m_OldIndex >= 0)
                {
                    const int k_ArgIdx = k_IsMethod ? sp.m_OldIndex - 1 : sp.m_OldIndex;
                    if (k_ArgIdx >= 0 && static_cast<size_t>(k_ArgIdx) < k_ArgSpans.size())
                    {
                        const Span k_AS = k_ArgSpans[static_cast<size_t>(k_ArgIdx)];
                        argText = callText.substr(k_AS.m_Start, k_AS.m_End - k_AS.m_Start);
                    }
                    else if (!sp.m_DefaultValue.empty())
                    {
                        argText = sp.m_DefaultValue;
                    }
                    else
                    {
                        continue; // trailing default omitted at call site
                    }
                }
                else
                {
                    argText = sp.m_DefaultValue;
                }
                if (!firstArg)
                {
                    rebuiltArgs += ", ";
                }
                firstArg = false;
                rebuiltArgs += argText;
            }
            callEdits.emplace_back(Span{k_Parens->first + 1, k_Parens->second}, std::move(rebuiltArgs));
            ++updatedCalls;
        }
        if (!callEdits.empty())
        {
            batches.push_back({site.m_Path, site.m_Text, std::move(callEdits)});
        }
    }

    res.m_Ok = true;
    res.m_Kind = "refactor.rewrite";
    res.m_Title = "Change signature of `" + k_OldShort + "`";
    res.m_Edit = BuildWorkspaceEditJson(batches, documents, documentChanges, utf8);
    res.m_Metadata = Json::Object()
                         .Set("oldName", Json::String(k_OldShort))
                         .Set("newName", Json::String(k_NewShort))
                         .Set("updatedCallSites", Json::Number(static_cast<int64_t>(updatedCalls)));
    return res;
}

auto FindFunctionTargetAt(const Analysis& analysis, size_t offset, const std::optional<SymbolReference>& resolved)
    -> std::pair<const Unit*, const Function*>
{
    if (!analysis.m_Program || !analysis.m_Source)
    {
        return {nullptr, nullptr};
    }
    if (resolved &&
        (resolved->m_Kind == SymbolReference::Kind::Function || resolved->m_Kind == SymbolReference::Kind::Method))
    {
        if (const auto k_Callee = FunctionAt(*analysis.m_Program, *resolved);
            k_Callee && k_Callee->m_Owner && k_Callee->m_Function)
        {
            return {k_Callee->m_Owner, k_Callee->m_Function};
        }
    }
    const auto k_Key = PathKey(Fs::path(analysis.m_Source->m_Path));
    if (const auto* root = FindUnitByKey(*analysis.m_Program, k_Key))
    {
        for (const auto& fn : root->m_Module.m_Functions)
        {
            if (fn.m_Closure || fn.m_Test || fn.m_Placeholder)
            {
                continue;
            }
            const auto k_Decl = Describe(*root, fn).m_Declaration;
            if (k_Decl.m_End > k_Decl.m_Start && k_Decl.m_Start <= offset && offset <= k_Decl.m_End)
            {
                return {root, &fn};
            }
        }
    }
    return {nullptr, nullptr};
}

auto FindStructTargetAt(const Analysis& analysis, size_t offset, const std::optional<SymbolReference>& resolved)
    -> std::pair<const Unit*, const Structure*>
{
    if (!analysis.m_Program || !analysis.m_Source)
    {
        return {nullptr, nullptr};
    }
    if (resolved && resolved->m_Kind == SymbolReference::Kind::Structure && !resolved->m_Target.empty())
    {
        const auto k_Key = PathKey(Fs::path(resolved->m_Target));
        if (const auto* owner = FindUnitByKey(*analysis.m_Program, k_Key))
        {
            for (const auto& s : owner->m_Module.m_Structures)
            {
                const auto k_Decl = StructureSelectionSpan(*owner, s);
                if (k_Decl.m_Start == resolved->m_Declaration.m_Start && k_Decl.m_End == resolved->m_Declaration.m_End)
                {
                    return {owner, &s};
                }
            }
        }
    }
    const auto k_Key = PathKey(Fs::path(analysis.m_Source->m_Path));
    if (const auto* root = FindUnitByKey(*analysis.m_Program, k_Key))
    {
        for (const auto& s : root->m_Module.m_Structures)
        {
            if (s.m_Tuple || s.m_Closure || s.m_Placeholder || s.m_InstanceOf)
            {
                continue;
            }
            const auto k_Decl = StructureSelectionSpan(*root, s);
            if (k_Decl.m_End > k_Decl.m_Start && k_Decl.m_Start <= offset && offset <= k_Decl.m_End)
            {
                return {root, &s};
            }
        }
    }
    return {nullptr, nullptr};
}

auto BuildActionJson(const RefactorResult& result) -> Json
{
    return Json::Object()
        .Set("title", Json::String(result.m_Title))
        .Set("kind", Json::String(result.m_Kind))
        .Set("edit", result.m_Edit);
}
} // namespace

auto CodeActionKindAllowed(const std::vector<std::string>& onlyKinds, std::string_view kind) -> bool
{
    if (onlyKinds.empty())
    {
        return true;
    }
    for (const auto& prefix : onlyKinds)
    {
        if (kind == prefix || (kind.size() > prefix.size() && kind.starts_with(prefix) && kind[prefix.size()] == '.'))
        {
            return true;
        }
    }
    return false;
}

auto ComputeExtractFunction(const Analysis& analysis, const Document& document, size_t from, size_t to,
                            const std::optional<std::string>& requestedName, bool documentChanges, bool utf8,
                            const std::function<bool(const std::string&)>& isEditable) -> RefactorResult
{
    RefactorResult res;
    if (!analysis.m_Source || !analysis.m_Program)
    {
        res.m_Error = "no checked program available";
        return res;
    }
    if (isEditable && !isEditable(document.m_Key))
    {
        res.m_Error = "cannot extract function outside the editable workspace";
        return res;
    }
    const auto& text = analysis.m_Source->m_Text;
    const Span k_Trimmed = TrimSpan(text, {from, to});
    if (k_Trimmed.m_End <= k_Trimmed.m_Start)
    {
        res.m_Error = "selection is empty";
        return res;
    }
    const auto k_RootKey = PathKey(Fs::path(analysis.m_Source->m_Path));
    const auto* root = FindUnitByKey(*analysis.m_Program, k_RootKey);
    if (!root)
    {
        res.m_Error = "unit not found in checked program";
        return res;
    }

    std::optional<ExtractMatch> match;
    for (const auto& fn : root->m_Module.m_Functions)
    {
        if (fn.m_Closure || fn.m_Instance || fn.m_Placeholder || !fn.m_Body)
        {
            continue;
        }
        if (fn.m_Span.m_Start <= k_Trimmed.m_Start && k_Trimmed.m_End <= fn.m_Span.m_End)
        {
            match = FindExtractMatchInStmt(fn.m_Body.Get(), k_Trimmed, text, &fn);
            if (match)
            {
                break;
            }
        }
    }
    if (!match || !match->m_Function)
    {
        res.m_Error = "selection must match a complete expression or consecutive statements inside a function body";
        return res;
    }

    const auto& enclosing = *match->m_Function;
    std::map<int, LocalMeta> allLocals;
    for (const auto& param : enclosing.m_Parameters)
    {
        if (param.m_Symbol >= 0)
        {
            allLocals[param.m_Symbol] = {param.m_Symbol,         param.m_Name, param.m_Type,
                                         param.m_MutableBinding, true,         param.m_Span};
        }
    }
    CollectLocalsInStmt(enclosing.m_Body.Get(), allLocals);

    UsageInfo usage;
    if (match->m_Expr)
    {
        WalkUsageExpr(match->m_Expr, usage);
    }
    else
    {
        for (const auto* s : match->m_Stmts)
        {
            WalkUsageStmt(s, usage);
        }
    }

    // Free locals: referenced inside selection, not defined inside selection.
    struct ParamPlan
    {
        int m_Symbol = -1;
        std::string m_Name;
        std::string m_TypeText;
        std::string m_CallArg;
        std::string m_DerefPrefix; // "" or "*" when wrapped in &mut
    };
    std::vector<ParamPlan> paramPlans;
    auto paramMetaArray = Json::Array();
    for (const int k_Sym : usage.m_UseOrder)
    {
        if (usage.m_Defined.contains(k_Sym))
        {
            continue;
        }
        const auto k_LocalIt = allLocals.find(k_Sym);
        if (k_LocalIt == allLocals.end() || k_LocalIt->second.m_Name.empty())
        {
            continue;
        }
        const auto& meta = k_LocalIt->second;
        ParamPlan plan;
        plan.m_Symbol = k_Sym;
        plan.m_Name = meta.m_Name;
        const bool k_Mutated = usage.m_Mutated.contains(k_Sym);
        const bool k_AlreadyRef = meta.m_Type.Reference();
        const std::string k_BaseType = FormatTypeForUnit(meta.m_Type, *root);
        if (k_Mutated && !k_AlreadyRef)
        {
            plan.m_TypeText = "&mut " + k_BaseType;
            plan.m_CallArg = "&mut " + meta.m_Name;
            plan.m_DerefPrefix = "*";
        }
        else if (!k_Mutated && !k_AlreadyRef && !IsPrimitiveCopyType(meta.m_Type))
        {
            const std::set<int> k_Probe{k_Sym};
            std::set<int> usedAfter;
            CollectUsedAfter(enclosing.m_Body.Get(), match->m_ReplaceSpan.m_End, k_Probe, usedAfter);
            if (usedAfter.contains(k_Sym))
            {
                plan.m_TypeText = "&" + k_BaseType;
                plan.m_CallArg = "&" + meta.m_Name;
                plan.m_DerefPrefix = "*";
            }
            else
            {
                plan.m_TypeText = k_BaseType;
                plan.m_CallArg = meta.m_Name;
            }
        }
        else
        {
            plan.m_TypeText = k_BaseType;
            plan.m_CallArg = meta.m_Name;
        }
        paramMetaArray.Push(
            Json::Object().Set("name", Json::String(plan.m_Name)).Set("type", Json::String(plan.m_TypeText)));
        paramPlans.push_back(std::move(plan));
    }

    // Determine live-out locals / return type.
    std::vector<LocalMeta> liveOuts;
    if (!match->m_Expr && !usage.m_HasReturn && !usage.m_Defined.empty())
    {
        std::set<int> liveOutSet;
        CollectUsedAfter(enclosing.m_Body.Get(), match->m_ReplaceSpan.m_End, usage.m_Defined, liveOutSet);
        for (const int k_Sym : liveOutSet)
        {
            if (const auto k_It = allLocals.find(k_Sym); k_It != allLocals.end() && !k_It->second.m_Name.empty())
            {
                liveOuts.push_back(k_It->second);
            }
        }
    }

    const std::string k_NewName = MakeUniqueExtractedName(*root, enclosing, requestedName);
    std::string returnTypeText;
    bool returnsValue = false;
    if (match->m_Expr)
    {
        if (!IsVoidType(match->m_Expr->m_Type))
        {
            returnTypeText = FormatTypeForUnit(match->m_Expr->m_Type, *root);
            returnsValue = true;
        }
    }
    else if (usage.m_HasReturn)
    {
        if (usage.m_HasConditionalReturn || usage.m_ReturnCount > 1 || match->m_Stmts.empty() ||
            match->m_Stmts.back()->m_Kind != Stmt::Kind::Return)
        {
            res.m_Error = "cannot extract selection containing conditional or early return";
            return res;
        }
        if (!IsVoidType(usage.m_ReturnType))
        {
            returnTypeText = FormatTypeForUnit(usage.m_ReturnType, *root);
            returnsValue = true;
        }
        else if (match->m_ReplaceSpan.m_End < TrimSpan(text, enclosing.m_Body->m_Span).m_End)
        {
            // Check if there are statements remaining after this void `return;`.
            const size_t k_After = match->m_ReplaceSpan.m_End;
            const size_t k_BodyEnd = TrimSpan(text, enclosing.m_Body->m_Span).m_End;
            const size_t k_NextNonWs = [&]()
            {
                size_t p = k_After;
                while (p < k_BodyEnd && std::isspace(static_cast<unsigned char>(text[p])))
                {
                    ++p;
                }
                return p;
            }();
            if (k_NextNonWs < k_BodyEnd && text[k_NextNonWs] != '}')
            {
                res.m_Error = "cannot extract selection containing early void return";
                return res;
            }
        }
    }
    else if (liveOuts.size() == 1)
    {
        returnTypeText = FormatTypeForUnit(liveOuts[0].m_Type, *root);
        returnsValue = true;
    }
    else if (liveOuts.size() > 1)
    {
        returnTypeText = "(";
        for (size_t idx = 0; idx < liveOuts.size(); ++idx)
        {
            if (idx > 0)
            {
                returnTypeText += ", ";
            }
            returnTypeText += FormatTypeForUnit(liveOuts[idx].m_Type, *root);
        }
        returnTypeText += ')';
        returnsValue = true;
    }

    // Rewrite references inside the extracted snippet for any parameter passed by & / &mut.
    std::string bodySnippet =
        text.substr(match->m_ReplaceSpan.m_Start, match->m_ReplaceSpan.m_End - match->m_ReplaceSpan.m_Start);
    std::vector<std::pair<Span, std::string>> localRewrites;
    std::set<std::pair<size_t, size_t>> seenRewrites;
    for (const auto& plan : paramPlans)
    {
        if (plan.m_DerefPrefix.empty())
        {
            continue;
        }
        const auto k_LocalIt = allLocals.find(plan.m_Symbol);
        if (k_LocalIt == allLocals.end())
        {
            continue;
        }
        const Span k_OwnerDecl = k_LocalIt->second.m_DeclSpan;
        for (const auto& ref : analysis.m_Index.m_References)
        {
            if (ref.m_Kind != SymbolReference::Kind::Local || ref.m_File != analysis.m_Source->m_Path)
            {
                continue;
            }
            if (ref.m_Span.m_Start < match->m_ReplaceSpan.m_Start || ref.m_Span.m_End > match->m_ReplaceSpan.m_End)
            {
                continue;
            }
            if (k_OwnerDecl.m_End > k_OwnerDecl.m_Start &&
                (ref.m_Declaration.m_Start < k_OwnerDecl.m_Start || ref.m_Declaration.m_End > k_OwnerDecl.m_End))
            {
                continue;
            }
            const std::string k_Spelled = text.substr(ref.m_Span.m_Start, ref.m_Span.m_End - ref.m_Span.m_Start);
            if (k_Spelled != plan.m_Name)
            {
                continue;
            }
            // Skip deref on receiver of member access (Agni auto-derefs `.`).
            size_t afterRef = ref.m_Span.m_End;
            while (afterRef < text.size() && std::isspace(static_cast<unsigned char>(text[afterRef])))
            {
                ++afterRef;
            }
            if (afterRef < text.size() && text[afterRef] == '.')
            {
                continue;
            }
            const size_t k_RelStart = ref.m_Span.m_Start - match->m_ReplaceSpan.m_Start;
            const size_t k_RelEnd = ref.m_Span.m_End - match->m_ReplaceSpan.m_Start;
            if (!seenRewrites.emplace(k_RelStart, k_RelEnd).second)
            {
                continue;
            }
            localRewrites.emplace_back(Span{k_RelStart, k_RelEnd}, "(*" + plan.m_Name + ")");
        }
    }
    std::sort(localRewrites.begin(), localRewrites.end(),
              [](const auto& a, const auto& b)
              {
                  return a.first.m_Start > b.first.m_Start;
              });
    for (const auto& [k_RelSpan, k_Rep] : localRewrites)
    {
        if (k_RelSpan.m_End <= bodySnippet.size() && k_RelSpan.m_Start <= k_RelSpan.m_End)
        {
            bodySnippet.replace(k_RelSpan.m_Start, k_RelSpan.m_End - k_RelSpan.m_Start, k_Rep);
        }
    }

    // Build generated function definition.
    std::string generated = "fn " + k_NewName + "(";
    for (size_t idx = 0; idx < paramPlans.size(); ++idx)
    {
        if (idx > 0)
        {
            generated += ", ";
        }
        generated += paramPlans[idx].m_Name + ": " + paramPlans[idx].m_TypeText;
    }
    generated += ')';
    if (returnsValue)
    {
        generated += ": " + returnTypeText;
    }
    generated += " {\n";
    if (match->m_Expr)
    {
        generated += returnsValue ? "    return " + bodySnippet + ";\n" : "    " + bodySnippet + ";\n";
    }
    else
    {
        // Re-indent snippet cleanly with 4 spaces.
        size_t pos = 0;
        while (pos < bodySnippet.size())
        {
            const size_t k_Nl = bodySnippet.find('\n', pos);
            const size_t k_LineEnd = k_Nl == std::string::npos ? bodySnippet.size() : k_Nl;
            const std::string_view k_Line = TrimmedView(std::string_view(bodySnippet).substr(pos, k_LineEnd - pos));
            if (!k_Line.empty())
            {
                generated += "    ";
                generated += k_Line;
                generated += '\n';
            }
            if (k_Nl == std::string::npos)
            {
                break;
            }
            pos = k_Nl + 1;
        }
        if (!usage.m_HasReturn && liveOuts.size() == 1)
        {
            generated += "    return " + liveOuts[0].m_Name + ";\n";
        }
        else if (!usage.m_HasReturn && liveOuts.size() > 1)
        {
            generated += "    return (";
            for (size_t idx = 0; idx < liveOuts.size(); ++idx)
            {
                if (idx > 0)
                {
                    generated += ", ";
                }
                generated += liveOuts[idx].m_Name;
            }
            generated += ");\n";
        }
    }
    generated += "}\n\n";

    // Build call expression/statement replacing selection.
    std::string callExpr = k_NewName + "(";
    for (size_t idx = 0; idx < paramPlans.size(); ++idx)
    {
        if (idx > 0)
        {
            callExpr += ", ";
        }
        callExpr += paramPlans[idx].m_CallArg;
    }
    callExpr += ')';

    std::string replacement;
    if (match->m_Expr)
    {
        replacement = callExpr;
    }
    else if (usage.m_HasReturn)
    {
        replacement = returnsValue ? "return " + callExpr + ";" : callExpr + ";";
    }
    else if (liveOuts.size() == 1)
    {
        replacement = (liveOuts[0].m_Mutable ? "var " : "let ") + liveOuts[0].m_Name + " = " + callExpr + ";";
    }
    else if (liveOuts.size() > 1)
    {
        replacement = "let (";
        for (size_t idx = 0; idx < liveOuts.size(); ++idx)
        {
            if (idx > 0)
            {
                replacement += ", ";
            }
            replacement += liveOuts[idx].m_Name;
        }
        replacement += ") = " + callExpr + ";";
    }
    else
    {
        replacement = callExpr + ";";
    }

    const size_t k_InsertAt = LineStartAt(text, enclosing.m_Span.m_Start);
    std::vector<FileEditBatch> batches;
    batches.push_back(
        {analysis.m_Source->m_Path,
         &text,
         {{Span{k_InsertAt, k_InsertAt}, std::move(generated)}, {match->m_ReplaceSpan, std::move(replacement)}}});

    std::map<std::string, Document> singleDoc;
    singleDoc.emplace(document.m_Key, document);
    res.m_Ok = true;
    res.m_Kind = "refactor.extract";
    res.m_Title = "Extract function `" + k_NewName + "`";
    res.m_Edit = BuildWorkspaceEditJson(batches, singleDoc, documentChanges, utf8);
    res.m_Metadata = Json::Object()
                         .Set("name", Json::String(k_NewName))
                         .Set("parameters", std::move(paramMetaArray))
                         .Set("returnType", Json::String(returnsValue ? returnTypeText : "void"));
    return res;
}

auto ComputeInlineVariable(const Analysis& analysis, const Document& document, size_t offset, bool documentChanges,
                           bool utf8, const std::function<bool(const std::string&)>& isEditable) -> RefactorResult
{
    RefactorResult res;
    if (!analysis.m_Source || !analysis.m_Program)
    {
        res.m_Error = "no checked program available";
        return res;
    }
    if (isEditable && !isEditable(document.m_Key))
    {
        res.m_Error = "cannot inline variable outside the editable workspace";
        return res;
    }
    const auto& text = analysis.m_Source->m_Text;
    const auto k_RootKey = PathKey(Fs::path(analysis.m_Source->m_Path));
    const auto* root = FindUnitByKey(*analysis.m_Program, k_RootKey);
    if (!root)
    {
        res.m_Error = "unit not found in checked program";
        return res;
    }

    // Locate binding either directly on the `let` name or via any reference to it.
    std::optional<BindingSearch> found;
    for (const auto& ref : analysis.m_Index.m_References)
    {
        if (ref.m_Kind != SymbolReference::Kind::Local || ref.m_File != analysis.m_Source->m_Path)
        {
            continue;
        }
        if (ref.m_Span.m_Start <= offset && offset <= ref.m_Span.m_End &&
            ref.m_Declaration.m_End > ref.m_Declaration.m_Start)
        {
            for (const auto& fn : root->m_Module.m_Functions)
            {
                if (!fn.m_Body || fn.m_Span.m_Start > ref.m_Declaration.m_Start ||
                    ref.m_Declaration.m_End > fn.m_Span.m_End)
                {
                    continue;
                }
                found = FindBindingByDeclSpan(fn.m_Body.Get(), text, ref.m_Declaration, &fn);
                if (found)
                {
                    break;
                }
            }
            if (found)
            {
                break;
            }
        }
    }
    if (!found)
    {
        for (const auto& fn : root->m_Module.m_Functions)
        {
            if (fn.m_Body && fn.m_Span.m_Start <= offset && offset <= fn.m_Span.m_End)
            {
                found = FindBindingContainingOffset(fn.m_Body.Get(), text, offset, &fn);
                if (found)
                {
                    break;
                }
            }
        }
    }
    if (!found || !found->m_Stmt || !found->m_Function || !found->m_Function->m_Body)
    {
        res.m_Error = "cursor must be on an immutable `let` binding or a reference to one";
        return res;
    }

    const auto& binding = *found->m_Stmt;
    if (binding.m_MutableBinding)
    {
        res.m_Error = "cannot inline mutable `var` binding";
        return res;
    }
    if (!binding.m_Expr || binding.m_Expr->m_Span.m_End <= binding.m_Expr->m_Span.m_Start ||
        binding.m_Expr->m_Span.m_End > text.size())
    {
        res.m_Error = "binding has no inlineable initializer expression";
        return res;
    }

    // Check reassignment / mutable borrow anywhere in the enclosing function.
    UsageInfo fnUsage;
    WalkUsageStmt(found->m_Function->m_Body.Get(), fnUsage);
    if (binding.m_Symbol >= 0 && fnUsage.m_Mutated.contains(binding.m_Symbol))
    {
        res.m_Error = "cannot inline binding that is reassigned or mutably borrowed";
        return res;
    }

    // Collect all read sites via sema reference table.
    std::vector<Span> readSites;
    std::set<std::pair<size_t, size_t>> seenReads;
    for (const auto& ref : analysis.m_Index.m_References)
    {
        if (ref.m_Kind != SymbolReference::Kind::Local || ref.m_File != analysis.m_Source->m_Path)
        {
            continue;
        }
        if (ref.m_Target.empty() || PathKey(Fs::path(ref.m_Target)) != k_RootKey)
        {
            continue;
        }
        if (ref.m_Declaration.m_Start != found->m_NameSpan.m_Start ||
            ref.m_Declaration.m_End != found->m_NameSpan.m_End)
        {
            continue;
        }
        if (ref.m_Span.m_Start == found->m_NameSpan.m_Start && ref.m_Span.m_End == found->m_NameSpan.m_End)
        {
            continue;
        }
        if (seenReads.emplace(ref.m_Span.m_Start, ref.m_Span.m_End).second)
        {
            readSites.push_back(ref.m_Span);
        }
    }
    if (readSites.empty())
    {
        res.m_Error = "binding has no read sites to inline";
        return res;
    }
    if (readSites.size() > 1 && !IsSideEffectSafeExpr(binding.m_Expr.Get()))
    {
        res.m_Error = "cannot inline multi-use binding with potential side effects";
        return res;
    }

    const Span k_InitSpan = TrimSpan(text, binding.m_Expr->m_Span);
    const std::string k_InitText = text.substr(k_InitSpan.m_Start, k_InitSpan.m_End - k_InitSpan.m_Start);
    std::vector<std::pair<Span, std::string>> edits;
    for (const Span k_Use : readSites)
    {
        const bool k_Paren = ExprNeedsParensWhenInlined(binding.m_Expr.Get(), text, k_Use);
        edits.emplace_back(k_Use, k_Paren ? "(" + k_InitText + ")" : k_InitText);
    }

    // Remove the `let` declaration statement (including whole line if standalone).
    Span removeSpan = binding.m_Span;
    const size_t k_Ls = LineStartAt(text, removeSpan.m_Start);
    bool onlyIndentBefore = true;
    for (size_t pos = k_Ls; pos < removeSpan.m_Start; ++pos)
    {
        if (text[pos] != ' ' && text[pos] != '\t')
        {
            onlyIndentBefore = false;
            break;
        }
    }
    if (onlyIndentBefore)
    {
        const size_t k_Le = LineEndWithNewline(text, removeSpan.m_End);
        bool onlyTriviaAfter = true;
        for (size_t pos = removeSpan.m_End; pos < k_Le; ++pos)
        {
            if (text[pos] != ' ' && text[pos] != '\t' && text[pos] != '\r' && text[pos] != '\n')
            {
                onlyTriviaAfter = false;
                break;
            }
        }
        if (onlyTriviaAfter)
        {
            removeSpan = {k_Ls, k_Le};
        }
    }
    edits.emplace_back(removeSpan, "");

    std::vector<FileEditBatch> batches;
    batches.push_back({analysis.m_Source->m_Path, &text, std::move(edits)});
    std::map<std::string, Document> singleDoc;
    singleDoc.emplace(document.m_Key, document);

    res.m_Ok = true;
    res.m_Kind = "refactor.inline";
    res.m_Title = "Inline variable `" + binding.m_Name.Str() + "`";
    res.m_Edit = BuildWorkspaceEditJson(batches, singleDoc, documentChanges, utf8);
    res.m_Metadata = Json::Object()
                         .Set("variable", Json::String(binding.m_Name.Str()))
                         .Set("inlinedCount", Json::Number(static_cast<int64_t>(readSites.size())));
    return res;
}

void Server::EmitEnterpriseRefactorActions(Document& document, const Analysis& analysis, size_t from, size_t to,
                                           const std::vector<std::string>& onlyKinds, Json& actions)
{
    if (!analysis.m_Source || !analysis.m_Program)
    {
        return;
    }
    const auto k_RootKey = PathKey(Fs::path(analysis.m_Source->m_Path));
    const auto* root = FindUnitByKey(*analysis.m_Program, k_RootKey);
    if (!root)
    {
        return;
    }
    const auto k_Editable = [&](const std::string& key)
    {
        return Editable(key);
    };
    const bool k_WantExtract = CodeActionKindAllowed(onlyKinds, "refactor.extract");
    const bool k_WantInline = CodeActionKindAllowed(onlyKinds, "refactor.inline");
    const bool k_WantRewrite = CodeActionKindAllowed(onlyKinds, "refactor.rewrite");
    if (!k_WantExtract && !k_WantInline && !k_WantRewrite)
    {
        return;
    }
    // 1. Extract function (non-empty selection matching expr/statements).
    if (k_WantExtract && to > from)
    {
        const auto k_Extracted =
            ComputeExtractFunction(analysis, document, from, to, std::nullopt, m_DocumentChanges, m_Utf8, k_Editable);
        if (k_Extracted.m_Ok)
        {
            actions.Push(BuildActionJson(k_Extracted));
        }
    }
    // 2. Inline variable (cursor on immutable `let` binding or reference).
    if (k_WantInline)
    {
        const auto k_Inlined = ComputeInlineVariable(analysis, document, from, m_DocumentChanges, m_Utf8, k_Editable);
        if (k_Inlined.m_Ok)
        {
            actions.Push(BuildActionJson(k_Inlined));
        }
    }
    if (!k_WantRewrite)
    {
        return;
    }
    const auto k_Workspace = CurrentWorkspace();
    // 3. Safe struct reorder (cursor on eligible struct with alignment padding savings).
    const auto k_StructHit = FindStructTargetAt(analysis, from, std::nullopt);
    if (k_StructHit.first && k_StructHit.second)
    {
        const auto k_Reordered =
            ComputeStructReorderImpl(analysis, m_Documents, k_Workspace.get(), *k_StructHit.first, *k_StructHit.second,
                                     std::nullopt, m_DocumentChanges, m_Utf8, k_Editable);
        if (k_Reordered.m_Ok)
        {
            const auto k_Savings = k_Reordered.m_Metadata.IntegerAt("savingsBytes").value_or(0);
            if (k_Savings > 0)
            {
                actions.Push(BuildActionJson(k_Reordered));
            }
        }
    }
    // 4. Change signature (cursor on function declaration with >= 2 non-self parameters).
    const auto k_FnHit = FindFunctionTargetAt(analysis, from, std::nullopt);
    if (k_FnHit.first && k_FnHit.second && !k_FnHit.second->m_Test && !k_FnHit.second->m_Closure)
    {
        const size_t k_Skip =
            (!k_FnHit.second->m_Parameters.empty() && k_FnHit.second->m_Parameters[0].m_Name == "self") ? 1 : 0;
        if (k_FnHit.second->m_Parameters.size() - k_Skip >= 2)
        {
            const auto& params = k_FnHit.second->m_Parameters;
            std::vector<ChangeParamSpec> swapped;
            ChangeParamSpec second;
            second.m_Name = params[k_Skip + 1].m_Name;
            second.m_OldIndex = static_cast<int>(k_Skip + 1);
            swapped.push_back(std::move(second));
            ChangeParamSpec first;
            first.m_Name = params[k_Skip].m_Name;
            first.m_OldIndex = static_cast<int>(k_Skip);
            swapped.push_back(std::move(first));
            for (size_t idx = k_Skip + 2; idx < params.size(); ++idx)
            {
                ChangeParamSpec rest;
                rest.m_Name = params[idx].m_Name;
                rest.m_OldIndex = static_cast<int>(idx);
                swapped.push_back(std::move(rest));
            }
            auto changed =
                ComputeChangeSignatureImpl(analysis, m_Documents, k_Workspace.get(), *k_FnHit.first, *k_FnHit.second,
                                           std::nullopt, swapped, m_DocumentChanges, m_Utf8, k_Editable);
            if (changed.m_Ok)
            {
                changed.m_Title = "Swap first two parameters of `" + k_FnHit.second->m_Name + "`";
                actions.Push(BuildActionJson(changed));
            }
        }
    }
}

auto Server::ExecuteCommand(const Json& params) -> Json
{
    const auto* cmd = params.StringAt("command");
    if (!cmd)
    {
        m_Failure.emplace(static_cast<int>(ProtocolError::InvalidParams), "missing command");
        return {};
    }
    const auto* argsJson = params.Get("arguments");
    if (!argsJson || !argsJson->IsArray() || argsJson->Items().empty() || !argsJson->Items()[0].IsObject())
    {
        m_Failure.emplace(static_cast<int>(ProtocolError::InvalidParams),
                          "command requires an options object in arguments[0]");
        return {};
    }
    const auto& opt = argsJson->Items()[0];
    const auto* uri = opt.StringAt("uri");
    if (!uri)
    {
        m_Failure.emplace(static_cast<int>(ProtocolError::InvalidParams), "arguments[0].uri must be a string");
        return {};
    }
    const auto k_Path = UriPath(*uri);
    if (!k_Path)
    {
        m_Failure.emplace(static_cast<int>(ProtocolError::InvalidParams), "invalid document uri");
        return {};
    }
    const auto k_DocIt = m_Documents.find(PathKey(*k_Path));
    if (k_DocIt == m_Documents.end())
    {
        m_Failure.emplace(static_cast<int>(ProtocolError::InvalidParams), "textDocument is not open");
        return {};
    }
    auto& document = k_DocIt->second;
    auto* analysis = Current(document);
    if (!analysis || !analysis->m_Source || !analysis->m_Program)
    {
        m_Failure.emplace(static_cast<int>(ProtocolError::RequestFailed), "document analysis is not available");
        return {};
    }
    const LineIndex k_Lines(analysis->m_Source->m_Text);
    const auto k_Editable = [&](const std::string& key)
    {
        return Editable(key);
    };
    RefactorResult result;

    if (*cmd == "agni.extractFunction")
    {
        size_t from = 0;
        size_t to = 0;
        if (const auto* range = opt.Get("range"); range && range->IsObject())
        {
            const auto k_Start = k_Lines.Offset(range->Get("start"), m_Utf8);
            const auto k_End = k_Lines.Offset(range->Get("end"), m_Utf8);
            if (!k_Start || !k_End || *k_End <= *k_Start)
            {
                m_Failure.emplace(static_cast<int>(ProtocolError::InvalidParams), "invalid extraction range");
                return {};
            }
            from = *k_Start;
            to = *k_End;
        }
        else
        {
            const auto k_SL = opt.IntegerAt("startLine");
            const auto k_SC = opt.IntegerAt("startCharacter");
            const auto k_EL = opt.IntegerAt("endLine");
            const auto k_EC = opt.IntegerAt("endCharacter");
            if (!k_SL || !k_SC || !k_EL || !k_EC)
            {
                m_Failure.emplace(
                    static_cast<int>(ProtocolError::InvalidParams),
                    "agni.extractFunction requires range or startLine/startCharacter/endLine/endCharacter");
                return {};
            }
            from = k_Lines.Offset(*k_SL, *k_SC, m_Utf8);
            to = k_Lines.Offset(*k_EL, *k_EC, m_Utf8);
        }
        std::optional<std::string> requestedName;
        if (const auto* name = opt.StringAt("name"))
        {
            requestedName = *name;
        }
        result =
            ComputeExtractFunction(*analysis, document, from, to, requestedName, m_DocumentChanges, m_Utf8, k_Editable);
    }
    else if (*cmd == "agni.inlineVariable")
    {
        const auto k_Line = opt.IntegerAt("line");
        const auto k_Char = opt.IntegerAt("character");
        if (!k_Line || !k_Char)
        {
            m_Failure.emplace(static_cast<int>(ProtocolError::InvalidParams),
                              "agni.inlineVariable requires line and character");
            return {};
        }
        const size_t k_Offset = k_Lines.Offset(*k_Line, *k_Char, m_Utf8);
        result = ComputeInlineVariable(*analysis, document, k_Offset, m_DocumentChanges, m_Utf8, k_Editable);
    }
    else if (*cmd == "agni.changeSignature")
    {
        const auto k_Line = opt.IntegerAt("line");
        const auto k_Char = opt.IntegerAt("character");
        if (!k_Line || !k_Char)
        {
            m_Failure.emplace(static_cast<int>(ProtocolError::InvalidParams),
                              "agni.changeSignature requires line and character");
            return {};
        }
        const size_t k_Offset = k_Lines.Offset(*k_Line, *k_Char, m_Utf8);
        const auto k_Resolved = ResolveAt(*analysis, k_Offset);
        const auto [k_Owner, k_Fn] = FindFunctionTargetAt(*analysis, k_Offset, k_Resolved);
        if (!k_Owner || !k_Fn)
        {
            m_Failure.emplace(static_cast<int>(ProtocolError::RequestFailed), "no function found at position");
            return {};
        }
        std::optional<std::string> newName;
        if (const auto* nn = opt.StringAt("newName"))
        {
            newName = *nn;
        }
        std::vector<ChangeParamSpec> paramSpecs;
        if (const auto* paramsArr = opt.Get("params"); paramsArr && paramsArr->IsArray())
        {
            for (const auto& p : paramsArr->Items())
            {
                if (!p.IsObject() || !p.StringAt("name"))
                {
                    m_Failure.emplace(static_cast<int>(ProtocolError::InvalidParams),
                                      "each entry in params must be an object with name");
                    return {};
                }
                ChangeParamSpec spec;
                spec.m_Name = *p.StringAt("name");
                if (const auto* t = p.StringAt("type"))
                {
                    spec.m_Type = *t;
                }
                if (const auto k_Old = p.IntegerAt("oldIndex"))
                {
                    spec.m_OldIndex = static_cast<int>(*k_Old);
                }
                if (const auto* dv = p.StringAt("defaultValue"))
                {
                    spec.m_DefaultValue = *dv;
                }
                paramSpecs.push_back(std::move(spec));
            }
        }
        else
        {
            for (size_t idx = 0; idx < k_Fn->m_Parameters.size(); ++idx)
            {
                ChangeParamSpec spec;
                spec.m_Name = k_Fn->m_Parameters[idx].m_Name;
                spec.m_OldIndex = static_cast<int>(idx);
                paramSpecs.push_back(std::move(spec));
            }
        }
        const auto k_Index = CurrentWorkspace();
        result = ComputeChangeSignatureImpl(*analysis, m_Documents, k_Index.get(), *k_Owner, *k_Fn, newName, paramSpecs,
                                            m_DocumentChanges, m_Utf8, k_Editable);
    }
    else if (*cmd == "agni.safeStructReorder")
    {
        const auto k_Line = opt.IntegerAt("line");
        const auto k_Char = opt.IntegerAt("character");
        if (!k_Line || !k_Char)
        {
            m_Failure.emplace(static_cast<int>(ProtocolError::InvalidParams),
                              "agni.safeStructReorder requires line and character");
            return {};
        }
        const size_t k_Offset = k_Lines.Offset(*k_Line, *k_Char, m_Utf8);
        const auto k_Resolved = ResolveAt(*analysis, k_Offset);
        const auto [k_Owner, k_Struct] = FindStructTargetAt(*analysis, k_Offset, k_Resolved);
        if (!k_Owner || !k_Struct)
        {
            m_Failure.emplace(static_cast<int>(ProtocolError::RequestFailed), "no struct found at position");
            return {};
        }
        std::optional<std::vector<std::string>> explicitOrder;
        if (const auto* orderArr = opt.Get("order"); orderArr && orderArr->IsArray())
        {
            std::vector<std::string> names;
            for (const auto& entry : orderArr->Items())
            {
                if (!entry.IsString())
                {
                    m_Failure.emplace(static_cast<int>(ProtocolError::InvalidParams),
                                      "order array must contain field name strings");
                    return {};
                }
                names.push_back(entry.Text());
            }
            explicitOrder = std::move(names);
        }
        const auto k_Index = CurrentWorkspace();
        result = ComputeStructReorderImpl(*analysis, m_Documents, k_Index.get(), *k_Owner, *k_Struct, explicitOrder,
                                          m_DocumentChanges, m_Utf8, k_Editable);
    }
    else
    {
        m_Failure.emplace(static_cast<int>(ProtocolError::MethodNotFound), "unknown command: " + *cmd);
        return {};
    }

    if (!result.m_Ok)
    {
        m_Failure.emplace(static_cast<int>(ProtocolError::RequestFailed), result.m_Error);
        return {};
    }

    bool applied = false;
    if (m_ApplyEdit && HasAnyEdit(result.m_Edit))
    {
        applied = true;
        Send(Json::Object()
                 .Set("jsonrpc", Json::String("2.0"))
                 .Set("id", Json::String("agni-apply-edit-" + std::to_string(++m_ApplyEditIds)))
                 .Set("method", Json::String("workspace/applyEdit"))
                 .Set("params", Json::Object().Set("label", Json::String(result.m_Title)).Set("edit", result.m_Edit)));
    }
    auto response = Json::Object()
                        .Set("command", Json::String(*cmd))
                        .Set("title", Json::String(result.m_Title))
                        .Set("applied", Json::Boolean(applied))
                        .Set("edit", std::move(result.m_Edit));
    if (result.m_Metadata.IsObject())
    {
        for (const auto& [k_Key, k_Val] : result.m_Metadata.Members())
        {
            response.Set(k_Key, k_Val);
        }
    }
    return response;
}

} // namespace Agni::Lsp
