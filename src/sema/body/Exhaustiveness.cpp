#include "sema/body/Exhaustiveness.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/WideConstant.hpp"
#include "model/WideDecimal.hpp"
#include "sema/types/Facts.hpp"

namespace Agni
{

namespace Exhaustive
{
auto Space::Lower(const MatchPattern& pat, const Type& type) const -> Pat
{
    Pat out;
    switch (pat.m_Kind)
    {
    case MatchPattern::Kind::Wildcard:
    case MatchPattern::Kind::Binding:
        return out;
    case MatchPattern::Kind::Bool:
        out.m_Kind = Pat::Kind::Ctor;
        out.m_Ctor = pat.m_BoolVal ? 1 : 0;
        return out;
    case MatchPattern::Kind::Value:
        out.m_Kind = Pat::Kind::Range;
        for (const auto& value : pat.m_Values)
        {
            out.m_Ranges.emplace_back(Wide(*value.m_Low->m_Constant), value.Last());
        }
        return out;
    case MatchPattern::Kind::Tuple:
    case MatchPattern::Kind::Struct:
    {
        const Structure* product = LookupStructure(type);
        if (!product)
        {
            return out;
        }
        out.m_Kind = Pat::Kind::Ctor;
        out.m_Subs.resize(product->m_Fields.size());
        for (const auto& entry : pat.m_Entries)
        {
            size_t index = 0;
            if (pat.m_Kind == MatchPattern::Kind::Tuple)
            {
                index = std::stoul(entry.m_Key);
            }
            else
            {
                index = static_cast<size_t>(std::ranges::find_if(product->m_Fields,
                                                                 [&](const Field& f)
                                                                 {
                                                                     return f.m_Name == entry.m_Key;
                                                                 }) -
                                            product->m_Fields.begin());
            }
            if (index < out.m_Subs.size())
            {
                out.m_Subs[index] = Lower(*entry.m_Sub, product->m_Fields[index].m_Type);
            }
        }
        return out;
    }
    case MatchPattern::Kind::Variant:
    {
        if (!pat.m_Values.empty())
        { // a c enum constant: its raw value (an opaque
          // column)
            out.m_Kind = Pat::Kind::Range;
            const Wide k_Value = Wide(*pat.m_Values.front().m_Low->m_Constant);
            out.m_Ranges.emplace_back(k_Value, k_Value);
            return out;
        }
        const Enumeration* sum = LookupEnumeration(type);
        if (!sum)
        {
            return out;
        }
        const std::string_view k_Name = std::string_view(pat.m_Name).substr(pat.m_Name.starts_with('.') ? 1 : 0);
        const auto k_Variant = std::ranges::find_if(sum->m_Variants,
                                                    [&](const Variant& v)
                                                    {
                                                        return v.m_Name == k_Name;
                                                    });
        if (k_Variant == sum->m_Variants.end())
        {
            return out;
        }
        out.m_Kind = Pat::Kind::Ctor;
        out.m_Ctor = static_cast<size_t>(k_Variant - sum->m_Variants.begin());
        out.m_Subs.resize(k_Variant->m_Fields.size());
        for (const auto& entry : pat.m_Entries)
        {
            const auto k_Field = std::ranges::find_if(k_Variant->m_Fields,
                                                      [&](const Field& f)
                                                      {
                                                          return f.m_Name == entry.m_Key;
                                                      });
            if (k_Field != k_Variant->m_Fields.end())
            {
                out.m_Subs[static_cast<size_t>(k_Field - k_Variant->m_Fields.begin())] =
                    Lower(*entry.m_Sub, k_Field->m_Type);
            }
        }
        return out;
    }
    }
    return out;
}
// A witness value no row matches (one rendered pattern per column), or nullopt
// when the rows cover every value of `columns`.
auto Space::Missing(const std::vector<Row>& rows, std::span<const Type> columns) const
    -> std::optional<std::vector<std::string>>
{
    if (columns.empty())
    {
        return rows.empty() ? std::optional<std::vector<std::string>>(std::in_place) : std::nullopt;
    }
    const Type& head = columns.front();
    const auto k_Rest = columns.subspan(1);
    std::vector<Ctor> present;
    std::vector<Ctor> absent;
    const bool k_Named = Constructors(head, rows, present, absent);
    if (!absent.empty())
    {
        std::vector<Row> defaults;
        for (const auto& row : rows)
        {
            if (row.front().m_Kind == Pat::Kind::Wild)
            {
                defaults.emplace_back(row.begin() + 1, row.end());
            }
        }
        auto witness = Missing(defaults, k_Rest);
        if (witness)
        {
            const auto k_Arity = Fields(head, absent.front()).size();
            witness->insert(witness->begin(),
                            k_Named ? Render(head, absent.front(), std::vector<std::string>(k_Arity, "_")) : "_");
        }
        return witness;
    }
    for (const auto& ctor : present)
    {
        const auto k_SubTypes = Fields(head, ctor);
        std::vector<Row> specialized;
        for (const auto& row : rows)
        {
            const Pat& first = row.front();
            Row next;
            if (first.m_Kind == Pat::Kind::Wild)
            {
                next.resize(k_SubTypes.size());
            }
            else if (!Covers(first, ctor))
            {
                continue;
            }
            else
            {
                next = first.m_Subs;
            }
            next.insert(next.end(), row.begin() + 1, row.end());
            specialized.push_back(std::move(next));
        }
        std::vector<Type> nextColumns = k_SubTypes;
        nextColumns.insert(nextColumns.end(), k_Rest.begin(), k_Rest.end());
        auto witness = Missing(specialized, nextColumns);
        if (witness)
        {
            const std::vector<std::string> k_Parts(witness->begin(),
                                                   witness->begin() + static_cast<ptrdiff_t>(k_SubTypes.size()));
            witness->erase(witness->begin(), witness->begin() + static_cast<ptrdiff_t>(k_SubTypes.size()));
            witness->insert(witness->begin(), Render(head, ctor, k_Parts));
            return witness;
        }
    }
    return std::nullopt;
}

auto Space::LookupStructure(const Type& type) const -> const Structure*
{
    if (const Structure* tuple = TupleStructure(m_Program, type))
    {
        return tuple;
    }
    if (type.m_Form != Type::Form::Named || !type.m_Traits || type.m_Traits->m_Enumeration || !m_Program.m_Structures)
    {
        return nullptr;
    }
    const auto k_Found = m_Program.m_Structures->find(type.m_Name.Str());
    return k_Found != m_Program.m_Structures->end() ? k_Found->second : nullptr;
}
auto Space::LookupEnumeration(const Type& type) const -> const Enumeration*
{
    if (!type.m_Traits || !type.m_Traits->m_Enumeration || !m_Program.m_Enumerations)
    {
        return nullptr;
    }
    const auto k_Found = m_Program.m_Enumerations->find(type.m_Name.Str());
    return k_Found != m_Program.m_Enumerations->end() ? k_Found->second : nullptr;
}
auto Space::Covers(const Pat& pat, const Ctor& ctor) -> bool
{
    if (pat.m_Kind == Pat::Kind::Range)
    {
        return std::ranges::any_of(pat.m_Ranges,
                                   [&](const auto& r)
                                   {
                                       return r.first <= ctor.m_Value && ctor.m_Value <= r.second;
                                   });
    }
    return pat.m_Ctor == ctor.m_Index;
}
// The constructors of `type`, split by whether a row's first pattern names
// them. With only
// `_` heads nothing is enumerated: one absent placeholder sends the caller to
// the defaults (and the result is false: the witness there is `_`).
auto Space::Constructors(const Type& type, const std::vector<Row>& rows, std::vector<Ctor>& present,
                         std::vector<Ctor>& absent) const -> bool
{
    std::vector<Ctor> all;
    std::vector<const Pat*> heads;
    for (const auto& row : rows)
    {
        if (row.front().m_Kind != Pat::Kind::Wild)
        {
            heads.push_back(&row.front());
        }
    }
    if (heads.empty())
    {
        absent.push_back({});
        return false;
    }
    if (type == Type{"bool"})
    {
        all = {{0, 0}, {1, 0}};
    }
    else if (type.Integer() || type.Character())
    {
        const bool k_Character = type.Character();
        const Wide k_Low = k_Character ? Wide{0} : Minimum(type);
        const Wide k_High = k_Character ? Wide{0x10FFFF} : Maximum(type);
        std::vector<Wide> cuts{k_Low};
        if (k_Character)
        {
            cuts.insert(cuts.end(), {Wide{0xD800}, Wide{0xE000}});
        }
        for (const Pat* pat : heads)
        {
            for (const auto& [k_First, k_Last] : pat->m_Ranges)
            {
                cuts.push_back(k_First);
                cuts.push_back(k_Last + 1);
            }
        }
        std::ranges::sort(cuts);
        cuts.erase(std::unique(cuts.begin(), cuts.end()), cuts.end());
        for (const Wide k_Cut : cuts)
        {
            const bool k_Hole = k_Character && k_Cut >= 0xD800 && k_Cut <= 0xDFFF;
            if (k_Cut >= k_Low && k_Cut <= k_High && !k_Hole)
            {
                all.push_back({0, k_Cut});
            }
        }
    }
    else if (LookupStructure(type))
    {
        all = {{0, 0}};
    }
    else if (const Enumeration* sum = LookupEnumeration(type))
    {
        for (size_t v = 0; v < sum->m_Variants.size(); ++v)
        {
            if (!sum->m_Variants[v].m_Inactive)
            {
                all.push_back({v, 0});
            }
        }
    }
    if (all.empty())
    { // opaque type: only `_` rows count (conservative)
        absent.push_back({});
        return false;
    }
    for (const auto& ctor : all)
    {
        const bool k_Named = std::ranges::any_of(heads,
                                                 [&](const Pat* pat)
                                                 {
                                                     return Covers(*pat, ctor);
                                                 });
        (k_Named ? present : absent).push_back(ctor);
    }
    return true;
}
auto Space::Fields(const Type& type, const Ctor& ctor) const -> std::vector<Type>
{
    std::vector<Type> out;
    const std::vector<Field>* list = nullptr;
    if (const Structure* product = LookupStructure(type))
    {
        list = &product->m_Fields;
    }
    else if (const Enumeration* sum = LookupEnumeration(type); sum && ctor.m_Index < sum->m_Variants.size())
    {
        list = &sum->m_Variants[ctor.m_Index].m_Fields;
    }
    if (list)
    {
        for (const auto& field : *list)
        {
            out.push_back(field.m_Type);
        }
    }
    return out;
}
auto Space::CharacterText(Wide value) -> std::string
{
    if (value >= 0x20 && value < 0x7F && value != '\'' && value != '\\')
    {
        return std::string{'\'', static_cast<char>(value), '\''};
    }
    static constexpr char k_Digits[] = "0123456789abcdef";
    std::string hex;
    for (auto v = static_cast<uint32_t>(value); hex.empty() || v != 0; v >>= 4U)
    {
        hex.insert(hex.begin(), k_Digits[v & 0xFU]);
    }
    return "'\\u{" + hex + "}'";
}
// `{ a: x, b: y }` naming only the non-`_` fields (`{ .. }` when none).
auto Space::FieldList(const std::vector<Field>& list, const std::vector<std::string>& parts, bool rest) -> std::string
{
    std::string text;
    bool omitted = false;
    for (size_t i = 0; i < parts.size() && i < list.size(); ++i)
    {
        if (parts[i] == "_")
        {
            omitted = true;
            continue;
        }
        text += (text.empty() ? "" : ", ") + list[i].m_Name + ": " + parts[i];
    }
    if (omitted && rest)
    {
        text += text.empty() ? ".." : ", ..";
    }
    return "{ " + text + " }";
}
auto Space::Render(const Type& type, const Ctor& ctor, const std::vector<std::string>& parts) const -> std::string
{
    if (type == Type{"bool"})
    {
        return ctor.m_Index ? "true" : "false";
    }
    if (type.Character())
    {
        return CharacterText(ctor.m_Value);
    }
    if (type.Integer())
    {
        return WideDecimal(ctor.m_Value);
    }
    if (const Structure* product = LookupStructure(type))
    {
        if (product->m_Tuple)
        {
            std::string text = "(";
            for (size_t i = 0; i < parts.size(); ++i)
            {
                text += (i ? ", " : "") + parts[i];
            }
            return text + ")";
        }
        return product->m_Name + ' ' + FieldList(product->m_Fields, parts, true);
    }
    if (const Enumeration* sum = LookupEnumeration(type); sum && ctor.m_Index < sum->m_Variants.size())
    {
        const Variant& variant = sum->m_Variants[ctor.m_Index];
        if (type.m_Form == Type::Form::Result)
        {
            return variant.m_Name + '(' + (parts.empty() ? "" : parts.front()) + ')';
        }
        if (std::ranges::all_of(parts,
                                [](const std::string& p)
                                {
                                    return p == "_";
                                }))
        {
            return '.' + variant.m_Name;
        }
        return '.' + variant.m_Name + ' ' + FieldList(variant.m_Fields, parts, false);
    }
    return "_";
}

} // namespace Exhaustive

} // namespace Agni
