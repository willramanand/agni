#include "format/Formatter.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstddef>
#include <expected>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "diagnostics/Diagnostic.hpp"
#include "diagnostics/Recovery.hpp"
#include "model/Ast.hpp"
#include "source/SourceFile.hpp"
#include "source/SourceLimits.hpp"
#include "source/Span.hpp"
#include "syntax/Layout.hpp"
#include "syntax/Lexer.hpp"
#include "syntax/Parser.hpp"
#include "syntax/Token.hpp"
#include "syntax/Trivia.hpp"

namespace Agni
{
namespace
{
using Role = SyntaxLayout::Role;
struct Item
{
    std::string m_Text;
    Span m_Span;
    Role m_Role = SyntaxLayout::Role::None;
    Token::Kind m_Kind = Token::Kind::Symbol;
    bool m_Comment = false, m_LineComment = false, m_StatementEnd = false, m_MemberCall = false;
    char m_ArmLayout = 0; // an `if` expression arm (IfArm): 0 undecided, 1 one line, 2 broken
    size_t m_NewlinesBefore = 0;
};
auto CountNewlines(std::string_view sourceText, size_t left, size_t right) -> size_t
{
    if (left >= right)
    {
        return 0;
    }
    const auto k_Gap = sourceText.substr(left, right - left);
    return static_cast<size_t>(std::count(k_Gap.begin(), k_Gap.end(), '\n'));
}
auto ByteLess(std::string_view left, std::string_view right) -> bool
{
    const size_t k_Common = std::min(left.size(), right.size());
    for (size_t i = 0; i < k_Common; ++i)
    {
        const auto k_Left = static_cast<unsigned char>(left[i]);
        const auto k_Right = static_cast<unsigned char>(right[i]);
        if (k_Left != k_Right)
        {
            return k_Left < k_Right;
        }
    }
    return left.size() < right.size();
}
// Sorts contiguous runs of plain top-level `import ...;` or `pub import ...;`
// statements in place by unsigned-byte lexicographical key (tokens joined by a
// single ASCII space). Runs break on comments, visibility group changes, blank
// lines, or non-plain statements (annotations, `pub(pkg) import`, comments
// inside or trailing on the same line).
template <typename T>
void SortImportRuns(std::vector<T>& items, std::string_view sourceText)
{
    struct ImportStmt
    {
        size_t m_Start = 0;
        size_t m_End = 0;
        int m_Group = 0;
    };
    std::vector<ImportStmt> run;
    const auto k_FlushRun = [&]()
    {
        if (run.size() < 2)
        {
            run.clear();
            return;
        }
        std::vector<std::string> keys;
        keys.reserve(run.size());
        for (const auto& stmt : run)
        {
            std::string key;
            for (size_t k = stmt.m_Start; k <= stmt.m_End; ++k)
            {
                if (items[k].m_Text == "," && k + 1 <= stmt.m_End &&
                    (items[k + 1].m_Text == "}" || items[k + 1].m_Text == ")" || items[k + 1].m_Text == "]"))
                {
                    continue;
                }
                if (!key.empty())
                {
                    key.push_back(' ');
                }
                key.append(items[k].m_Text);
            }
            keys.push_back(std::move(key));
        }
        std::vector<size_t> order(run.size());
        for (size_t i = 0; i < run.size(); ++i)
        {
            order[i] = i;
        }
        std::stable_sort(order.begin(), order.end(),
                         [&](size_t left, size_t right)
                         {
                             return ByteLess(keys[left], keys[right]);
                         });
        if (std::is_sorted(order.begin(), order.end()))
        {
            run.clear();
            return;
        }
        const size_t k_RunStart = run.front().m_Start;
        const size_t k_RunEnd = run.back().m_End;
        const size_t k_BeforeRun = [&]() -> size_t
        {
            if constexpr (requires(T& item) { item.m_NewlinesBefore; })
            {
                return items[k_RunStart].m_NewlinesBefore;
            }
            return 0;
        }();
        std::vector<T> reordered;
        reordered.reserve(k_RunEnd - k_RunStart + 1);
        for (size_t pos = 0; pos < order.size(); ++pos)
        {
            const auto& stmt = run[order[pos]];
            for (size_t k = stmt.m_Start; k <= stmt.m_End; ++k)
            {
                reordered.push_back(std::move(items[k]));
                if constexpr (requires(T& item) { item.m_NewlinesBefore; })
                {
                    if (k == stmt.m_Start)
                    {
                        reordered.back().m_NewlinesBefore = pos == 0 ? k_BeforeRun : 1;
                    }
                }
            }
        }
        for (size_t offset = 0; offset < reordered.size(); ++offset)
        {
            items[k_RunStart + offset] = std::move(reordered[offset]);
        }
        run.clear();
    };
    const size_t k_Count = items.size();
    size_t depth = 0;
    bool prevCanStartImport = true;
    for (size_t i = 0; i < k_Count;)
    {
        if (items[i].m_Comment)
        {
            k_FlushRun();
            ++i;
            continue;
        }
        if (depth == 0 && prevCanStartImport)
        {
            int group = 0;
            if (items[i].m_Text == "import")
            {
                group = 1;
            }
            else if (items[i].m_Text == "pub" && i + 1 < k_Count && !items[i + 1].m_Comment &&
                     items[i + 1].m_Text == "import")
            {
                group = 2;
            }
            if (group != 0)
            {
                size_t relDepth = 0;
                std::optional<size_t> end;
                for (size_t k = i; k < k_Count; ++k)
                {
                    if (items[k].m_Comment)
                    {
                        break;
                    }
                    const auto& text = items[k].m_Text;
                    if (text == "(" || text == "[" || text == "{")
                    {
                        ++relDepth;
                    }
                    else if (text == ")" || text == "]" || text == "}")
                    {
                        if (relDepth == 0)
                        {
                            break;
                        }
                        --relDepth;
                    }
                    else if (relDepth == 0 && text == ";")
                    {
                        end = k;
                        break;
                    }
                }
                const bool k_HasTrailingComment =
                    end && *end + 1 < k_Count && items[*end + 1].m_Comment &&
                    CountNewlines(sourceText, items[*end].m_Span.m_End, items[*end + 1].m_Span.m_Start) == 0;
                if (end && !k_HasTrailingComment)
                {
                    const bool k_ExtendsRun =
                        !run.empty() && run.back().m_Group == group && i == run.back().m_End + 1 &&
                        CountNewlines(sourceText, items[run.back().m_End].m_Span.m_End, items[i].m_Span.m_Start) < 2;
                    if (!k_ExtendsRun)
                    {
                        k_FlushRun();
                    }
                    run.push_back({i, *end, group});
                    prevCanStartImport = true;
                    i = *end + 1;
                    continue;
                }
            }
        }
        k_FlushRun();
        const auto& text = items[i].m_Text;
        if (text == "(" || text == "[" || text == "{")
        {
            ++depth;
        }
        else if ((text == ")" || text == "]" || text == "}") && depth > 0)
        {
            --depth;
        }
        prevCanStartImport = (text == ";");
        ++i;
    }
    k_FlushRun();
}
struct Syntax
{
    SyntaxLayout m_Layout;
    std::vector<Trivia> m_Trivia;
    std::vector<size_t> m_StatementEnds;
};
void StatementEnds(const Stmt& statement, std::vector<size_t>& ends);
void ExpressionEnds(const Expr& expression, std::vector<size_t>& ends)
{
    for (const auto& argument : expression.m_Args)
    {
        ExpressionEnds(*argument, ends);
    }
    for (const auto& arm : expression.m_Arms)
    {
        if (arm->m_Expr)
        {
            ExpressionEnds(*arm->m_Expr, ends);
        }
        if (arm->m_Body)
        {
            StatementEnds(*arm->m_Body, ends);
        }
    }
}
void StatementEnds(const Stmt& statement, std::vector<size_t>& ends)
{
    if (statement.m_Kind == Stmt::Kind::Match && !statement.m_IfLetPattern)
    {
        ends.push_back(statement.m_Expr->m_Span.m_End);
    }
    for (const auto& child : statement.m_Statements)
    {
        StatementEnds(*child, ends);
    }
    for (const auto* child :
         {statement.m_Body.Get(), statement.m_Otherwise.Get(), statement.m_Init.Get(), statement.m_Increment.Get()})
    {
        if (child)
        {
            StatementEnds(*child, ends);
        }
    }
    for (const auto* expression : {statement.m_Expr.Get(), statement.m_Place.Get(), statement.m_Condition.Get()})
    {
        if (expression)
        {
            ExpressionEnds(*expression, ends);
        }
    }
}
auto ParseSyntax(Source& source, LanguageMode languageMode) -> std::optional<Syntax>
{
    Syntax result;
    Module module;
    if (!TryValidateLexParse(source, &result.m_Trivia, {.m_Layout = &result.m_Layout, .m_LanguageMode = languageMode},
                             module) ||
        !source.m_Diagnostics.empty())
    {
        return std::nullopt;
    }
    for (const auto& function : module.m_Functions)
    {
        StatementEnds(*function.m_Body, result.m_StatementEnds);
    }
    for (const auto& interface : module.m_Interfaces)
    {
        for (const auto& requirement : interface.m_Requirements)
        {
            if (requirement.m_Body)
            {
                StatementEnds(*requirement.m_Body, result.m_StatementEnds);
            }
        }
    }
    for (const auto& constant : module.m_Constants)
    {
        ExpressionEnds(*constant.m_Expr, result.m_StatementEnds);
    }
    const auto k_AnnotationEnds = [&](const auto& declarations)
    {
        for (const auto& declaration : declarations)
        {
            if constexpr (requires { declaration.m_TargetConditions; })
            {
                for (const auto& condition : declaration.m_TargetConditions)
                {
                    result.m_StatementEnds.push_back(condition.m_Span.m_End);
                }
            }
            if constexpr (requires { declaration.m_Annotations; })
            {
                for (const auto& annotation : declaration.m_Annotations)
                {
                    result.m_StatementEnds.push_back(annotation.m_Span.m_End);
                }
            }
            if constexpr (requires { declaration.m_UserAnnotations; })
            {
                for (const auto& annotation : declaration.m_UserAnnotations)
                {
                    result.m_StatementEnds.push_back(annotation.m_Span.m_End);
                }
            }
        }
    };
    for (const auto& condition : module.m_TargetConditions)
    {
        result.m_StatementEnds.push_back(condition.m_Span.m_End); // RF1.b: before `module`
    }
    k_AnnotationEnds(module.m_Imports);
    k_AnnotationEnds(module.m_Functions);
    k_AnnotationEnds(module.m_Structures);
    for (const auto& structure : module.m_Structures)
    {
        k_AnnotationEnds(structure.m_Fields);
    }
    k_AnnotationEnds(module.m_Enumerations);
    for (const auto& enumeration : module.m_Enumerations)
    {
        for (const auto& variant : enumeration.m_Variants)
        {
            // H5.4b: a gated variant keeps its conditions on the variant's line (no
            // end).
            for (const auto& annotation : variant.m_UserAnnotations)
            {
                result.m_StatementEnds.push_back(annotation.m_Span.m_End);
            }
            if (variant.m_Discriminant)
            {
                ExpressionEnds(*variant.m_Discriminant, result.m_StatementEnds);
            }
            for (const auto& field : variant.m_Fields)
            {
                for (const auto& annotation : field.m_UserAnnotations)
                {
                    result.m_StatementEnds.push_back(annotation.m_Span.m_End);
                }
            }
        }
    }
    k_AnnotationEnds(module.m_Constants);
    k_AnnotationEnds(module.m_Globals);
    k_AnnotationEnds(module.m_Aliases);
    // D-C85: interfaces too (an interface without methods has no function to
    // carry them).
    k_AnnotationEnds(module.m_Interfaces);
    // IS1 C2: `@target::os(..) u32 impl Hash;` and `type T.Name = X;` items. List
    // items share their struct's annotations (already ended above), so only
    // statements add theirs.
    for (const auto& conformance : module.m_Conformances)
    {
        if (conformance.m_Statement)
        {
            for (const auto& condition : conformance.m_TargetConditions)
            {
                result.m_StatementEnds.push_back(condition.m_Span.m_End);
            }
        }
    }
    k_AnnotationEnds(module.m_AssociatedDefinitions);
    // c-static-assert-ed4: an annotated static_assert item breaks after its
    // annotation too.
    k_AnnotationEnds(module.m_StaticAsserts);
    for (const auto& global : module.m_Globals)
    {
        if (global.m_Initializer)
        { // null for `extern C let / var`
            ExpressionEnds(*global.m_Initializer, result.m_StatementEnds);
        }
    }
    std::sort(result.m_StatementEnds.begin(), result.m_StatementEnds.end());
    return result;
}
auto Columns(const std::string& text) -> size_t
{
    return static_cast<size_t>(std::count_if(text.begin(), text.end(),
                                             [](char c)
                                             {
                                                 return (static_cast<unsigned char>(c) & 0xc0u) != 0x80u && c != '\r';
                                             }));
}
// Comment bytes as kept in the output. A line comment ends before its line
// terminator, so the
// `\r` of a CRLF end is not part of it (it would otherwise survive an `lf`
// rewrite); block comments are kept byte-for-byte, embedded line ends included.
auto CommentText(const Source& source, const Trivia& trivia) -> std::string
{
    auto text = source.m_Text.substr(trivia.m_Span.m_Start, trivia.m_Span.m_End - trivia.m_Span.m_Start);
    if (trivia.m_Kind == Trivia::Kind::LineComment)
    {
        while (!text.empty() && text.back() == '\r')
        {
            text.pop_back();
        }
    }
    return text;
}
// D206: the first line end outside block comments decides `auto`; no line end
// means LF.
auto DetectNewline(const Source& source, const Syntax& syntax) -> FormatOptions::Newline
{
    for (const auto& trivia : syntax.m_Trivia)
    {
        size_t end = std::string::npos;
        if (trivia.m_Kind == Trivia::Kind::Whitespace)
        {
            end = source.m_Text.find('\n', trivia.m_Span.m_Start);
            if (end >= trivia.m_Span.m_End)
            {
                end = std::string::npos;
            }
        }
        else if (trivia.m_Kind == Trivia::Kind::LineComment && trivia.m_Span.m_End < source.m_Text.size())
        {
            end = trivia.m_Span.m_End; // the lexer stops a line comment at the '\n'
        }
        if (end != std::string::npos)
        {
            return end > 0 && source.m_Text[end - 1] == '\r' ? FormatOptions::Newline::Crlf
                                                             : FormatOptions::Newline::Lf;
        }
    }
    return FormatOptions::Newline::Lf;
}
class Writer
{
    const FormatOptions& m_Options;
    std::string m_Output;
    size_t m_Column = 0, m_PendingLines = 0,
           m_LineEnds = 0; // line_ends: terminators closing output
    bool m_PendingSpace = false;
    std::optional<FormatError> m_Error;
    auto Budget(size_t extra) -> bool
    {
        if (m_Error)
        {
            return false;
        }
        if (extra > SourceSizeLimit() - m_Output.size())
        {
            m_Error.emplace("FMT0001", "formatted source would exceed " + SourceSizeLimitText() + "; source unchanged");
            return false;
        }
        return true;
    }
    void FlushLines()
    {
        if (m_Error)
        {
            return;
        }
        if (m_PendingLines && !m_Output.empty())
        {
            const std::string_view k_Ending = m_Options.m_Newline == FormatOptions::Newline::Crlf ? "\r\n" : "\n";
            if (m_LineEnds < m_PendingLines)
            {
                if (!Budget((m_PendingLines - m_LineEnds) * k_Ending.size()))
                {
                    return;
                }
                for (size_t i = m_LineEnds; i < m_PendingLines; ++i)
                {
                    m_Output += k_Ending;
                }
                m_LineEnds = m_PendingLines;
            }
            m_Column = 0;
        }
        m_PendingLines = 0;
    }

    size_t m_Depth = 0;

public:
    void Indent()
    {
        ++m_Depth;
    }
    void Unindent()
    {
        --m_Depth;
    }
    explicit Writer(const FormatOptions& options) : m_Options(options)
    {
    }
    void Space()
    {
        m_PendingSpace = true;
    }
    void Tight()
    {
        m_PendingSpace = false;
    }
    void Line(size_t count = 1)
    {
        m_PendingLines = std::max(m_PendingLines, count);
        m_PendingSpace = false;
    }
    void AttachComment()
    {
        if (m_PendingLines == 1 && !m_Output.empty() && m_Output.back() != '\n')
        {
            m_PendingLines = 0;
        }
        Space();
    }
    [[nodiscard]]
    auto Fits(size_t length) const -> bool
    {
        const size_t k_Start =
            m_PendingLines || m_Column == 0 ? m_Depth * m_Options.m_IndentWidth : m_Column + (m_PendingSpace ? 1 : 0);
        return k_Start + length <= m_Options.m_LineWidth;
    }
    [[nodiscard]]
    auto StartsLine() const -> bool
    {
        return m_PendingLines || m_Column == 0;
    }
    [[nodiscard]]
    auto HasError() const -> bool
    {
        return m_Error.has_value();
    }
    void Write(const std::string& text)
    {
        if (m_Error)
        {
            return;
        }
        FlushLines();
        if (m_Error)
        {
            return;
        }
        if (m_Column == 0)
        {
            if (!Budget(m_Options.m_UseTabs ? m_Depth : m_Depth * m_Options.m_IndentWidth))
            {
                return;
            }
            m_Output.append(m_Options.m_UseTabs ? m_Depth : m_Depth * m_Options.m_IndentWidth,
                            m_Options.m_UseTabs ? '\t' : ' ');
            m_Column = m_Depth * m_Options.m_IndentWidth;
        }
        else if (m_PendingSpace && !m_Output.empty() && m_Output.back() != ' ' && m_Output.back() != '\t')
        {
            if (!Budget(1))
            {
                return;
            }
            m_Output += ' ';
            ++m_Column;
        }
        m_PendingSpace = false;
        if (!Budget(text.size()))
        {
            return;
        }
        m_Output += text;
        m_LineEnds = 0;
        const auto k_Newline = text.find_last_of('\n');
        m_Column = k_Newline == std::string::npos ? m_Column + Columns(text) : Columns(text.substr(k_Newline + 1));
    }
    auto Finish() -> std::expected<std::string, FormatError>
    {
        Line();
        FlushLines();
        if (m_Error)
        {
            return std::unexpected(*m_Error);
        }
        return std::move(m_Output);
    }
};
auto SpaceBetween(const Item* previous, const Item& current) -> bool
{
    if (!previous)
    {
        return false;
    }
    const auto& left = previous->m_Text;
    const auto& right = current.m_Text;
    if (right == "," || right == ";" || right == ":" || right == "::" || current.m_Role == SyntaxLayout::Role::Suffix ||
        current.m_Role == SyntaxLayout::Role::AngleClose)
    {
        return false;
    }
    // Ranges are tight everywhere (Rust-like): match value ranges `'a'..='z'`,
    // `-128..=-1`, and any other `..` / `..=` (slice ranges once they parse)
    // print `a..b`, never `a .. b`.
    if (left == ".." || left == "..=" || right == ".." || right == "..=")
    {
        return false;
    }
    if (right == "." && current.m_Role != SyntaxLayout::Role::Prefix)
    {
        return previous->m_Kind == Token::Kind::Number;
    }
    if (left == "." || left == "::" || left == "(" || left == "[" || previous->m_Role == SyntaxLayout::Role::AngleOpen)
    {
        return false;
    }
    if (previous->m_Role == SyntaxLayout::Role::Prefix)
    {
        return left == "&" && right == "&";
    }
    if (current.m_Role == SyntaxLayout::Role::AngleOpen)
    {
        return left == "for";
    }
    if (right == "(")
    {
        if (current.m_Role == SyntaxLayout::Role::Tight)
        {
            return false;
        }
        if (current.m_Role == SyntaxLayout::Role::Control && previous->m_Role == SyntaxLayout::Role::AngleClose)
        {
            return false;
        }
        if (current.m_Role == SyntaxLayout::Role::List)
        {
            if (left == ")" || left == "]" || previous->m_Role == SyntaxLayout::Role::AngleClose)
            {
                return false;
            }
            if (previous->m_Kind == Token::Kind::FloatNumber && !left.empty() &&
                (std::isalpha(static_cast<unsigned char>(left.back())) || left.back() == '_'))
            {
                return false;
            }
            if (previous->m_Kind != Token::Kind::Word)
            {
                return true;
            }
            if (current.m_MemberCall)
            {
                return false;
            }
            static constexpr std::array<std::string_view, 17> k_SpacedWords{
                "let",   "var",   "return", "match", "in", "discard", "defer", "move", "try",
                "await", "spawn", "else",   "as",    "if", "while",   "for",   "fails"};
            return std::find(k_SpacedWords.begin(), k_SpacedWords.end(), left) != k_SpacedWords.end();
        }
        return true;
    }
    // Array suffixes and indexes attach to their operand; array literals are
    // spaced operands.
    if (right == "[")
    {
        return current.m_Role != SyntaxLayout::Role::Tight;
    }
    return true;
}
class Formatter
{
    const Source& m_Source;
    const FormatOptions& m_Options;
    std::vector<Item> m_Items;
    std::vector<size_t> m_Closing;
    std::set<size_t> m_ExtraCommas;
    Writer m_Out;
    std::optional<FormatError> m_InitError;
    [[nodiscard]]
    auto Hard(Role role) const -> bool
    {
        return role == SyntaxLayout::Role::Block || role == SyntaxLayout::Role::Members ||
               role == SyntaxLayout::Role::Enum || role == SyntaxLayout::Role::Match;
    }
    [[nodiscard]]
    auto Opening(const Item& item) const -> bool
    {
        return !item.m_Comment && (item.m_Text == "(" || item.m_Text == "{" || item.m_Text == "[" ||
                                   item.m_Role == SyntaxLayout::Role::AngleOpen);
    }
    [[nodiscard]]
    auto NewlineBetween(size_t left, size_t right, size_t minimum = 1) const -> bool
    {
        return CountNewlines(m_Source.m_Text, left, right) >= minimum;
    }
    [[nodiscard]]
    auto FlatWidth(size_t begin, size_t end) const -> std::optional<size_t>
    {
        size_t length = 2;
        for (size_t i = begin + 1; i < end; ++i)
        {
            const auto& item = m_Items[i];
            if (item.m_LineComment || item.m_StatementEnd || item.m_Text.find('\n') != std::string::npos ||
                (item.m_Comment && (NewlineBetween(m_Items[i - 1].m_Span.m_End, item.m_Span.m_Start) ||
                                    NewlineBetween(item.m_Span.m_End, m_Items[i + 1].m_Span.m_Start))) ||
                (Opening(item) && Hard(item.m_Role) && m_Closing[i] > i + 1))
            {
                return {};
            }
            length += Columns(item.m_Text) + 1;
        }
        return length;
    }
    [[nodiscard]]
    auto HasTopLevelComma(size_t begin, size_t end) const -> bool
    {
        for (size_t i = begin + 1; i < end; ++i)
        {
            if (Opening(m_Items[i]))
            {
                i = m_Closing[i];
            }
            else if (!m_Items[i].m_Comment && m_Items[i].m_Text == ",")
            {
                return true;
            }
        }
        return false;
    }
    [[nodiscard]]
    auto HasTopLevelLogicalOp(size_t begin, size_t end) const -> bool
    {
        for (size_t i = begin + 1; i < end; ++i)
        {
            if (Opening(m_Items[i]))
            {
                i = m_Closing[i];
            }
            else if (!m_Items[i].m_Comment && (m_Items[i].m_Text == "&&" || m_Items[i].m_Text == "||"))
            {
                return true;
            }
        }
        return false;
    }
    [[nodiscard]]
    auto ForControlHeader(size_t begin, size_t end) const -> bool
    {
        for (size_t i = begin + 1; i < end; ++i)
        {
            if (Opening(m_Items[i]))
            {
                i = m_Closing[i];
            }
            else if (!m_Items[i].m_Comment && m_Items[i].m_Text == ";")
            {
                return true;
            }
        }
        return false;
    }
    static auto LogicalContext(Role context) -> bool
    {
        return context == SyntaxLayout::Role::None || context == SyntaxLayout::Role::Block ||
               context == SyntaxLayout::Role::IfArm || context == SyntaxLayout::Role::Control;
    }
    [[nodiscard]]
    auto InlineTailWidth(size_t end, size_t limitEnd, bool parentMulti, Role parentContext) const -> size_t
    {
        size_t tail = 0;
        const Item* prev = &m_Items[end];
        bool sawCommaOrStop = false;
        for (size_t k = end + 1; k < limitEnd; ++k)
        {
            const auto& item = m_Items[k];
            if (item.m_Comment)
            {
                sawCommaOrStop = true;
                break;
            }
            if (parentMulti && item.m_Text == ",")
            {
                tail += 1;
                sawCommaOrStop = true;
                break;
            }
            if (Opening(item) && Hard(item.m_Role))
            {
                if (m_Options.m_Braces == FormatOptions::Braces::Attached)
                {
                    if (SpaceBetween(prev, item))
                    {
                        ++tail;
                    }
                    tail += Columns(item.m_Text);
                }
                sawCommaOrStop = true;
                break;
            }
            if (SpaceBetween(prev, item))
            {
                ++tail;
            }
            tail += Columns(item.m_Text);
            prev = &item;
            if (item.m_Text == ";" || item.m_StatementEnd ||
                (m_Options.m_Wrapping == FormatOptions::Wrapping::Width && LogicalContext(parentContext) &&
                 (item.m_Text == "&&" || item.m_Text == "||")))
            {
                sawCommaOrStop = true;
                break;
            }
            if (Opening(item))
            {
                const size_t k_NestedEnd = m_Closing[k];
                for (size_t m = k + 1; m <= k_NestedEnd && m < limitEnd; ++m)
                {
                    if (m_Items[m].m_Comment || m_Items[m].m_StatementEnd ||
                        m_Items[m].m_Text.find('\n') != std::string::npos ||
                        (Opening(m_Items[m]) && Hard(m_Items[m].m_Role) && m_Closing[m] > m + 1))
                    {
                        return tail;
                    }
                    if (SpaceBetween(prev, m_Items[m]))
                    {
                        ++tail;
                    }
                    tail += Columns(m_Items[m].m_Text);
                    prev = &m_Items[m];
                }
                k = k_NestedEnd;
            }
        }
        if (!sawCommaOrStop && parentMulti && m_Options.m_Commas == FormatOptions::Commas::Multiline &&
            (parentContext == SyntaxLayout::Role::List || parentContext == SyntaxLayout::Role::Enum))
        {
            ++tail;
        }
        return tail;
    }
    [[nodiscard]]
    auto LogicalClauseWidth(size_t afterOp, size_t limitEnd, bool parentMulti) const -> size_t
    {
        size_t len = 0;
        const Item* prev = nullptr;
        for (size_t k = afterOp + 1; k < limitEnd; ++k)
        {
            const auto& item = m_Items[k];
            if (item.m_Comment)
            {
                break;
            }
            if (item.m_Text == "&&" || item.m_Text == "||" || item.m_Text == ";")
            {
                len += item.m_Text == ";" ? 1 : (1 + Columns(item.m_Text));
                break;
            }
            if (parentMulti && item.m_Text == ",")
            {
                ++len;
                break;
            }
            if (Opening(item) && Hard(item.m_Role))
            {
                if (m_Options.m_Braces == FormatOptions::Braces::Attached)
                {
                    if (prev && SpaceBetween(prev, item))
                    {
                        ++len;
                    }
                    len += Columns(item.m_Text);
                }
                break;
            }
            if (prev && SpaceBetween(prev, item))
            {
                ++len;
            }
            len += Columns(item.m_Text);
            prev = &item;
            if (item.m_StatementEnd)
            {
                break;
            }
            if (Opening(item))
            {
                const size_t k_NestedEnd = m_Closing[k];
                if (const auto k_Inner = FlatWidth(k, k_NestedEnd))
                {
                    len += *k_Inner - Columns(item.m_Text);
                }
                else
                {
                    break;
                }
                k = k_NestedEnd;
                prev = &m_Items[k_NestedEnd];
            }
        }
        return len;
    }
    // D1122: the arms of the `if` expression chain whose first arm opens at
    // `first` (`if c { a } else if d { b } else { e }`) stay on one line when the
    // chain from that `{` to its last `}` fits and every arm is just its value;
    // otherwise every arm breaks.
    void IfChain(size_t first, size_t limitEnd, bool parentMulti, Role parentContext)
    {
        std::vector<size_t> arms{first};
        size_t last = m_Closing[first];
        while (last + 2 < m_Items.size() && !m_Items[last + 1].m_Comment && m_Items[last + 1].m_Text == "else")
        {
            size_t k = last + 2;
            while (k < m_Items.size() && !(Opening(m_Items[k]) && m_Items[k].m_Role == SyntaxLayout::Role::IfArm))
            {
                k = Opening(m_Items[k]) ? m_Closing[k] + 1 : k + 1;
            }
            if (k >= m_Items.size())
            {
                break;
            }
            arms.push_back(k);
            last = m_Closing[k];
        }
        // A statement in an arm (its `;`) breaks the chain.
        bool values = true;
        for (size_t k = first + 1; k < last && values; ++k)
        {
            values = m_Items[k].m_Comment || m_Items[k].m_Text != ";";
        }
        const auto k_Width = values ? FlatWidth(first, last) : std::nullopt;
        const size_t k_Tail = m_Options.m_Wrapping == FormatOptions::Wrapping::Width
                                  ? InlineTailWidth(last, limitEnd, parentMulti, parentContext)
                                  : 0;
        const char k_Layout = k_Width && m_Out.Fits(*k_Width + k_Tail) ? 1 : 2;
        for (const size_t k_Arm : arms)
        {
            m_Items[k_Arm].m_ArmLayout = k_Layout;
        }
    }
    [[nodiscard]]
    auto Multiline(size_t begin, size_t end, size_t limitEnd, bool parentMulti, Role parentContext) const -> bool
    {
        if (end == begin + 1)
        {
            return false;
        }
        if (m_Items[begin].m_Role == SyntaxLayout::Role::IfArm)
        {
            return m_Items[begin].m_ArmLayout != 1;
        }
        if (Hard(m_Items[begin].m_Role))
        {
            return true;
        }
        auto width = FlatWidth(begin, end);
        if (!width)
        {
            return true;
        }
        const bool k_AngleWrappable = m_Items[begin].m_Role == SyntaxLayout::Role::AngleOpen &&
                                      m_Options.m_Wrapping == FormatOptions::Wrapping::Width &&
                                      HasTopLevelComma(begin, end);
        const bool k_ControlWrappable = m_Items[begin].m_Role == SyntaxLayout::Role::Control &&
                                        m_Options.m_Wrapping == FormatOptions::Wrapping::Width &&
                                        !ForControlHeader(begin, end) && HasTopLevelLogicalOp(begin, end);
        if (m_Items[begin].m_Role != SyntaxLayout::Role::List && !k_AngleWrappable && !k_ControlWrappable)
        {
            return false;
        }
        if (m_Options.m_Wrapping == FormatOptions::Wrapping::Always)
        {
            return true;
        }
        if (m_Options.m_Wrapping == FormatOptions::Wrapping::Preserve)
        {
            return NewlineBetween(m_Items[begin].m_Span.m_End, m_Items[end].m_Span.m_Start);
        }
        return !m_Out.Fits(*width + InlineTailWidth(end, limitEnd, parentMulti, parentContext));
    }
    // `[value; count]` takes no trailing comma: its top level holds a `;`.
    [[nodiscard]]
    auto RepeatLiteral(size_t begin, size_t end) const -> bool
    {
        for (size_t i = begin + 1; i < end; ++i)
        {
            if (Opening(m_Items[i]))
            {
                i = m_Closing[i];
            }
            else if (!m_Items[i].m_Comment && m_Items[i].m_Text == ";")
            {
                return true;
            }
        }
        return false;
    }
    void Suffix(size_t index, bool multi)
    {
        if (m_ExtraCommas.contains(index))
        {
            m_Out.Tight();
            m_Out.Write(",");
            if (multi)
            {
                m_Out.Line();
            }
        }
    }
    // A signature's `from a, b` (contextual `from`: not a field `from:`, a
    // binding or a call).
    auto BorrowSources(size_t i, size_t end, const Item* previous) const -> bool
    {
        if (m_Items[i].m_Text != "from" || !previous || i + 1 >= end || m_Items[i + 1].m_Comment)
        {
            return false;
        }
        static constexpr std::array<std::string_view, 6> k_NotBefore{"{", ",", "(", "let", "var", "."};
        static constexpr std::array<std::string_view, 7> k_NotAfter{":", "=", "(", ".", ",", ";", ")"};
        return std::find(k_NotBefore.begin(), k_NotBefore.end(), previous->m_Text) == k_NotBefore.end() &&
               std::find(k_NotAfter.begin(), k_NotAfter.end(), m_Items[i + 1].m_Text) == k_NotAfter.end();
    }
    // A Beta2026 conformance head (`struct T: A, B {`, `enum E: u8, Eq {`,
    // `interface I: A, B {`): measure from immediately after `:` to `{` or `;`.
    // Returns std::nullopt when a line comment, embedded newline, or hard block
    // forces wrapping.
    [[nodiscard]]
    auto ConformanceListWidth(size_t afterColon, size_t limitEnd, bool& hasComma) const -> std::optional<size_t>
    {
        hasComma = false;
        size_t len = 0;
        const Item* prev = nullptr;
        for (size_t k = afterColon + 1; k < limitEnd; ++k)
        {
            const auto& item = m_Items[k];
            if (item.m_LineComment || item.m_StatementEnd || item.m_Text.find('\n') != std::string::npos)
            {
                return std::nullopt;
            }
            if (item.m_Comment)
            {
                if (NewlineBetween(m_Items[k - 1].m_Span.m_End, item.m_Span.m_Start) ||
                    (k + 1 < m_Items.size() && NewlineBetween(item.m_Span.m_End, m_Items[k + 1].m_Span.m_Start)))
                {
                    return std::nullopt;
                }
                len += Columns(item.m_Text) + 1;
                prev = &item;
                continue;
            }
            if (item.m_Text == ";")
            {
                len += 1;
                break;
            }
            if (item.m_Text == "{")
            {
                if (m_Options.m_Braces == FormatOptions::Braces::Attached)
                {
                    len += (prev && SpaceBetween(prev, item) ? 1 : 0) + 1;
                }
                break;
            }
            if (item.m_Text == ",")
            {
                hasComma = true;
            }
            if (!prev || SpaceBetween(prev, item))
            {
                ++len; // leading space after `:` when !prev
            }
            len += Columns(item.m_Text);
            prev = &item;
            if (Opening(item))
            {
                const size_t k_NestedEnd = m_Closing[k];
                if (k_NestedEnd <= k || k_NestedEnd >= limitEnd)
                {
                    return std::nullopt;
                }
                if (Hard(item.m_Role) && k_NestedEnd > k + 1)
                {
                    return std::nullopt;
                }
                for (size_t m = k + 1; m <= k_NestedEnd; ++m)
                {
                    const auto& nested = m_Items[m];
                    if (nested.m_LineComment || nested.m_StatementEnd ||
                        nested.m_Text.find('\n') != std::string::npos ||
                        (nested.m_Comment && (NewlineBetween(m_Items[m - 1].m_Span.m_End, nested.m_Span.m_Start) ||
                                              (m + 1 < m_Items.size() &&
                                               NewlineBetween(nested.m_Span.m_End, m_Items[m + 1].m_Span.m_Start)))) ||
                        (Opening(nested) && Hard(nested.m_Role) && m_Closing[m] > m + 1))
                    {
                        return std::nullopt;
                    }
                    if (nested.m_Comment || SpaceBetween(prev, nested))
                    {
                        ++len;
                    }
                    len += Columns(nested.m_Text);
                    prev = &nested;
                }
                k = k_NestedEnd;
            }
        }
        return len;
    }
    void Render(size_t begin, size_t end, Role context, bool multi)
    {
        const Item* previous = nullptr;
        // IS1 C2: `struct S impl A, B {` / `u32 impl A, B;`: the conformance list's
        // commas stay on the head line (a top-level `,` otherwise breaks).
        bool conformanceHead = false;
        bool conformanceWrapped = false;
        bool typeDeclHead = false;
        bool exprCont = false;
        for (size_t i = begin; i < end; ++i)
        {
            if (m_Out.HasError())
            {
                return;
            }
            const auto& item = m_Items[i];
            const bool k_IsBetaTypeKw =
                m_Options.m_LanguageMode == LanguageMode::Beta2026 && context == SyntaxLayout::Role::None &&
                !item.m_Comment && (item.m_Text == "struct" || item.m_Text == "enum" || item.m_Text == "interface");
            // R4-14 (D949): `fn f(..): &T from a, b {` keeps its source list on the
            // head line too.
            if (!item.m_Comment && (item.m_Text == "impl" || BorrowSources(i, end, previous)))
            {
                conformanceHead = true;
            }
            else if (k_IsBetaTypeKw)
            {
                typeDeclHead = true;
            }
            else if (!item.m_Comment && (item.m_Text == ";" || item.m_Text == "{"))
            {
                if (conformanceWrapped)
                {
                    m_Out.Unindent();
                    conformanceWrapped = false;
                    if (item.m_Text == "{")
                    {
                        m_Out.Line();
                    }
                }
                conformanceHead = false;
                typeDeclHead = false;
            }
            if (multi && i > 0 && m_Out.StartsLine() && item.m_NewlinesBefore >= 2)
            {
                m_Out.Line(2);
            }
            if (item.m_Comment)
            {
                if (i > 0 && item.m_NewlinesBefore == 0)
                {
                    m_Out.AttachComment();
                }
                else
                {
                    m_Out.Line();
                }
                m_Out.Write(item.m_Text);
                if (item.m_LineComment || item.m_Text.find('\n') != std::string::npos ||
                    (i + 1 < m_Items.size() && m_Items[i + 1].m_NewlinesBefore >= 1))
                {
                    m_Out.Line();
                }
                else
                {
                    m_Out.Space();
                }
                continue;
            }
            if (SpaceBetween(previous, item))
            {
                m_Out.Space();
            }
            if (Opening(item))
            {
                const size_t k_Last = m_Closing[i];
                if (item.m_Role == SyntaxLayout::Role::IfArm && item.m_ArmLayout == 0)
                {
                    IfChain(i, end, multi, context);
                }
                const bool k_Wrapped = Multiline(i, k_Last, end, multi, context);
                if ((Hard(item.m_Role) || (item.m_Role == SyntaxLayout::Role::IfArm && k_Wrapped)) &&
                    m_Options.m_Braces == FormatOptions::Braces::NextLine)
                {
                    m_Out.Line();
                }
                m_Out.Write(item.m_Text);
                // D1104: an import group `a::{X, Y}` and receiver view `.{a, &b}` stay
                // tight.
                const bool k_Padded = item.m_Text == "{" && k_Last > i + 1 &&
                                      !(previous && (previous->m_Text == "::" || previous->m_Text == "."));
                if (k_Wrapped)
                {
                    m_Out.Line();
                    m_Out.Indent();
                    if (m_Options.m_Commas == FormatOptions::Commas::Multiline &&
                        (item.m_Role == SyntaxLayout::Role::List || item.m_Role == SyntaxLayout::Role::Enum))
                    {
                        size_t tail = k_Last - 1;
                        while (tail > i && m_Items[tail].m_Comment)
                        {
                            --tail;
                        }
                        if (tail > i && m_Items[tail].m_Text != "," && m_Items[tail].m_Text != "..." &&
                            !RepeatLiteral(i, k_Last))
                        {
                            m_ExtraCommas.insert(tail);
                        }
                    }
                }
                else if (k_Padded)
                {
                    m_Out.Space();
                }
                Render(i + 1, k_Last, item.m_Role, k_Wrapped);
                if (k_Wrapped)
                {
                    m_Out.Unindent();
                    m_Out.Line();
                }
                else
                {
                    m_Out.Tight();
                    if (k_Padded)
                    {
                        m_Out.Space();
                    }
                }
                m_Out.Write(m_Items[k_Last].m_Text);
                Suffix(k_Last, multi);
                if (item.m_Role == SyntaxLayout::Role::Block || item.m_Role == SyntaxLayout::Role::Members ||
                    item.m_Role == SyntaxLayout::Role::Enum || m_Items[k_Last].m_StatementEnd)
                {
                    const auto k_Next = k_Last + 1 < end ? m_Items[k_Last + 1].m_Text : "";
                    if (k_Next != "else" && k_Next != "," && k_Next != ";" && k_Next != ")")
                    {
                        m_Out.Line();
                    }
                }
                previous = &m_Items[k_Last];
                i = k_Last;
                continue;
            }
            m_Out.Write(item.m_Text);
            Suffix(i, multi);
            if (typeDeclHead && item.m_Text == ":")
            {
                typeDeclHead = false;
                conformanceHead = true;
                if (m_Options.m_Wrapping == FormatOptions::Wrapping::Width)
                {
                    bool hasComma = false;
                    const auto k_ListWidth = ConformanceListWidth(i, end, hasComma);
                    if (!k_ListWidth || (!m_Out.Fits(*k_ListWidth) && hasComma))
                    {
                        conformanceWrapped = true;
                        m_Out.Indent();
                        m_Out.Line();
                    }
                }
            }
            else if (m_Options.m_Wrapping == FormatOptions::Wrapping::Width && LogicalContext(context) &&
                     (item.m_Text == "&&" || item.m_Text == "||") && !m_Out.Fits(1 + LogicalClauseWidth(i, end, multi)))
            {
                if (!exprCont)
                {
                    m_Out.Indent();
                    exprCont = true;
                }
                m_Out.Line();
            }
            else if (item.m_Text == ";")
            {
                if (exprCont)
                {
                    m_Out.Unindent();
                    exprCont = false;
                }
                // `for (init; condition; step)` and repeat literals `[value; count]`
                // stay on a line.
                if (context == SyntaxLayout::Role::Control || context == SyntaxLayout::Role::List)
                {
                    m_Out.Space();
                }
                else
                {
                    m_Out.Line();
                }
            }
            else if (item.m_Text == ",")
            {
                if (conformanceWrapped || (multi && context != SyntaxLayout::Role::Control && !conformanceHead))
                {
                    m_Out.Line();
                }
                else
                {
                    m_Out.Space();
                }
            }
            else if (item.m_StatementEnd)
            {
                if (exprCont)
                {
                    m_Out.Unindent();
                    exprCont = false;
                }
                const auto k_Next = i + 1 < end ? m_Items[i + 1].m_Text : "";
                if (k_Next != "else" && k_Next != "," && k_Next != ";" && k_Next != ")")
                {
                    m_Out.Line();
                }
            }
            previous = &item;
        }
        if (exprCont)
        {
            m_Out.Unindent();
        }
        if (conformanceWrapped)
        {
            m_Out.Unindent();
        }
    }

    // Beta2026 field delegation parens in `struct Player: Living(health), Spawnable {`
    // carry Role::None from the parser; mark them Tight so SpaceBetween emits
    // `Living(health)` rather than `Living (health)`.
    void MarkBeta2026DelegationParens()
    {
        if (m_Options.m_LanguageMode != LanguageMode::Beta2026)
        {
            return;
        }
        size_t braceDepth = 0;
        size_t angleDepth = 0;
        bool typeDeclHead = false;
        bool afterColon = false;
        for (auto& item : m_Items)
        {
            if (item.m_Comment)
            {
                continue;
            }
            if (item.m_Text == "{")
            {
                ++braceDepth;
                typeDeclHead = false;
                afterColon = false;
                angleDepth = 0;
                continue;
            }
            if (item.m_Text == "}")
            {
                if (braceDepth > 0)
                {
                    --braceDepth;
                }
                continue;
            }
            if (braceDepth > 0)
            {
                continue;
            }
            if (item.m_Text == "struct" || item.m_Text == "enum" || item.m_Text == "interface")
            {
                typeDeclHead = true;
                afterColon = false;
                angleDepth = 0;
            }
            else if (typeDeclHead)
            {
                if (item.m_Role == SyntaxLayout::Role::AngleOpen)
                {
                    ++angleDepth;
                }
                else if (item.m_Role == SyntaxLayout::Role::AngleClose && angleDepth > 0)
                {
                    --angleDepth;
                }
                else if (angleDepth == 0 && item.m_Text == ":")
                {
                    afterColon = true;
                }
                else if (item.m_Text == ";")
                {
                    typeDeclHead = false;
                    afterColon = false;
                    angleDepth = 0;
                }
                else if (afterColon && angleDepth == 0 && item.m_Text == "(")
                {
                    item.m_Role = SyntaxLayout::Role::Tight;
                }
            }
        }
    }

    // Marks call `(` tokens after `.name` or `::name` so member/path calls named like spaced words
    // (`world.spawn()`, `World::spawn()`, `world.in()`) stay tight while preserving Role::List.
    void MarkMemberCallParens()
    {
        const Item* prev = nullptr;
        const Item* prev2 = nullptr;
        for (auto& item : m_Items)
        {
            if (item.m_Comment)
            {
                continue;
            }
            if (item.m_Text == "(" && item.m_Role == SyntaxLayout::Role::List && prev && prev2 &&
                prev->m_Kind == Token::Kind::Word && (prev2->m_Text == "." || prev2->m_Text == "::"))
            {
                item.m_MemberCall = true;
            }
            prev2 = prev;
            prev = &item;
        }
    }

    // A pattern bound's `-` (parser pattern_literal) carries no Prefix role: mark
    // it when it starts a pattern alternative or range end, so `-5..=-1` is not
    // printed `- 5..=- 1`.
    void MarkPatternSigns()
    {
        const Item* before = nullptr;
        for (size_t i = 0; i < m_Items.size(); ++i)
        {
            auto& item = m_Items[i];
            if (item.m_Comment)
            {
                continue;
            }
            if (item.m_Text == "-" && item.m_Role == SyntaxLayout::Role::None && before &&
                (before->m_Text == "..=" || before->m_Text == ".." || before->m_Text == "|" || before->m_Text == "," ||
                 before->m_Text == "{" || before->m_Text == "(" || before->m_Text == ":") &&
                i + 1 < m_Items.size() && m_Items[i + 1].m_Kind == Token::Kind::Number)
            {
                item.m_Role = SyntaxLayout::Role::Prefix;
            }
            before = &item;
        }
    }

public:
    Formatter(const Source& source, const Syntax& syntax, const FormatOptions& options)
        : m_Source(source), m_Options(options), m_Out(options)
    {
        m_Items.reserve(syntax.m_Layout.m_Tokens.size() + syntax.m_Trivia.size());
        for (const auto& token : syntax.m_Layout.m_Tokens)
        {
            m_Items.push_back({token.m_Text, token.m_Span, syntax.m_Layout.RoleAt(token.m_Span.m_Start), token.m_Kind});
            m_Items.back().m_StatementEnd =
                std::binary_search(syntax.m_StatementEnds.begin(), syntax.m_StatementEnds.end(), token.m_Span.m_End);
        }
        for (const auto& trivia : syntax.m_Trivia)
        {
            if (trivia.m_Kind == Trivia::Kind::LineComment || trivia.m_Kind == Trivia::Kind::BlockComment)
            {
                m_Items.push_back({CommentText(source, trivia), trivia.m_Span, SyntaxLayout::Role::None,
                                   Token::Kind::Symbol, true, trivia.m_Kind == Trivia::Kind::LineComment});
            }
        }
        std::sort(m_Items.begin(), m_Items.end(),
                  [](const auto& left, const auto& right)
                  {
                      return left.m_Span.m_Start < right.m_Span.m_Start;
                  });
        MarkPatternSigns();
        MarkBeta2026DelegationParens();
        MarkMemberCallParens();
        if (!m_Items.empty())
        {
            m_Items[0].m_NewlinesBefore = 0;
            for (size_t i = 1; i < m_Items.size(); ++i)
            {
                m_Items[i].m_NewlinesBefore =
                    CountNewlines(m_Source.m_Text, m_Items[i - 1].m_Span.m_End, m_Items[i].m_Span.m_Start);
            }
        }
        if (m_Options.m_SortImports)
        {
            SortImportRuns(m_Items, m_Source.m_Text);
        }
        m_Closing.resize(m_Items.size());
        std::vector<size_t> stack;
        for (size_t i = 0; i < m_Items.size(); ++i)
        {
            if (Opening(m_Items[i]))
            {
                stack.push_back(i);
            }
            else if (!m_Items[i].m_Comment &&
                     (m_Items[i].m_Text == ")" || m_Items[i].m_Text == "}" || m_Items[i].m_Text == "]" ||
                      m_Items[i].m_Role == SyntaxLayout::Role::AngleClose))
            {
                if (stack.empty())
                {
                    m_InitError.emplace("FMT0002", "formatter delimiter mismatch");
                    return;
                }
                m_Closing[stack.back()] = i;
                stack.pop_back();
            }
        }
        if (!stack.empty())
        {
            m_InitError.emplace("FMT0002", "formatter unclosed delimiter");
        }
    }
    auto Run() -> std::expected<std::string, FormatError>
    {
        if (m_InitError)
        {
            return std::unexpected(*m_InitError);
        }
        Render(0, m_Items.size(), SyntaxLayout::Role::None, true);
        auto text = m_Out.Finish();
        if (!text)
        {
            return std::unexpected(text.error());
        }
        return m_Source.m_Text.starts_with("\xef\xbb\xbf") ? "\xef\xbb\xbf" + *text : std::move(*text);
    }
};
auto Signature(const Source& source, const Syntax& syntax, bool sortImports = false) -> std::vector<std::string>
{
    if (sortImports)
    {
        struct SigItem
        {
            std::string m_Text;
            std::string m_Sig;
            Span m_Span;
            bool m_Comment = false;
        };
        std::vector<SigItem> items;
        items.reserve(syntax.m_Layout.m_Tokens.size() + syntax.m_Trivia.size());
        for (size_t i = 0; i < syntax.m_Layout.m_Tokens.size(); ++i)
        {
            const auto& token = syntax.m_Layout.m_Tokens[i];
            if (token.m_Text == "," && i + 1 < syntax.m_Layout.m_Tokens.size() &&
                (syntax.m_Layout.m_Tokens[i + 1].m_Text == ")" || syntax.m_Layout.m_Tokens[i + 1].m_Text == "}" ||
                 syntax.m_Layout.m_Tokens[i + 1].m_Text == "]"))
            {
                continue;
            }
            items.push_back(
                {token.m_Text, std::to_string(std::to_underlying(token.m_Kind)) + ':' + token.m_Text, token.m_Span});
        }
        for (const auto& trivia : syntax.m_Trivia)
        {
            if (trivia.m_Kind != Trivia::Kind::Whitespace)
            {
                const auto k_Text = CommentText(source, trivia);
                items.push_back({k_Text, "trivia:" + k_Text, trivia.m_Span, true});
            }
        }
        std::stable_sort(items.begin(), items.end(),
                         [](const SigItem& left, const SigItem& right)
                         {
                             return left.m_Span.m_Start < right.m_Span.m_Start;
                         });
        SortImportRuns(items, source.m_Text);
        std::vector<std::string> result;
        result.reserve(items.size());
        for (auto& item : items)
        {
            result.push_back(std::move(item.m_Sig));
        }
        return result;
    }
    std::vector<std::pair<size_t, std::string>> pieces;
    pieces.reserve(syntax.m_Layout.m_Tokens.size() + syntax.m_Trivia.size());
    for (size_t i = 0; i < syntax.m_Layout.m_Tokens.size(); ++i)
    {
        const auto& token = syntax.m_Layout.m_Tokens[i];
        if (token.m_Text == "," && i + 1 < syntax.m_Layout.m_Tokens.size() &&
            (syntax.m_Layout.m_Tokens[i + 1].m_Text == ")" || syntax.m_Layout.m_Tokens[i + 1].m_Text == "}" ||
             syntax.m_Layout.m_Tokens[i + 1].m_Text == "]"))
        {
            continue;
        }
        pieces.push_back({token.m_Span.m_Start, std::to_string(std::to_underlying(token.m_Kind)) + ':' + token.m_Text});
    }
    for (const auto& trivia : syntax.m_Trivia)
    {
        if (trivia.m_Kind != Trivia::Kind::Whitespace)
        {
            pieces.push_back({trivia.m_Span.m_Start, "trivia:" + CommentText(source, trivia)});
        }
    }
    std::sort(pieces.begin(), pieces.end());
    std::vector<std::string> result;
    result.reserve(pieces.size());
    for (const auto& piece : pieces)
    {
        result.push_back(piece.second);
    }
    return result;
}
auto RecordStop(Source& source, std::string code, std::string message, Span span) -> FormatError
{
    RecordFailure(source, Diagnostic{std::move(code), std::move(message), span, source.Locate(span)});
    return FormatError("FMT0003", "source cannot be formatted safely; no edits applied");
}
} // namespace
auto FormatSource(Source& source, const FormatOptions& options) -> std::expected<std::string, FormatError>
{
    if (options.m_IndentWidth < 1 || options.m_IndentWidth > 16 || options.m_LineWidth < 40 ||
        options.m_LineWidth > 240 ||
        (options.m_Braces != FormatOptions::Braces::Attached && options.m_Braces != FormatOptions::Braces::NextLine) ||
        (options.m_Wrapping != FormatOptions::Wrapping::Width &&
         options.m_Wrapping != FormatOptions::Wrapping::Preserve &&
         options.m_Wrapping != FormatOptions::Wrapping::Always) ||
        (options.m_Commas != FormatOptions::Commas::Keep && options.m_Commas != FormatOptions::Commas::Multiline) ||
        (options.m_Newline != FormatOptions::Newline::Auto && options.m_Newline != FormatOptions::Newline::Lf &&
         options.m_Newline != FormatOptions::Newline::Crlf) ||
        (options.m_LanguageMode != LanguageMode::Legacy && options.m_LanguageMode != LanguageMode::Beta2026))
    {
        return std::unexpected(RecordStop(source, "E0005", "invalid formatter configuration", {0, 0}));
    }
    auto original = ParseSyntax(source, options.m_LanguageMode);
    if (!original)
    {
        return std::unexpected(FormatError("FMT0003", "source cannot be formatted safely; no edits applied"));
    }
    // The output carries one line end everywhere outside comments, so the
    // reformat below
    // (`auto` again, on the output) picks the same one.
    const auto k_Resolve = [&](const Source& text, const Syntax& tree)
    {
        FormatOptions resolved = options;
        if (resolved.m_Newline == FormatOptions::Newline::Auto)
        {
            resolved.m_Newline = DetectNewline(text, tree);
        }
        return resolved;
    };
    auto result = Formatter(source, *original, k_Resolve(source, *original)).Run();
    if (!result)
    {
        return std::unexpected(result.error());
    }
    if (result->size() > SourceSizeLimit())
    {
        return std::unexpected(
            RecordStop(source, "E0002", "formatted source exceeds " + SourceSizeLimitText(), {0, 0}));
    }
    Source formatted{source.m_Path, *result, {}};
    auto checked = ParseSyntax(formatted, options.m_LanguageMode);
    if (!checked)
    {
        return std::unexpected(
            RecordStop(source, "F0001", "formatter could not reparse its output; source unchanged", {0, 0}));
    }
    if (Signature(source, *original, options.m_SortImports) == Signature(formatted, *checked, options.m_SortImports))
    {
        auto reformat = Formatter(formatted, *checked, k_Resolve(formatted, *checked)).Run();
        if (!reformat)
        {
            return std::unexpected(reformat.error());
        }
        if (*reformat == *result)
        {
            return std::move(*result);
        }
    }
    return std::unexpected(
        RecordStop(source, "F0001", "formatter cannot safely preserve this syntax; source unchanged", {0, 0}));
}
} // namespace Agni
