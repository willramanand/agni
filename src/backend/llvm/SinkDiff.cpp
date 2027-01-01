#include "backend/llvm/SinkDiff.hpp"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <map>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "backend/llvm/SinkCheck.hpp"

namespace Agni
{

namespace
{
auto IsLlvmIdentChar(char ch) noexcept -> bool
{
    const auto k_Byte = static_cast<unsigned char>(ch);
    return std::isalnum(k_Byte) != 0 || ch == '_' || ch == '.' || ch == '$' || ch == '-';
}

// Advances past a double-quoted LLVM string or identifier starting at `openQuote`.
// Handles backslash escapes (`\"`, `\\`, and `\XX` hex escapes).
auto SkipQuotedString(std::string_view text, size_t openQuote) noexcept -> size_t
{
    size_t pos = openQuote + 1;
    while (pos < text.size())
    {
        const char k_Ch = text[pos];
        if (k_Ch == '\\' && pos + 1 < text.size())
        {
            pos += 2;
            continue;
        }
        ++pos;
        if (k_Ch == '"')
        {
            return pos;
        }
    }
    return text.size();
}

// Reads an LLVM global identifier (`@name` or `@"quoted"`) starting at `at`.
auto ReadLlvmGlobalName(std::string_view text, size_t at) noexcept -> std::string_view
{
    if (at >= text.size() || text[at] != '@')
    {
        return {};
    }
    if (at + 1 < text.size() && text[at + 1] == '"')
    {
        const size_t k_End = SkipQuotedString(text, at + 1);
        if (k_End <= at + 2 || text[k_End - 1] != '"')
        {
            return {};
        }
        return text.substr(at, k_End - at);
    }
    size_t end = at + 1;
    while (end < text.size() && IsLlvmIdentChar(text[end]))
    {
        ++end;
    }
    return end > at + 1 ? text.substr(at, end - at) : std::string_view{};
}

// `line` with every `#N` or `!N` outside a quoted string or comment replaced by its body.
auto InlineGroups(const std::string& line, const std::map<std::string, std::string>& groups) -> std::string
{
    std::string out;
    out.reserve(line.size());
    for (size_t i = 0; i < line.size(); ++i)
    {
        const char k_C = line[i];
        if (k_C == '"')
        {
            const size_t k_End = SkipQuotedString(line, i);
            out.append(line, i, k_End - i);
            i = k_End - 1;
            continue;
        }
        if (k_C == ';')
        {
            out.append(line, i, line.size() - i);
            break;
        }
        if ((k_C == '#' || k_C == '!') && i + 1 < line.size() && std::isdigit(static_cast<unsigned char>(line[i + 1])))
        {
            size_t end = i + 1;
            while (end < line.size() && std::isdigit(static_cast<unsigned char>(line[end])))
            {
                ++end;
            }
            const auto k_Found = groups.find(line.substr(i, end - i));
            if (k_Found != groups.end())
            {
                out += k_Found->second;
                i = end - 1;
                continue;
            }
        }
        out += k_C;
    }
    return out;
}
// The key an entity sorts and reports under: `@name` of a function or global,
// `%name` of a type, else the line itself.
auto EntityKey(const std::string& first) -> std::string
{
    if (first.starts_with("define ") || first.starts_with("declare "))
    {
        const auto k_At = first.find('@');
        const auto k_Open = first.find('(', k_At);
        if (k_At != std::string::npos && k_Open != std::string::npos)
        {
            return first.substr(k_At, k_Open - k_At);
        }
    }
    if (!first.empty() && (first[0] == '@' || first[0] == '%'))
    {
        const auto k_Equals = first.find(" = ");
        if (k_Equals != std::string::npos)
        {
            return first.substr(0, k_Equals);
        }
    }
    return first;
}
auto ParseUint64(std::string_view text, uint64_t& value) -> bool
{
    const char* begin = text.data();
    const char* end = begin + text.size();
    const auto [k_Ptr, k_Ec] = std::from_chars(begin, end, value);
    return k_Ec == std::errc{} && k_Ptr == end;
}
auto ParseInt64(std::string_view text, int64_t& value) -> bool
{
    const char* begin = text.data();
    const char* end = begin + text.size();
    const auto [k_Ptr, k_Ec] = std::from_chars(begin, end, value);
    return k_Ec == std::errc{} && k_Ptr == end;
}
auto CheckedAddU64(uint64_t lhs, uint64_t rhs, uint64_t& out) noexcept -> bool
{
    if (lhs > std::numeric_limits<uint64_t>::max() - rhs)
    {
        return false;
    }
    out = lhs + rhs;
    return true;
}
auto CheckedMulU64(uint64_t lhs, uint64_t rhs, uint64_t& out) noexcept -> bool
{
    if (lhs != 0 && rhs > std::numeric_limits<uint64_t>::max() / lhs)
    {
        return false;
    }
    out = lhs * rhs;
    return true;
}
auto CheckedAddI64(int64_t lhs, int64_t rhs, int64_t& out) noexcept -> bool
{
    if ((rhs > 0 && lhs > std::numeric_limits<int64_t>::max() - rhs) ||
        (rhs < 0 && lhs < std::numeric_limits<int64_t>::min() - rhs))
    {
        return false;
    }
    out = lhs + rhs;
    return true;
}
auto CheckedMulI64(int64_t lhs, int64_t rhs, int64_t& out) noexcept -> bool
{
    if (lhs == 0 || rhs == 0)
    {
        out = 0;
        return true;
    }
    if (lhs == -1 && rhs == std::numeric_limits<int64_t>::min())
    {
        return false;
    }
    if (rhs == -1 && lhs == std::numeric_limits<int64_t>::min())
    {
        return false;
    }
    if (lhs > 0 && rhs > 0 && lhs > std::numeric_limits<int64_t>::max() / rhs)
    {
        return false;
    }
    if (lhs < 0 && rhs < 0 && lhs < std::numeric_limits<int64_t>::max() / rhs)
    {
        return false;
    }
    if (lhs > 0 && rhs < 0 && rhs < std::numeric_limits<int64_t>::min() / lhs)
    {
        return false;
    }
    if (lhs < 0 && rhs > 0 && lhs < std::numeric_limits<int64_t>::min() / rhs)
    {
        return false;
    }
    out = lhs * rhs;
    return true;
}
auto AlignUpU64(uint64_t value, uint64_t align, uint64_t& out) noexcept -> bool
{
    if (align <= 1)
    {
        out = value;
        return true;
    }
    const uint64_t k_Rem = value % align;
    if (k_Rem == 0)
    {
        out = value;
        return true;
    }
    return CheckedAddU64(value, align - k_Rem, out);
}
void SkipSpaces(std::string_view text, size_t& pos) noexcept
{
    while (pos < text.size() && (text[pos] == ' ' || text[pos] == '\t'))
    {
        ++pos;
    }
}
// Strips a basic block label's trailing `; preds = ...` annotation only when
// the line is a recognized LLVM label line inside a function body.
void StripLabelPredComment(std::string& line)
{
    static constexpr std::string_view k_Preds = "; preds = ";
    if (line.empty() || line[0] == ' ')
    {
        return;
    }
    size_t pos = 0;
    if (line[0] == '"')
    {
        const size_t k_End = SkipQuotedString(line, 0);
        if (k_End <= 2 || k_End >= line.size() || line[k_End - 1] != '"')
        {
            return;
        }
        pos = k_End;
    }
    else
    {
        while (pos < line.size() && IsLlvmIdentChar(line[pos]))
        {
            ++pos;
        }
    }
    if (pos == 0 || pos >= line.size() || line[pos] != ':')
    {
        return;
    }
    const size_t k_Colon = pos;
    ++pos;
    SkipSpaces(line, pos);
    if (line.compare(pos, k_Preds.size(), k_Preds) == 0)
    {
        line.erase(k_Colon + 1);
    }
}
// Byte size of a GEP element type spelled `name`, 0 when the fold does not know
// it: `iN` (N a multiple of 8, a power-of-two byte count: alloc size = store
// size), `half` / `float` / `double`. Other types (`ptr`, structs, arrays) stay
// unfolded (target-dependent sizes).
auto NullGepElementSize(const std::string& name) -> uint64_t
{
    if (name == "half")
    {
        return 2;
    }
    if (name == "float")
    {
        return 4;
    }
    if (name == "double")
    {
        return 8;
    }
    if (name.size() < 2 || name[0] != 'i' ||
        !std::all_of(name.begin() + 1, name.end(),
                     [](char c)
                     {
                         return std::isdigit(static_cast<unsigned char>(c)) != 0;
                     }))
    {
        return 0;
    }
    uint64_t bits = 0;
    if (!ParseUint64(std::string_view(name).substr(1), bits))
    {
        return 0;
    }
    const auto k_Bytes = bits / 8;
    return bits % 8 == 0 && k_Bytes <= 16 && (k_Bytes & (k_Bytes - 1)) == 0 ? k_Bytes : 0;
}
// The built module keeps the IRBuilder's DataLayout-free fold of a GEP from
// null
// (`getelementptr [inbounds] (T, ptr null, i64 N)`, memory::without_provenance
// of a constant and offsets of it); the parsed text's instruction folds with
// the DataLayout to `inttoptr (i64 N*size(T) to ptr)`. Same value: spell both
// the second way (h2-6d; wider and inbounds forms h2-3b-leftovers).
void FoldNullByteGep(std::string& line)
{
    static constexpr std::string_view k_Head = "getelementptr ";
    static constexpr std::string_view k_Inbounds = "inbounds ";
    static constexpr std::string_view k_Base = ", ptr null, i64 ";
    for (size_t at = 0; at < line.size();)
    {
        const char k_Ch = line[at];
        if (k_Ch == '"')
        {
            at = SkipQuotedString(line, at);
            continue;
        }
        if (k_Ch == ';')
        {
            break;
        }
        if (k_Ch != 'g' || (at > 0 && IsLlvmIdentChar(line[at - 1])) || line.compare(at, k_Head.size(), k_Head) != 0)
        {
            ++at;
            continue;
        }
        auto open = at + k_Head.size();
        if (line.compare(open, k_Inbounds.size(), k_Inbounds) == 0)
        {
            open += k_Inbounds.size();
        }
        const auto k_Comma = line.find(k_Base, open);
        if (open >= line.size() || line[open] != '(' || k_Comma == std::string::npos)
        {
            at = open;
            continue;
        }
        const auto k_Size = NullGepElementSize(line.substr(open + 1, k_Comma - open - 1));
        const auto k_Digits = k_Comma + k_Base.size();
        const bool k_Negative = k_Digits < line.size() && line[k_Digits] == '-';
        auto end = k_Digits + (k_Negative ? 1 : 0);
        while (end < line.size() && std::isdigit(static_cast<unsigned char>(line[end])) != 0)
        {
            ++end;
        }
        // An offset past i64 is left alone (no wrap arithmetic here).
        const auto k_First = k_Digits + (k_Negative ? 1 : 0);
        const auto k_Magnitude = std::string_view(line).substr(k_First, end - k_First);
        uint64_t count = 0;
        if (k_Size == 0 || k_Magnitude.empty() || k_Magnitude.size() > 18 || end >= line.size() || line[end] != ')' ||
            !ParseUint64(k_Magnitude, count) || count > static_cast<uint64_t>(INT64_MAX) / k_Size)
        {
            at = open;
            continue;
        }
        const auto k_Offset = static_cast<int64_t>(count * k_Size);
        const auto k_Folded = "inttoptr (i64 " + std::to_string(k_Negative ? -k_Offset : k_Offset) + " to ptr)";
        line.replace(at, end + 1 - at, k_Folded);
        at += k_Folded.size();
    }
}
using Entities = std::vector<std::pair<std::string, std::vector<std::string>>>;
auto ParseEntities(const std::string& printed) -> Entities
{
    std::istringstream lines(printed);
    std::string line;
    std::map<std::string, std::string> groups;
    std::vector<std::vector<std::string>> raw;
    bool inFunction = false;
    while (std::getline(lines, line))
    {
        if (inFunction)
        {
            raw.back().push_back(line);
            inFunction = line != "}";
            continue;
        }
        // `!N = ...`: metadata definitions (branch_weights, etc.) inlined into
        // instructions; other `!` lines (named metadata like `!llvm.module.flags`)
        // are skipped (D75).
        if (line.size() > 1 && line[0] == '!' && std::isdigit(static_cast<unsigned char>(line[1])))
        {
            if (const auto k_Equals = line.find(" = "); k_Equals != std::string::npos)
            {
                groups[line.substr(0, k_Equals)] = line.substr(k_Equals + 3);
            }
            continue;
        }
        if (line.empty() || line[0] == ';' || line[0] == '!' || line.starts_with("source_filename"))
        {
            continue;
        }
        if (line.starts_with("attributes #"))
        {
            const auto k_Equals = line.find(" = ");
            groups[line.substr(11, k_Equals - 11)] = line.substr(k_Equals + 3);
            continue;
        }
        raw.push_back({line});
        inFunction = line.starts_with("define ") && line.back() == '{';
    }
    Entities out;
    out.reserve(raw.size());
    for (auto& entity : raw)
    {
        for (auto& entityLine : entity)
        {
            entityLine = InlineGroups(entityLine, groups);
            FoldNullByteGep(entityLine);
        }
        // Comments inside a body (a label's `; preds = ...` follows use-list order,
        // which a parsed and a built module need not share) are not IR.
        std::erase_if(entity,
                      [](const std::string& bodyLine)
                      {
                          const auto k_First = bodyLine.find_first_not_of(' ');
                          return k_First == std::string::npos || bodyLine[k_First] == ';';
                      });
        const bool k_IsFunction =
            !entity.empty() && entity.front().starts_with("define ") && entity.front().back() == '{';
        if (k_IsFunction)
        {
            for (size_t i = 1; i + 1 < entity.size(); ++i)
            {
                StripLabelPredComment(entity[i]);
            }
        }
        out.emplace_back(EntityKey(entity.front()), std::move(entity));
    }
    std::sort(out.begin(), out.end());
    return out;
}
auto Mismatch(const std::string& key, const std::vector<std::string>* text, const std::vector<std::string>* llvm)
    -> std::string
{
    size_t i = 0;
    while (text && llvm && i < text->size() && i < llvm->size() && (*text)[i] == (*llvm)[i])
    {
        ++i;
    }
    const auto k_Line = [i](const std::vector<std::string>* side) -> std::string
    {
        return side && i < side->size() ? (*side)[i] : std::string("<none>");
    };
    return "mismatch in " + key + ": text '" + k_Line(text) + "' vs llvm '" + k_Line(llvm) + "'";
}
} // namespace
namespace LlvmInternal
{
auto CompareSinkIr(const std::string& textPrinted, const std::string& llvmPrinted) -> std::string
{
    const auto k_TextEntities = ParseEntities(textPrinted);
    const auto k_LlvmEntities = ParseEntities(llvmPrinted);
    size_t t = 0;
    size_t l = 0;
    while (t < k_TextEntities.size() || l < k_LlvmEntities.size())
    {
        const auto* a = t < k_TextEntities.size() ? &k_TextEntities[t] : nullptr;
        const auto* b = l < k_LlvmEntities.size() ? &k_LlvmEntities[l] : nullptr;
        if (a && b && *a == *b)
        {
            ++t;
            ++l;
            continue;
        }
        if (a && b && a->first == b->first)
        {
            return Mismatch(a->first, &a->second, &b->second);
        }
        if (a && (!b || a->first < b->first))
        {
            return Mismatch(a->first, &a->second, nullptr);
        }
        return Mismatch(b->first, nullptr, &b->second);
    }
    return "";
}
} // namespace LlvmInternal

struct LlvmTypeLayout
{
    enum class Kind : uint8_t
    {
        Scalar,
        Array,
        Struct,
    };
    Kind m_Kind = Kind::Scalar;
    uint64_t m_Size = 0;
    uint64_t m_Align = 1;
    uint64_t m_ArrayCount = 0;
    bool m_IsI8 = false;
    std::vector<LlvmTypeLayout> m_Children;
    std::vector<uint64_t> m_FieldOffsets;
};

auto ParseLlvmType(std::string_view text, size_t& pos, int depth) -> std::optional<LlvmTypeLayout>
{
    if (depth > 32)
    {
        return std::nullopt;
    }
    SkipSpaces(text, pos);
    if (pos >= text.size())
    {
        return std::nullopt;
    }
    if (text[pos] == '[')
    {
        ++pos;
        SkipSpaces(text, pos);
        const size_t k_CountStart = pos;
        while (pos < text.size() && std::isdigit(static_cast<unsigned char>(text[pos])) != 0)
        {
            ++pos;
        }
        uint64_t count = 0;
        if (pos == k_CountStart || !ParseUint64(text.substr(k_CountStart, pos - k_CountStart), count))
        {
            return std::nullopt;
        }
        SkipSpaces(text, pos);
        if (pos >= text.size() || text[pos] != 'x')
        {
            return std::nullopt;
        }
        ++pos;
        auto elem = ParseLlvmType(text, pos, depth + 1);
        if (!elem)
        {
            return std::nullopt;
        }
        SkipSpaces(text, pos);
        if (pos >= text.size() || text[pos] != ']')
        {
            return std::nullopt;
        }
        ++pos;
        uint64_t totalSize = 0;
        if (!CheckedMulU64(count, elem->m_Size, totalSize))
        {
            return std::nullopt;
        }
        LlvmTypeLayout out;
        out.m_Kind = LlvmTypeLayout::Kind::Array;
        out.m_Size = totalSize;
        out.m_Align = elem->m_Align;
        out.m_ArrayCount = count;
        out.m_Children.push_back(std::move(*elem));
        return out;
    }
    const bool k_Packed = text.compare(pos, 2, "<{") == 0;
    if (k_Packed || text[pos] == '{')
    {
        pos += k_Packed ? 2 : 1;
        LlvmTypeLayout out;
        out.m_Kind = LlvmTypeLayout::Kind::Struct;
        uint64_t offset = 0;
        uint64_t maxAlign = 1;
        SkipSpaces(text, pos);
        const std::string_view k_Close = k_Packed ? "}>" : "}";
        if (text.compare(pos, k_Close.size(), k_Close) == 0)
        {
            pos += k_Close.size();
            out.m_Size = 0;
            out.m_Align = 1;
            return out;
        }
        for (;;)
        {
            auto field = ParseLlvmType(text, pos, depth + 1);
            if (!field)
            {
                return std::nullopt;
            }
            const uint64_t k_FieldAlign = k_Packed ? 1 : field->m_Align;
            if (!AlignUpU64(offset, k_FieldAlign, offset))
            {
                return std::nullopt;
            }
            out.m_FieldOffsets.push_back(offset);
            if (!CheckedAddU64(offset, field->m_Size, offset))
            {
                return std::nullopt;
            }
            maxAlign = std::max(maxAlign, k_FieldAlign);
            out.m_Children.push_back(std::move(*field));
            SkipSpaces(text, pos);
            if (text.compare(pos, k_Close.size(), k_Close) == 0)
            {
                pos += k_Close.size();
                break;
            }
            if (pos >= text.size() || text[pos] != ',')
            {
                return std::nullopt;
            }
            ++pos;
        }
        if (!AlignUpU64(offset, maxAlign, out.m_Size))
        {
            return std::nullopt;
        }
        out.m_Align = maxAlign;
        return out;
    }
    const size_t k_Start = pos;
    while (pos < text.size() && IsLlvmIdentChar(text[pos]))
    {
        ++pos;
    }
    const std::string_view k_Name = text.substr(k_Start, pos - k_Start);
    LlvmTypeLayout out;
    out.m_Kind = LlvmTypeLayout::Kind::Scalar;
    if (k_Name == "i1" || k_Name == "i8")
    {
        out.m_Size = 1;
        out.m_Align = 1;
        out.m_IsI8 = (k_Name == "i8");
        return out;
    }
    if (k_Name == "i16" || k_Name == "half" || k_Name == "bfloat")
    {
        out.m_Size = 2;
        out.m_Align = 2;
        return out;
    }
    if (k_Name == "i32" || k_Name == "float")
    {
        out.m_Size = 4;
        out.m_Align = 4;
        return out;
    }
    if (k_Name == "i64" || k_Name == "double")
    {
        out.m_Size = 8;
        out.m_Align = 8;
        return out;
    }
    if (k_Name == "i128")
    {
        out.m_Size = 16;
        out.m_Align = 16;
        return out;
    }
    return std::nullopt;
}

struct ParsedConstGep
{
    size_t m_Start = 0;
    size_t m_End = 0;
    std::string_view m_Global;
    int64_t m_Offset = 0;
    bool m_IsI8SingleIndex = false;
};

auto ParseConstGepAt(std::string_view text, size_t at) -> std::optional<ParsedConstGep>
{
    static constexpr std::string_view k_Head = "getelementptr ";
    if (text.compare(at, k_Head.size(), k_Head) != 0)
    {
        return std::nullopt;
    }
    size_t pos = at + k_Head.size();
    for (;;)
    {
        SkipSpaces(text, pos);
        if (text.compare(pos, 9, "inbounds ") == 0)
        {
            pos += 9;
        }
        else if (text.compare(pos, 4, "nuw ") == 0)
        {
            pos += 4;
        }
        else if (text.compare(pos, 5, "nusw ") == 0)
        {
            pos += 5;
        }
        else
        {
            break;
        }
    }
    if (pos >= text.size() || text[pos] != '(')
    {
        return std::nullopt;
    }
    ++pos;
    const auto k_ElemType = ParseLlvmType(text, pos, 0);
    if (!k_ElemType)
    {
        return std::nullopt;
    }
    SkipSpaces(text, pos);
    if (pos >= text.size() || text[pos] != ',')
    {
        return std::nullopt;
    }
    ++pos;
    SkipSpaces(text, pos);
    if (text.compare(pos, 4, "ptr ") != 0)
    {
        return std::nullopt;
    }
    pos += 4;
    SkipSpaces(text, pos);
    const std::string_view k_Global = ReadLlvmGlobalName(text, pos);
    if (k_Global.empty())
    {
        return std::nullopt;
    }
    pos += k_Global.size();
    std::vector<int64_t> indices;
    for (;;)
    {
        SkipSpaces(text, pos);
        if (pos >= text.size() || text[pos] != ',')
        {
            return std::nullopt;
        }
        ++pos;
        SkipSpaces(text, pos);
        if (pos >= text.size() || text[pos] != 'i')
        {
            return std::nullopt;
        }
        const size_t k_TypeStart = pos;
        ++pos;
        while (pos < text.size() && std::isdigit(static_cast<unsigned char>(text[pos])) != 0)
        {
            ++pos;
        }
        if (pos == k_TypeStart + 1)
        {
            return std::nullopt;
        }
        SkipSpaces(text, pos);
        const size_t k_ValStart = pos;
        if (pos < text.size() && text[pos] == '-')
        {
            ++pos;
        }
        while (pos < text.size() && std::isdigit(static_cast<unsigned char>(text[pos])) != 0)
        {
            ++pos;
        }
        int64_t idx = 0;
        if (pos == k_ValStart || !ParseInt64(text.substr(k_ValStart, pos - k_ValStart), idx))
        {
            return std::nullopt;
        }
        indices.push_back(idx);
        SkipSpaces(text, pos);
        if (pos < text.size() && text[pos] == ')')
        {
            ++pos;
            break;
        }
    }
    if (indices.empty() || k_ElemType->m_Size > static_cast<uint64_t>(std::numeric_limits<int64_t>::max()))
    {
        return std::nullopt;
    }
    int64_t byteOffset = 0;
    if (!CheckedMulI64(indices[0], static_cast<int64_t>(k_ElemType->m_Size), byteOffset))
    {
        return std::nullopt;
    }
    const LlvmTypeLayout* current = &*k_ElemType;
    for (size_t i = 1; i < indices.size(); ++i)
    {
        const int64_t k_Idx = indices[i];
        if (current->m_Kind == LlvmTypeLayout::Kind::Array)
        {
            if (k_Idx < 0 || static_cast<uint64_t>(k_Idx) >= current->m_ArrayCount || current->m_Children.empty())
            {
                return std::nullopt;
            }
            const LlvmTypeLayout* child = &current->m_Children[0];
            if (child->m_Size > static_cast<uint64_t>(std::numeric_limits<int64_t>::max()))
            {
                return std::nullopt;
            }
            int64_t delta = 0;
            if (!CheckedMulI64(k_Idx, static_cast<int64_t>(child->m_Size), delta) ||
                !CheckedAddI64(byteOffset, delta, byteOffset))
            {
                return std::nullopt;
            }
            current = child;
        }
        else if (current->m_Kind == LlvmTypeLayout::Kind::Struct)
        {
            if (k_Idx < 0 || static_cast<size_t>(k_Idx) >= current->m_Children.size())
            {
                return std::nullopt;
            }
            const auto k_FieldIndex = static_cast<size_t>(k_Idx);
            const uint64_t k_FieldOff = current->m_FieldOffsets[k_FieldIndex];
            if (k_FieldOff > static_cast<uint64_t>(std::numeric_limits<int64_t>::max()) ||
                !CheckedAddI64(byteOffset, static_cast<int64_t>(k_FieldOff), byteOffset))
            {
                return std::nullopt;
            }
            current = &current->m_Children[k_FieldIndex];
        }
        else
        {
            return std::nullopt;
        }
    }
    return ParsedConstGep{
        .m_Start = at,
        .m_End = pos,
        .m_Global = k_Global,
        .m_Offset = byteOffset,
        .m_IsI8SingleIndex = k_ElemType->m_IsI8 && indices.size() == 1,
    };
}

// Finds the first `getelementptr` keyword outside quoted strings and comments.
auto FindGepOutsideQuotes(std::string_view text) noexcept -> size_t
{
    static constexpr std::string_view k_Head = "getelementptr ";
    for (size_t pos = 0; pos < text.size();)
    {
        const char k_Ch = text[pos];
        if (k_Ch == '"')
        {
            pos = SkipQuotedString(text, pos);
            continue;
        }
        if (k_Ch == ';')
        {
            return std::string_view::npos;
        }
        if (k_Ch == 'g' && (pos == 0 || !IsLlvmIdentChar(text[pos - 1])) &&
            text.compare(pos, k_Head.size(), k_Head) == 0)
        {
            return pos;
        }
        ++pos;
    }
    return std::string_view::npos;
}

auto KnownSinkDifference(const std::string& mismatch) -> std::string
{
    static constexpr std::string_view k_Split = "' vs llvm '";
    static constexpr std::string_view k_TextTag = ": text '";
    const auto k_At = mismatch.find(k_Split);
    if (k_At == std::string::npos)
    {
        return "";
    }
    std::string_view textBody = std::string_view(mismatch).substr(0, k_At);
    if (const auto k_TagAt = textBody.find(k_TextTag); k_TagAt != std::string_view::npos)
    {
        textBody = textBody.substr(k_TagAt + k_TextTag.size());
    }
    std::string_view llvmBody = std::string_view(mismatch).substr(k_At + k_Split.size());
    if (!llvmBody.empty() && llvmBody.back() == '\'')
    {
        llvmBody.remove_suffix(1);
    }
    const size_t k_TextGepAt = FindGepOutsideQuotes(textBody);
    const size_t k_LlvmGepAt = FindGepOutsideQuotes(llvmBody);
    if (k_TextGepAt == std::string_view::npos || k_LlvmGepAt == std::string_view::npos)
    {
        return "";
    }
    const auto k_TextGep = ParseConstGepAt(textBody, k_TextGepAt);
    const auto k_LlvmGep = ParseConstGepAt(llvmBody, k_LlvmGepAt);
    if (!k_TextGep || !k_LlvmGep || !k_TextGep->m_IsI8SingleIndex)
    {
        return "";
    }
    if (k_TextGep->m_Global != k_LlvmGep->m_Global || k_TextGep->m_Offset != k_LlvmGep->m_Offset)
    {
        return "";
    }
    if (textBody.substr(0, k_TextGep->m_Start) != llvmBody.substr(0, k_LlvmGep->m_Start) ||
        textBody.substr(k_TextGep->m_End) != llvmBody.substr(k_LlvmGep->m_End))
    {
        return "";
    }
    return "W1b (constant GEP on a global)";
}

} // namespace Agni
