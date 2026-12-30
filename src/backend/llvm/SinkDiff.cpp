#include "backend/llvm/SinkDiff.hpp"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <map>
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
// `line` with every `#N` or `!N` outside a quoted string replaced by its body.
auto InlineGroups(const std::string& line, const std::map<std::string, std::string>& groups) -> std::string
{
    std::string out;
    bool quoted = false;
    for (size_t i = 0; i < line.size(); ++i)
    {
        const char k_C = line[i];
        if (k_C == '"')
        {
            quoted = !quoted;
        }
        if (!quoted && (k_C == '#' || k_C == '!') && i + 1 < line.size() &&
            std::isdigit(static_cast<unsigned char>(line[i + 1])))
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
    static const std::string k_Head = "getelementptr ";
    static const std::string k_Inbounds = "inbounds ";
    static const std::string k_Base = ", ptr null, i64 ";
    for (auto at = line.find(k_Head); at != std::string::npos; at = line.find(k_Head, at))
    {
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
        for (auto& entityLine : entity)
        {
            const auto k_Preds = entityLine.find("; preds = ");
            if (!entityLine.empty() && entityLine[0] != ' ' && k_Preds != std::string::npos)
            {
                entityLine.erase(entityLine.find_last_not_of(' ', k_Preds - 1) + 1);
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

auto KnownSinkDifference(const std::string& mismatch) -> std::string
{
    const std::string k_Split = "' vs llvm '";
    const std::string k_Folded = "(i8, ptr @";
    const auto k_At = mismatch.find(k_Split);
    if (k_At == std::string::npos)
    {
        return "";
    }
    const auto k_Text = mismatch.substr(0, k_At);
    const auto k_Llvm = mismatch.substr(k_At + k_Split.size());
    const auto k_Base = k_Text.find(k_Folded);
    if (k_Text.find("getelementptr") == std::string::npos || k_Base == std::string::npos ||
        k_Llvm.find("getelementptr") == std::string::npos)
    {
        return "";
    }
    const auto k_NameStart = k_Base + k_Folded.size() - 1;
    const auto k_NameEnd = k_Text.find(',', k_NameStart);
    if (k_NameEnd == std::string::npos)
    {
        return "";
    }
    // The same global on the built side, as a whole name (`@g` is not `@g2`).
    const auto k_Global = k_Text.substr(k_NameStart, k_NameEnd - k_NameStart);
    for (auto use = k_Llvm.find(k_Global); use != std::string::npos; use = k_Llvm.find(k_Global, use + 1))
    {
        const auto k_After = use + k_Global.size();
        if (k_After == k_Llvm.size() || (std::isalnum(static_cast<unsigned char>(k_Llvm[k_After])) == 0 &&
                                         k_Llvm[k_After] != '_' && k_Llvm[k_After] != '.' && k_Llvm[k_After] != '$'))
        {
            return "W1b (constant GEP on a global)";
        }
    }
    return "";
}

} // namespace Agni
