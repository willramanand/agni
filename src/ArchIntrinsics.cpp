#include "ArchIntrinsics.hpp"

#include <cstddef>
#include <span>
#include <string>
#include <unordered_map>

namespace Agni
{
namespace
{

// A literal's view with its length taken from the array type: no char_traits::length loop in
// constant evaluation (libstdc++ walks it per char, and ~6k rows x 9 fields hit clang's constexpr
// step limit; MSVC's STL uses a builtin). Arrays only: a non-literal argument fails to build.
template <std::size_t N>
consteval auto lit(const char (&text)[N]) -> std::string_view
{
    return {text, N - 1};
}

// clang-format off
#define CRUX_ARCH_ROW_OF(arch, name, features, result, params, ir_result, ir_params, body, imm,  \
                         lo, values)                                                             \
    {lit(arch), lit(name), lit(features), lit(result), lit(params), lit(ir_result),              \
     lit(ir_params), lit(body), imm, lo, lit(values)},
// clang-format on
#define CRUX_ARCH_ROW(name, features, result, params, ir_result, ir_params, body)                                      \
    CRUX_ARCH_ROW_OF("x86_64", name, features, result, params, ir_result, ir_params, body, -1, 0, "")
#define CRUX_ARCH_IMM_ROW(name, features, result, params, ir_result, ir_params, body, imm, lo, values)                 \
    CRUX_ARCH_ROW_OF("x86_64", name, features, result, params, ir_result, ir_params, body, imm, lo, values)
constexpr ArchIntrinsic k_X8664Rows[] = {
#include "target/arch_intrinsics.inc"
};
#undef CRUX_ARCH_ROW
#undef CRUX_ARCH_IMM_ROW
// H7.5 slice 3 (D-C394): `std::arch::aarch64` NEON rows, vectors as plain Simd spellings.
#define CRUX_ARCH_ROW(name, features, result, params, ir_result, ir_params, body)                                      \
    CRUX_ARCH_ROW_OF("aarch64", name, features, result, params, ir_result, ir_params, body, -1, 0, "")
#define CRUX_ARCH_IMM_ROW(name, features, result, params, ir_result, ir_params, body, imm, lo, values)                 \
    CRUX_ARCH_ROW_OF("aarch64", name, features, result, params, ir_result, ir_params, body, imm, lo, values)
constexpr ArchIntrinsic k_Aarch64Rows[] = {
#include "target/arch_intrinsics_aarch64.inc"
};
#undef CRUX_ARCH_ROW
#undef CRUX_ARCH_IMM_ROW
#undef CRUX_ARCH_ROW_OF

struct Table
{
    std::unordered_map<std::string_view, const ArchIntrinsic*> m_ByName;
    std::vector<const ArchIntrinsic*> m_Rows;

    // Filled in place: no (potentially throwing) move of the hash map out of a builder.
    explicit Table(std::span<const ArchIntrinsic> source)
    {
        m_Rows.reserve(source.size());
        for (const auto& row : source)
        {
            m_ByName.emplace(row.m_Name, &row);
            m_Rows.push_back(&row);
        }
    }
};

// Built on first use only: a program that names no vendor intrinsic never hashes a table.
auto TableOf(std::string_view arch) -> const Table*
{
    if (arch == "x86_64")
    {
        static const Table k_Table(k_X8664Rows);
        return &k_Table;
    }
    if (arch == "aarch64")
    {
        static const Table k_Table(k_Aarch64Rows);
        return &k_Table;
    }
    return nullptr;
}

} // namespace

auto FindArchIntrinsic(std::string_view arch, std::string_view name) -> const ArchIntrinsic*
{
    const auto* table = TableOf(arch);
    if (!table)
    {
        return nullptr;
    }
    const auto k_Found = table->m_ByName.find(name);
    return k_Found == table->m_ByName.end() ? nullptr : k_Found->second;
}

auto ArchIntrinsics(std::string_view arch) -> const std::vector<const ArchIntrinsic*>&
{
    static const std::vector<const ArchIntrinsic*> k_None;
    const auto* table = TableOf(arch);
    return table ? table->m_Rows : k_None;
}

namespace
{

// Entry `index` of the `;`-joined values list (nullopt past its end).
auto ValueEntry(std::string_view values, long long index) -> std::optional<std::string_view>
{
    for (long long i = 0;; ++i)
    {
        const auto k_Semi = values.find(';');
        if (i == index)
        {
            return values.substr(0, k_Semi);
        }
        if (k_Semi == std::string_view::npos)
        {
            return std::nullopt;
        }
        values.remove_prefix(k_Semi + 1);
    }
}

// Template `pick` of a blank-line-separated body (nullopt past the last one).
auto TemplateAt(std::string_view body, size_t pick) -> std::optional<std::string_view>
{
    for (size_t i = 0; i < pick; ++i)
    {
        const auto k_Gap = body.find("\n\n");
        if (k_Gap == std::string_view::npos)
        {
            return std::nullopt;
        }
        body.remove_prefix(k_Gap + 2);
    }
    return body.substr(0, body.find("\n\n"));
}

} // namespace

auto ArchImmediateBody(const ArchIntrinsic& row, long long value) -> std::optional<std::string>
{
    if (row.m_Imm < 0)
    {
        return std::string(row.m_Body);
    }
    if (value < row.m_ImmLo)
    {
        return std::nullopt;
    }
    const auto k_Entry = ValueEntry(row.m_Values, value - row.m_ImmLo);
    if (!k_Entry || k_Entry->empty())
    {
        return std::nullopt;
    }
    const auto k_Colon = k_Entry->find(':');
    size_t pick = 0;
    for (const char k_C : k_Entry->substr(0, k_Colon))
    {
        pick = pick * 10 + static_cast<size_t>(k_C - '0');
    }
    std::vector<std::string_view> holes;
    if (k_Colon != std::string_view::npos)
    {
        auto rest = k_Entry->substr(k_Colon + 1);
        for (auto comma = rest.find(',');; comma = rest.find(','))
        {
            holes.push_back(rest.substr(0, comma));
            if (comma == std::string_view::npos)
            {
                break;
            }
            rest.remove_prefix(comma + 1);
        }
    }
    // A malformed row (pick past the last template, hole index past the entry's holes, `$`
    // without `v` / digits) is caught over the whole table by arch_row_problem (ctest
    // arch-table); here it only refuses, never throws or slices another template.
    const auto k_Templ = TemplateAt(row.m_Body, pick);
    if (!k_Templ)
    {
        return std::nullopt;
    }
    std::string body;
    body.reserve(k_Templ->size() + 16);
    for (size_t i = 0; i < k_Templ->size(); ++i)
    {
        const char k_C = (*k_Templ)[i];
        if (k_C != '$')
        {
            body += k_C;
        }
        else if (i + 1 < k_Templ->size() && (*k_Templ)[i + 1] == 'v')
        {
            body += std::to_string(value);
            ++i;
        }
        else
        {
            size_t k = 0;
            const size_t k_Start = i;
            while (i + 1 < k_Templ->size() && (*k_Templ)[i + 1] >= '0' && (*k_Templ)[i + 1] <= '9')
            {
                k = k * 10 + static_cast<size_t>((*k_Templ)[++i] - '0');
            }
            if (i == k_Start || k >= holes.size())
            {
                return std::nullopt;
            }
            body += holes[k];
        }
    }
    return body;
}

auto ArchRowProblem(const ArchIntrinsic& row) -> std::string
{
    if (row.m_Imm < 0)
    {
        return row.m_Values.empty() ? std::string() : std::string(row.m_Name) + ": values without imm";
    }
    if (row.m_Values.empty())
    {
        return std::string(row.m_Name) + ": immediate row without values";
    }
    long long value = row.m_ImmLo;
    bool any = false;
    for (auto values = row.m_Values;; ++value)
    {
        const auto k_Semi = values.find(';');
        const auto k_Entry = values.substr(0, k_Semi);
        if (!k_Entry.empty())
        {
            any = true;
            const auto k_Digits = k_Entry.substr(0, k_Entry.find(':'));
            if (k_Digits.empty() || k_Digits.find_first_not_of("0123456789") != std::string_view::npos)
            {
                return std::string(row.m_Name) + ": value " + std::to_string(value) + ": template index `" +
                       std::string(k_Digits) + "`";
            }
            if (!ArchImmediateBody(row, value))
            {
                return std::string(row.m_Name) + ": value " + std::to_string(value) + ": template or hole out of range";
            }
        }
        if (k_Semi == std::string_view::npos)
        {
            break;
        }
        values.remove_prefix(k_Semi + 1);
    }
    return any ? std::string() : std::string(row.m_Name) + ": no accepted value";
}

auto ArchImmediateValues(const ArchIntrinsic& row) -> std::string
{
    std::string text;
    auto values = row.m_Values;
    long long value = row.m_ImmLo;
    long long start = 0;
    bool open = false;
    const auto k_Close = [&](long long last)
    {
        if (!text.empty())
        {
            text += ", ";
        }
        text += std::to_string(start);
        if (last != start)
        {
            text += ".." + std::to_string(last);
        }
    };
    for (;; ++value)
    {
        const auto k_Semi = values.find(';');
        const bool k_Ok = !values.substr(0, k_Semi).empty();
        if (k_Ok && !open)
        {
            start = value;
            open = true;
        }
        else if (!k_Ok && open)
        {
            k_Close(value - 1);
            open = false;
        }
        if (k_Semi == std::string_view::npos)
        {
            break;
        }
        values.remove_prefix(k_Semi + 1);
    }
    if (open)
    {
        k_Close(value);
    }
    return text;
}

auto SplitArchList(std::string_view list) -> std::vector<std::string_view>
{
    std::vector<std::string_view> parts;
    int depth = 0;
    size_t start = 0;
    for (size_t i = 0; i < list.size(); ++i)
    {
        const char k_C = list[i];
        if (k_C == '<' || k_C == '(')
        {
            ++depth;
        }
        else if (k_C == '>' || k_C == ')')
        {
            --depth;
        }
        else if (k_C == ',' && depth == 0)
        {
            parts.push_back(list.substr(start, i - start));
            start = i + 1;
        }
    }
    if (start < list.size())
    {
        parts.push_back(list.substr(start));
    }
    for (auto& part : parts)
    {
        while (!part.empty() && part.front() == ' ')
        {
            part.remove_prefix(1);
        }
        while (!part.empty() && part.back() == ' ')
        {
            part.remove_suffix(1);
        }
    }
    return parts;
}

} // namespace Agni
