#include "driver/LayoutReport.hpp"

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "Target.hpp"
#include "ir/DataLayout.hpp"
#include "ir/RecordLayout.hpp"
#include "ir/TypeStorage.hpp"
#include "model/Declarations.hpp"
#include "model/Display.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/StorageLayout.hpp"
#include "model/Type.hpp"
#include "model/TypeName.hpp"
#include "model/Unit.hpp"
#include "model/WideDecimal.hpp"
#include "support/json_escape/JsonEscape.hpp"

namespace Agni
{

namespace
{

auto IsStdModuleName(std::string_view name) -> bool
{
    return name == "std" || name.starts_with("std::") || name.starts_with("std.");
}

auto NormalizeTypeNameForMatch(std::string_view raw) -> std::string
{
    std::string out;
    out.reserve(raw.size());
    for (size_t i = 0; i < raw.size(); ++i)
    {
        const char k_C = raw[i];
        if (std::isspace(static_cast<unsigned char>(k_C)) != 0)
        {
            continue;
        }
        if (k_C == ':' && i + 1 < raw.size() && raw[i + 1] == ':')
        {
            out.push_back('.');
            ++i;
            continue;
        }
        out.push_back(k_C);
    }
    return out;
}

auto StripModulePrefix(std::string_view normalized) -> std::string_view
{
    const size_t k_Angle = normalized.find('<');
    const std::string_view k_Head = k_Angle == std::string_view::npos ? normalized : normalized.substr(0, k_Angle);
    const size_t k_Dot = k_Head.rfind('.');
    if (k_Dot == std::string_view::npos)
    {
        return normalized;
    }
    return normalized.substr(k_Dot + 1);
}

auto MatchesFilter(std::string_view canonicalKey, std::string_view bareName, std::string_view filter) -> bool
{
    if (filter.empty())
    {
        return true;
    }
    const std::string k_NormFilter = NormalizeTypeNameForMatch(filter);
    const std::string k_NormKey = NormalizeTypeNameForMatch(canonicalKey);
    if (k_NormKey == k_NormFilter)
    {
        return true;
    }
    if (NormalizeTypeNameForMatch(bareName) == k_NormFilter)
    {
        return true;
    }
    if (StripModulePrefix(k_NormKey) == k_NormFilter)
    {
        return true;
    }
    if (k_NormKey.size() > k_NormFilter.size() && k_NormKey.ends_with(k_NormFilter) &&
        k_NormKey[k_NormKey.size() - k_NormFilter.size() - 1] == '.')
    {
        return true;
    }
    return false;
}

struct FieldEntry
{
    std::string m_Name;
    std::string m_Type;
    uint64_t m_Offset = 0;
    uint64_t m_Size = 0;
    uint64_t m_Align = 1;
    uint64_t m_PaddingBefore = 0;
    uint64_t m_BitOffset = 0;
    uint64_t m_BitWidth = 0;
};

struct DiscriminantEntry
{
    bool m_Present = false;
    uint64_t m_Size = 0;
    uint64_t m_Offset = 0;
    bool m_NicheOptimized = false;
    std::string m_NicheField;
    std::string m_TagType;
};

struct VariantEntry
{
    std::string m_Name;
    std::string m_Discriminant;
    uint64_t m_PayloadOffset = 0;
    uint64_t m_PayloadSize = 0;
    uint64_t m_PayloadAlign = 1;
    std::vector<FieldEntry> m_Fields;
};

struct TypeEntry
{
    std::string m_Name;
    std::string m_Kind; // "struct" | "c struct" | "c union" | "distinct" | "enum" | "optional" | "result" | "array" |
                        // "tuple" | "primitive"
    uint64_t m_Size = 0;
    uint64_t m_Align = 1;
    uint64_t m_TailPadding = 0;
    uint64_t m_CacheLineBytes = 64;
    uint64_t m_CacheLineCrossings = 0;
    std::vector<std::string> m_CrossingFields;
    DiscriminantEntry m_Discriminant;
    std::vector<FieldEntry> m_Fields;
    std::vector<VariantEntry> m_Variants;
};

void ComputeCacheLineCrossings(TypeEntry& entry, uint64_t cacheLineBytes)
{
    entry.m_CacheLineBytes = cacheLineBytes == 0 ? 64 : cacheLineBytes;
    entry.m_CacheLineCrossings = 0;
    entry.m_CrossingFields.clear();
    const uint64_t k_CL = entry.m_CacheLineBytes;
    for (const auto& f : entry.m_Fields)
    {
        if (f.m_Size == 0)
        {
            continue;
        }
        const uint64_t k_StartLine = f.m_Offset / k_CL;
        const uint64_t k_EndLine = (f.m_Offset + f.m_Size - 1) / k_CL;
        if (k_EndLine > k_StartLine)
        {
            entry.m_CacheLineCrossings += (k_EndLine - k_StartLine);
            entry.m_CrossingFields.push_back(f.m_Name);
        }
    }
}

auto CanQueryExactType(const Program& program, const Type& type, std::set<std::string>& seen) -> bool
{
    if (!program.m_NominalLayouts)
    {
        return false;
    }
    if (type.m_Form == Type::Form::Result)
    {
        return type.m_Element && type.m_Error && CanQueryExactType(program, *type.m_Element, seen) &&
               CanQueryExactType(program, *type.m_Error, seen);
    }
    if (type.Slice() || type.InterfaceReference() || IsOwnedInterfaceType(type) || type.Reference() ||
        type.m_Form == Type::Form::Owner || type.Pointer() || type.FnPointer() || type.NullNiche() || type.Simd())
    {
        return true;
    }
    if (type.m_Form == Type::Form::Array)
    {
        if (type.m_Length == Type::k_Unsized)
        {
            return true;
        }
        return type.m_Element && CanQueryExactType(program, *type.m_Element, seen);
    }
    if (type.m_Form == Type::Form::Optional)
    {
        return type.m_Element && CanQueryExactType(program, *type.m_Element, seen);
    }
    if (type.m_Name == "void" || type.m_Name.Empty() || type.m_Form == Type::Form::Parameter ||
        type.m_Form == Type::Form::Interface || type.Bits() != 0)
    {
        return true;
    }
    const std::string k_Name = type.m_Name.Str();
    if (!program.m_NominalLayouts->contains(k_Name))
    {
        return false;
    }
    if (!seen.insert(k_Name).second)
    {
        return true;
    }
    return true;
}

auto CanUseExactRecordLayout(const Program& program, const Structure& structure) -> bool
{
    if (!program.m_NominalLayouts || !program.m_Target)
    {
        return false;
    }
    const std::string k_Key = structure.m_Type.m_Name.Str();
    if (!program.m_NominalLayouts->contains(k_Key))
    {
        return false;
    }
    std::set<std::string> seen;
    seen.insert(k_Key);
    for (const auto& field : structure.m_Fields)
    {
        if (!CanQueryExactType(program, field.m_Type, seen))
        {
            return false;
        }
    }
    return true;
}

auto SafeStorageLayout(const Program& program, const Type& type, std::set<std::string>& open) -> StorageLayout
{
    return Layout::LayoutStep(
        type,
        [&](const Type& child)
        {
            return SafeStorageLayout(program, child, open);
        },
        [&](const Type& named) -> StorageLayout
        {
            const std::string k_Key = named.m_Name.Str();
            if (program.m_NominalLayouts)
            {
                if (const auto k_It = program.m_NominalLayouts->find(k_Key); k_It != program.m_NominalLayouts->end())
                {
                    return k_It->second;
                }
            }
            if (!open.insert(k_Key).second)
            {
                return {};
            }
            StorageLayout computed{};
            if (program.m_Enumerations)
            {
                if (const auto k_EnIt = program.m_Enumerations->find(k_Key); k_EnIt != program.m_Enumerations->end())
                {
                    const auto& en = *k_EnIt->second;
                    if (en.m_ReprType.HasValue())
                    {
                        computed = SafeStorageLayout(program, *en.m_ReprType, open);
                    }
                    else
                    {
                        std::vector<StorageLayout> variantLayouts;
                        variantLayouts.reserve(en.m_Variants.size());
                        for (const auto& variant : en.m_Variants)
                        {
                            StorageLayout vl;
                            for (const auto& vf : variant.m_Fields)
                            {
                                const StorageLayout k_Own =
                                    Layout::FieldAligned(SafeStorageLayout(program, vf.m_Type, open),
                                                         Layout::RecordAlignment(vf.m_Annotations));
                                Layout::AppendField(vl, k_Own);
                            }
                            variantLayouts.push_back(Layout::FinishRecord(vl));
                        }
                        const StorageLayout k_Payload = Layout::UnionOf(variantLayouts);
                        computed = {4, 4};
                        if (k_Payload.m_Size > 0 || k_Payload.m_Align > 1)
                        {
                            Layout::AppendField(computed, k_Payload);
                        }
                        computed = Layout::FinishRecord(computed);
                    }
                    open.erase(k_Key);
                    return computed;
                }
            }
            if (program.m_Structures && program.m_Target)
            {
                if (const auto k_StIt = program.m_Structures->find(k_Key); k_StIt != program.m_Structures->end())
                {
                    const auto& st = *k_StIt->second;
                    StorageLayout natural;
                    if (st.m_CUnion)
                    {
                        std::vector<StorageLayout> members;
                        members.reserve(st.m_Fields.size());
                        for (const auto& f : st.m_Fields)
                        {
                            members.push_back(Layout::FieldAligned(SafeStorageLayout(program, f.m_Type, open),
                                                                   Layout::RecordAlignment(f.m_Annotations)));
                        }
                        natural = Layout::UnionOf(members);
                    }
                    else
                    {
                        std::vector<StorageLayout> owns;
                        owns.reserve(st.m_Fields.size());
                        for (const auto& f : st.m_Fields)
                        {
                            owns.push_back(Layout::FieldLayout(SafeStorageLayout(program, f.m_Type, open), st, f,
                                                               *program.m_Target));
                            Layout::AppendField(natural, owns.back());
                        }
                        if (Layout::HasBitfields(st))
                        {
                            natural = Layout::CStructPlaces(st, owns, *program.m_Target).m_Whole;
                        }
                        else
                        {
                            natural = Layout::FinishRecord(natural);
                        }
                    }
                    computed = Layout::Aligned(natural, Layout::RecordAlignment(st.m_Annotations));
                }
            }
            open.erase(k_Key);
            return computed;
        });
}

auto BuildStructureEntry(const Program& program, const Structure& structure, uint64_t cacheLineBytes) -> TypeEntry
{
    TypeEntry entry;
    entry.m_Name = structure.m_Type.m_Name.Str();
    entry.m_Kind = structure.m_CUnion     ? "c union"
                   : structure.m_CLayout  ? "c struct"
                   : structure.m_Distinct ? "distinct"
                                          : "struct";

    const auto k_Laid = RecordLayout(program, structure);
    entry.m_Size = k_Laid.m_Whole.m_Size;
    entry.m_Align = k_Laid.m_Whole.m_Align;

    uint64_t prevEnd = 0;
    uint64_t maxEnd = 0;
    entry.m_Fields.reserve(structure.m_Fields.size());
    for (size_t i = 0; i < structure.m_Fields.size(); ++i)
    {
        const auto& field = structure.m_Fields[i];
        const auto& place = k_Laid.m_Fields[i];
        FieldEntry fe;
        fe.m_Name = field.m_Name;
        fe.m_Type = DisplayType(field.m_Type);
        fe.m_Offset = place.m_Offset;
        fe.m_Size = place.m_Storage.m_Size;
        fe.m_Align = place.m_Storage.m_Align;
        fe.m_BitOffset = place.m_BitOffset;
        fe.m_BitWidth = place.m_BitWidth;
        if (!structure.m_CUnion && fe.m_Offset >= prevEnd)
        {
            fe.m_PaddingBefore = fe.m_Offset - prevEnd;
        }
        else
        {
            fe.m_PaddingBefore = 0;
        }
        const uint64_t k_End = fe.m_Offset + fe.m_Size;
        if (k_End > maxEnd)
        {
            maxEnd = k_End;
        }
        if (!structure.m_CUnion && k_End > prevEnd)
        {
            prevEnd = k_End;
        }
        entry.m_Fields.push_back(std::move(fe));
    }
    entry.m_TailPadding = entry.m_Size >= maxEnd ? (entry.m_Size - maxEnd) : 0;
    ComputeCacheLineCrossings(entry, cacheLineBytes);
    return entry;
}

auto BuildEnumEntry(const Program& program, const Enumeration& en, uint64_t cacheLineBytes) -> TypeEntry
{
    TypeEntry entry;
    entry.m_Name = en.m_Type.m_Name.Str();
    entry.m_Kind = "enum";

    std::set<std::string> open;
    if (en.m_ReprType.HasValue())
    {
        StorageLayout whole{};
        if (program.m_NominalLayouts)
        {
            if (const auto k_It = program.m_NominalLayouts->find(entry.m_Name); k_It != program.m_NominalLayouts->end())
            {
                whole = k_It->second;
            }
            else
            {
                whole = SafeStorageLayout(program, *en.m_ReprType, open);
            }
        }
        else
        {
            whole = SafeStorageLayout(program, *en.m_ReprType, open);
        }
        entry.m_Size = whole.m_Size;
        entry.m_Align = whole.m_Align;
        entry.m_TailPadding = 0;
        entry.m_Discriminant.m_Present = true;
        entry.m_Discriminant.m_Size = whole.m_Size;
        entry.m_Discriminant.m_Offset = 0;
        entry.m_Discriminant.m_NicheOptimized = false;
        entry.m_Discriminant.m_TagType = DisplayType(*en.m_ReprType);
        for (size_t i = 0; i < en.m_Variants.size(); ++i)
        {
            const auto& v = en.m_Variants[i];
            VariantEntry ve;
            ve.m_Name = v.m_Name;
            ve.m_Discriminant = v.m_HasDiscriminant ? WideDecimal(v.m_DiscriminantValue) : std::to_string(i);
            entry.m_Variants.push_back(std::move(ve));
        }
        ComputeCacheLineCrossings(entry, cacheLineBytes);
        return entry;
    }

    // Standard tagged enum layout matching NominalLayout.cpp & TypeShape.cpp: { i32 tag, payload union }.
    std::vector<StorageLayout> variantLayouts;
    variantLayouts.reserve(en.m_Variants.size());
    struct RawVariant
    {
        StorageLayout m_Layout;
        std::vector<FieldEntry> m_Fields;
    };
    std::vector<RawVariant> rawVariants;
    rawVariants.reserve(en.m_Variants.size());
    for (const auto& v : en.m_Variants)
    {
        RawVariant rv;
        StorageLayout running;
        uint64_t prevEnd = 0;
        for (const auto& f : v.m_Fields)
        {
            const StorageLayout k_Inner = SafeStorageLayout(program, f.m_Type, open);
            const StorageLayout k_Own = Layout::FieldAligned(k_Inner, Layout::RecordAlignment(f.m_Annotations));
            const uint64_t k_Off = Layout::AppendField(running, k_Own);
            FieldEntry fe;
            fe.m_Name = f.m_Name;
            fe.m_Type = DisplayType(f.m_Type);
            fe.m_Offset = k_Off;
            fe.m_Size = k_Own.m_Size;
            fe.m_Align = k_Own.m_Align;
            fe.m_PaddingBefore = k_Off >= prevEnd ? (k_Off - prevEnd) : 0;
            prevEnd = k_Off + k_Own.m_Size;
            rv.m_Fields.push_back(std::move(fe));
        }
        rv.m_Layout = Layout::FinishRecord(running);
        variantLayouts.push_back(rv.m_Layout);
        rawVariants.push_back(std::move(rv));
    }

    const StorageLayout k_Payload = Layout::UnionOf(variantLayouts);
    StorageLayout whole{4, 4};
    uint64_t payloadOffset = 4;
    const bool k_HasPayload = (k_Payload.m_Size > 0 || k_Payload.m_Align > 1);
    if (k_HasPayload)
    {
        payloadOffset = Layout::AppendField(whole, k_Payload);
    }
    whole = Layout::FinishRecord(whole);
    if (program.m_NominalLayouts)
    {
        if (const auto k_It = program.m_NominalLayouts->find(entry.m_Name); k_It != program.m_NominalLayouts->end())
        {
            whole = k_It->second;
        }
    }

    entry.m_Size = whole.m_Size;
    entry.m_Align = whole.m_Align;
    entry.m_Discriminant.m_Present = true;
    entry.m_Discriminant.m_Size = 4;
    entry.m_Discriminant.m_Offset = 0;
    entry.m_Discriminant.m_NicheOptimized = false;
    entry.m_Discriminant.m_TagType = "i32";

    FieldEntry tagField;
    tagField.m_Name = "$tag";
    tagField.m_Type = "i32";
    tagField.m_Offset = 0;
    tagField.m_Size = 4;
    tagField.m_Align = 4;
    tagField.m_PaddingBefore = 0;
    entry.m_Fields.push_back(std::move(tagField));

    uint64_t maxEnd = 4;
    if (k_HasPayload)
    {
        FieldEntry payloadField;
        payloadField.m_Name = "$payload";
        payloadField.m_Type = "union";
        payloadField.m_Offset = payloadOffset;
        payloadField.m_Size = k_Payload.m_Size;
        payloadField.m_Align = k_Payload.m_Align;
        payloadField.m_PaddingBefore = payloadOffset >= 4 ? (payloadOffset - 4) : 0;
        maxEnd = payloadOffset + k_Payload.m_Size;
        entry.m_Fields.push_back(std::move(payloadField));
    }
    entry.m_TailPadding = entry.m_Size >= maxEnd ? (entry.m_Size - maxEnd) : 0;

    for (size_t i = 0; i < en.m_Variants.size(); ++i)
    {
        const auto& v = en.m_Variants[i];
        VariantEntry ve;
        ve.m_Name = v.m_Name;
        ve.m_Discriminant = v.m_HasDiscriminant ? WideDecimal(v.m_DiscriminantValue) : std::to_string(i);
        ve.m_PayloadOffset = k_HasPayload ? payloadOffset : 0;
        ve.m_PayloadSize = rawVariants[i].m_Layout.m_Size;
        ve.m_PayloadAlign = rawVariants[i].m_Layout.m_Align;
        for (auto& rf : rawVariants[i].m_Fields)
        {
            rf.m_Offset += ve.m_PayloadOffset;
            ve.m_Fields.push_back(std::move(rf));
        }
        entry.m_Variants.push_back(std::move(ve));
    }

    ComputeCacheLineCrossings(entry, cacheLineBytes);
    return entry;
}

// Lightweight recursive-descent type expression parser for `--layout <Type>`
// when a generic instantiation or composite/primitive type is requested directly.
struct TypeExprParser
{
    std::string_view m_Src;
    size_t m_Pos = 0;

    void SkipWs()
    {
        while (m_Pos < m_Src.size() && std::isspace(static_cast<unsigned char>(m_Src[m_Pos])) != 0)
        {
            ++m_Pos;
        }
    }

    auto Peek(char c) -> bool
    {
        SkipWs();
        return m_Pos < m_Src.size() && m_Src[m_Pos] == c;
    }

    auto Consume(char c) -> bool
    {
        if (Peek(c))
        {
            ++m_Pos;
            return true;
        }
        return false;
    }

    auto ConsumeWord(std::string_view w) -> bool
    {
        SkipWs();
        if (m_Src.substr(m_Pos).starts_with(w))
        {
            const size_t k_End = m_Pos + w.size();
            if (k_End == m_Src.size() ||
                (std::isalnum(static_cast<unsigned char>(m_Src[k_End])) == 0 && m_Src[k_End] != '_'))
            {
                m_Pos = k_End;
                return true;
            }
        }
        return false;
    }

    auto ParseNumber() -> std::optional<uint64_t>
    {
        SkipWs();
        const size_t k_Start = m_Pos;
        uint64_t val = 0;
        while (m_Pos < m_Src.size() && std::isdigit(static_cast<unsigned char>(m_Src[m_Pos])) != 0)
        {
            val = val * 10 + static_cast<uint64_t>(m_Src[m_Pos] - '0');
            ++m_Pos;
        }
        if (m_Pos == k_Start)
        {
            return std::nullopt;
        }
        return val;
    }

    auto ParseIdent() -> std::string
    {
        SkipWs();
        std::string out;
        while (m_Pos < m_Src.size())
        {
            const char k_C = m_Src[m_Pos];
            if (std::isalnum(static_cast<unsigned char>(k_C)) != 0 || k_C == '_')
            {
                out.push_back(k_C);
                ++m_Pos;
            }
            else if (k_C == ':' && m_Pos + 1 < m_Src.size() && m_Src[m_Pos + 1] == ':')
            {
                out.push_back('.');
                m_Pos += 2;
            }
            else if (k_C == '.')
            {
                out.push_back('.');
                ++m_Pos;
            }
            else
            {
                break;
            }
        }
        return out;
    }

    auto ParseType() -> std::optional<Type>
    {
        SkipWs();
        std::optional<Type> base;
        if (Consume('&'))
        {
            const bool k_Mut = ConsumeWord("mut");
            auto inner = ParseType();
            if (!inner)
            {
                return std::nullopt;
            }
            base = Type::Compose(k_Mut ? Type::Form::MutableReference : Type::Form::SharedReference, *inner);
        }
        else if (ConsumeWord("own"))
        {
            auto inner = ParseType();
            if (!inner)
            {
                return std::nullopt;
            }
            base = Type::Compose(Type::Form::Owner, *inner);
        }
        else if (ConsumeWord("const"))
        {
            auto inner = ParseType();
            if (!inner)
            {
                return std::nullopt;
            }
            if (inner->m_Form == Type::Form::Pointer)
            {
                base = Type::Compose(Type::Form::ConstPointer, *inner->m_Element);
            }
            else
            {
                base = Type::Compose(Type::Form::ConstPointer, *inner);
            }
        }
        else if (Consume('*'))
        {
            const bool k_Const = ConsumeWord("const");
            auto inner = ParseType();
            if (!inner)
            {
                return std::nullopt;
            }
            base = Type::Compose(k_Const ? Type::Form::ConstPointer : Type::Form::Pointer, *inner);
        }
        else if (Consume('['))
        {
            auto elem = ParseType();
            if (!elem)
            {
                return std::nullopt;
            }
            if (Consume(';'))
            {
                auto len = ParseNumber();
                if (!len || !Consume(']'))
                {
                    return std::nullopt;
                }
                base = Type::Array(*elem, *len);
            }
            else if (Consume(']'))
            {
                base = Type::Array(*elem, Type::k_Unsized);
            }
            else
            {
                return std::nullopt;
            }
        }
        else if (Consume('('))
        {
            std::vector<Type> elems;
            if (!Consume(')'))
            {
                while (true)
                {
                    auto elem = ParseType();
                    if (!elem)
                    {
                        return std::nullopt;
                    }
                    elems.push_back(std::move(*elem));
                    if (Consume(','))
                    {
                        if (Consume(')'))
                        {
                            break;
                        }
                        continue;
                    }
                    if (!Consume(')'))
                    {
                        return std::nullopt;
                    }
                    break;
                }
            }
            if (elems.size() == 1)
            {
                base = std::move(elems[0]);
            }
            else
            {
                Type tup;
                tup.m_Form = Type::Form::Tuple;
                tup.m_Params = std::make_shared<std::vector<Type>>(std::move(elems));
                std::string name = "(";
                for (size_t i = 0; i < tup.m_Params->size(); ++i)
                {
                    if (i > 0)
                    {
                        name += ", ";
                    }
                    name += DisplayType((*tup.m_Params)[i]);
                }
                name += ')';
                tup.m_Name = TypeName(name);
                base = std::move(tup);
            }
        }
        else
        {
            const std::string k_Name = ParseIdent();
            if (k_Name.empty())
            {
                return std::nullopt;
            }
            std::vector<Type> args;
            if (Consume('<'))
            {
                while (true)
                {
                    auto arg = ParseType();
                    if (!arg)
                    {
                        return std::nullopt;
                    }
                    args.push_back(std::move(*arg));
                    if (Consume(','))
                    {
                        continue;
                    }
                    if (!Consume('>'))
                    {
                        return std::nullopt;
                    }
                    break;
                }
            }
            if (k_Name == "Option" && args.size() == 1)
            {
                base = Type::Compose(Type::Form::Optional, args[0]);
            }
            else if (k_Name == "Result" && args.size() == 2)
            {
                base = Type::Result(args[0], args[1]);
            }
            else if ((k_Name == "Slice" || k_Name == "std.slice.Slice") && args.size() == 1)
            {
                base = Type::Compose(Type::Form::SharedReference, Type::Array(args[0], Type::k_Unsized));
            }
            else if ((k_Name == "SliceMut" || k_Name == "std.slice.SliceMut") && args.size() == 1)
            {
                base = Type::Compose(Type::Form::MutableReference, Type::Array(args[0], Type::k_Unsized));
            }
            else if ((k_Name == "Box" || k_Name == "std.memory.Box") && args.size() == 1)
            {
                base = Type::Compose(Type::Form::Owner, args[0]);
            }
            else
            {
                Type named;
                named.m_Form = Type::Form::Named;
                std::string full = k_Name;
                if (!args.empty())
                {
                    full += '<';
                    for (size_t i = 0; i < args.size(); ++i)
                    {
                        if (i > 0)
                        {
                            full += ", ";
                        }
                        full += DisplayType(args[i]);
                    }
                    full += '>';
                    const auto k_Targs = std::make_shared<TypeArguments>();
                    for (auto& a : args)
                    {
                        k_Targs->push_back(TypeArgument{std::move(a), nullptr, {}, true});
                    }
                    named.m_Args = k_Targs;
                }
                named.m_Name = TypeName(full);
                base = std::move(named);
            }
        }

        // Postfix modifiers: `*`, `?`, `[N]`
        while (base)
        {
            SkipWs();
            if (Consume('*'))
            {
                base = Type::Compose(Type::Form::Pointer, *base);
            }
            else if (Consume('?'))
            {
                base = Type::Compose(Type::Form::Optional, *base);
            }
            else if (Consume('['))
            {
                if (Consume(']'))
                {
                    base = Type::Array(*base, Type::k_Unsized);
                }
                else if (auto len = ParseNumber(); len && Consume(']'))
                {
                    base = Type::Array(*base, *len);
                }
                else
                {
                    return std::nullopt;
                }
            }
            else
            {
                break;
            }
        }
        return base;
    }
};

auto SubstituteParams(const Type& t, const std::map<std::string, Type>& subst) -> Type
{
    if (t.m_Form == Type::Form::Parameter)
    {
        if (const auto k_It = subst.find(t.m_Name.Str()); k_It != subst.end())
        {
            return k_It->second;
        }
        return t;
    }
    if (t.m_Form == Type::Form::Result && t.m_Element && t.m_Error)
    {
        return Type::Result(SubstituteParams(*t.m_Element, subst), SubstituteParams(*t.m_Error, subst));
    }
    if (t.m_Form == Type::Form::Array && t.m_Element)
    {
        return Type::Array(SubstituteParams(*t.m_Element, subst), t.m_Length);
    }
    if (t.m_Form == Type::Form::Tuple && t.m_Params)
    {
        Type out;
        out.m_Form = Type::Form::Tuple;
        const auto k_Elems = std::make_shared<std::vector<Type>>();
        k_Elems->reserve(t.m_Params->size());
        for (const auto& e : *t.m_Params)
        {
            k_Elems->push_back(SubstituteParams(e, subst));
        }
        out.m_Params = k_Elems;
        out.m_Name = t.m_Name;
        return out;
    }
    if (t.m_Element && (t.m_Form == Type::Form::Optional || t.m_Form == Type::Form::SharedReference ||
                        t.m_Form == Type::Form::MutableReference || t.m_Form == Type::Form::Owner ||
                        t.m_Form == Type::Form::Pointer || t.m_Form == Type::Form::ConstPointer))
    {
        return Type::Compose(t.m_Form, SubstituteParams(*t.m_Element, subst));
    }
    if (t.m_Form == Type::Form::Named && t.m_Args && !t.m_Args->empty())
    {
        Type out;
        out.m_Form = Type::Form::Named;
        const auto k_Args = std::make_shared<TypeArguments>();
        std::string base = t.m_Name.Str();
        const size_t k_Angle = base.find('<');
        if (k_Angle != std::string::npos)
        {
            base = base.substr(0, k_Angle);
        }
        std::string full = base + "<";
        for (size_t i = 0; i < t.m_Args->size(); ++i)
        {
            Type sub = SubstituteParams((*t.m_Args)[i].m_Type, subst);
            if (i > 0)
            {
                full += ", ";
            }
            full += DisplayType(sub);
            k_Args->push_back(TypeArgument{std::move(sub), (*t.m_Args)[i].m_Value, (*t.m_Args)[i].m_Span, true});
        }
        full += '>';
        out.m_Name = TypeName(full);
        out.m_Args = k_Args;
        return out;
    }
    return t;
}

auto ComputeExprLayout(const Program* program, const TargetDescription& target, const Type& type,
                       std::set<std::string>& open) -> std::optional<TypeEntry>;

auto ComputeExprStorage(const Program* program, const TargetDescription& target, const Type& type,
                        std::set<std::string>& open) -> std::optional<StorageLayout>
{
    if (type.m_Form == Type::Form::Tuple && type.m_Params)
    {
        StorageLayout running;
        for (const auto& elem : *type.m_Params)
        {
            const auto k_Elem = ComputeExprStorage(program, target, elem, open);
            if (!k_Elem)
            {
                return std::nullopt;
            }
            Layout::AppendField(running, *k_Elem);
        }
        return Layout::FinishRecord(running);
    }
    if (type.m_Form == Type::Form::Result)
    {
        if (!type.m_Element || !type.m_Error)
        {
            return std::nullopt;
        }
        const auto k_Ok = ComputeExprStorage(program, target, *type.m_Element, open);
        const auto k_Err = ComputeExprStorage(program, target, *type.m_Error, open);
        if (!k_Ok || !k_Err)
        {
            return std::nullopt;
        }
        const uint64_t k_PayloadAlign = std::max<uint64_t>({1, k_Ok->m_Align, k_Err->m_Align});
        const uint64_t k_RawSize = std::max(k_Ok->m_Size, k_Err->m_Size);
        const uint64_t k_PayloadSize = k_RawSize <= Layout::k_SaturatedSize - (k_PayloadAlign - 1)
                                           ? (k_RawSize + k_PayloadAlign - 1) / k_PayloadAlign * k_PayloadAlign
                                           : Layout::k_SaturatedSize;
        StorageLayout out{4, 4};
        if (k_PayloadSize > 0 || k_PayloadAlign > 1)
        {
            Layout::AppendField(out, {k_PayloadSize, k_PayloadAlign});
        }
        return Layout::FinishRecord(out);
    }
    if (type.Slice() || type.InterfaceReference() || IsOwnedInterfaceType(type))
    {
        return StorageLayout{16, 8};
    }
    if (type.Reference() || type.m_Form == Type::Form::Owner || type.Pointer() || type.FnPointer() || type.NullNiche())
    {
        return StorageLayout{8, 8};
    }
    if (type.m_Form == Type::Form::Array)
    {
        if (type.m_Length == Type::k_Unsized)
        {
            return std::nullopt;
        }
        if (!type.m_Element)
        {
            return std::nullopt;
        }
        const auto k_Element = ComputeExprStorage(program, target, *type.m_Element, open);
        if (!k_Element)
        {
            return std::nullopt;
        }
        const uint64_t k_Size = k_Element->m_Size != 0 && type.m_Length > Layout::k_SaturatedSize / k_Element->m_Size
                                    ? Layout::k_SaturatedSize
                                    : k_Element->m_Size * type.m_Length;
        return StorageLayout{k_Size, k_Element->m_Align};
    }
    if (type.m_Form == Type::Form::Optional)
    {
        if (!type.m_Element)
        {
            return std::nullopt;
        }
        const auto k_Element = ComputeExprStorage(program, target, *type.m_Element, open);
        if (!k_Element)
        {
            return std::nullopt;
        }
        StorageLayout out{1, 1};
        Layout::AppendField(out, *k_Element);
        return Layout::FinishRecord(out);
    }
    if (type.m_Name == "void")
    {
        return StorageLayout{0, 1};
    }
    if (type.m_Name.Empty() || type.m_Form == Type::Form::Parameter || type.m_Form == Type::Form::Interface)
    {
        return std::nullopt;
    }
    if (const auto k_Bits = static_cast<uint64_t>(type.Bits()))
    {
        const auto k_Bytes = (k_Bits + 7) / 8;
        return StorageLayout{k_Bytes, k_Bytes};
    }
    if (type.Simd())
    {
        return SimdLayout(type);
    }
    if (!program)
    {
        return std::nullopt;
    }
    const std::string k_Raw = type.m_Name.Str();
    const std::string k_Norm = NormalizeTypeNameForMatch(k_Raw);
    if (program->m_NominalLayouts)
    {
        if (const auto k_It = program->m_NominalLayouts->find(k_Raw); k_It != program->m_NominalLayouts->end())
        {
            return k_It->second;
        }
        for (const auto& [k_Key, k_Layout] : *program->m_NominalLayouts)
        {
            if (MatchesFilter(k_Key, StripModulePrefix(NormalizeTypeNameForMatch(k_Key)), k_Norm))
            {
                return k_Layout;
            }
        }
    }
    if (auto entry = ComputeExprLayout(program, target, type, open))
    {
        return StorageLayout{entry->m_Size, entry->m_Align};
    }
    return std::nullopt;
}

auto ComputeExprLayout(const Program* program, const TargetDescription& target, const Type& type,
                       std::set<std::string>& open) -> std::optional<TypeEntry>
{
    if (type.NullNiche())
    {
        TypeEntry e;
        e.m_Name = DisplayType(type);
        e.m_Kind = "enum";
        e.m_Size = 8;
        e.m_Align = 8;
        e.m_TailPadding = 0;
        e.m_Discriminant.m_Present = true;
        e.m_Discriminant.m_Size = 0;
        e.m_Discriminant.m_Offset = 0;
        e.m_Discriminant.m_NicheOptimized = true;
        e.m_Discriminant.m_NicheField = "ptr";
        e.m_Discriminant.m_TagType = "null_niche";
        FieldEntry f;
        f.m_Name = "value";
        f.m_Type = DisplayType(*type.m_Element);
        f.m_Offset = 0;
        f.m_Size = 8;
        f.m_Align = 8;
        f.m_PaddingBefore = 0;
        e.m_Fields.push_back(std::move(f));
        return e;
    }
    if (type.m_Form == Type::Form::Optional && type.m_Element)
    {
        const auto k_Elem = ComputeExprStorage(program, target, *type.m_Element, open);
        if (!k_Elem)
        {
            return std::nullopt;
        }
        StorageLayout whole{1, 1};
        const uint64_t k_ValOff = Layout::AppendField(whole, *k_Elem);
        whole = Layout::FinishRecord(whole);
        TypeEntry e;
        e.m_Name = DisplayType(type);
        e.m_Kind = "enum";
        e.m_Size = whole.m_Size;
        e.m_Align = whole.m_Align;
        e.m_Discriminant.m_Present = true;
        e.m_Discriminant.m_Size = 1;
        e.m_Discriminant.m_Offset = 0;
        e.m_Discriminant.m_NicheOptimized = false;
        e.m_Discriminant.m_TagType = "i1";
        e.m_Fields.push_back({"$tag", "i1", 0, 1, 1, 0, 0, 0});
        e.m_Fields.push_back(
            {"$value", DisplayType(*type.m_Element), k_ValOff, k_Elem->m_Size, k_Elem->m_Align, k_ValOff - 1, 0, 0});
        const uint64_t k_End = k_ValOff + k_Elem->m_Size;
        e.m_TailPadding = e.m_Size >= k_End ? (e.m_Size - k_End) : 0;
        return e;
    }
    if (type.m_Form == Type::Form::Result && type.m_Element && type.m_Error)
    {
        const auto k_Ok = ComputeExprStorage(program, target, *type.m_Element, open);
        const auto k_Err = ComputeExprStorage(program, target, *type.m_Error, open);
        if (!k_Ok || !k_Err)
        {
            return std::nullopt;
        }
        const uint64_t k_PayloadAlign = std::max<uint64_t>({1, k_Ok->m_Align, k_Err->m_Align});
        const uint64_t k_RawSize = std::max(k_Ok->m_Size, k_Err->m_Size);
        const uint64_t k_PayloadSize = Layout::AlignUp(k_RawSize, k_PayloadAlign);
        StorageLayout whole{4, 4};
        uint64_t payloadOff = 4;
        const bool k_HasPayload = (k_PayloadSize > 0 || k_PayloadAlign > 1);
        if (k_HasPayload)
        {
            payloadOff = Layout::AppendField(whole, {k_PayloadSize, k_PayloadAlign});
        }
        whole = Layout::FinishRecord(whole);
        TypeEntry e;
        e.m_Name = DisplayType(type);
        e.m_Kind = "enum";
        e.m_Size = whole.m_Size;
        e.m_Align = whole.m_Align;
        e.m_Discriminant.m_Present = true;
        e.m_Discriminant.m_Size = 4;
        e.m_Discriminant.m_Offset = 0;
        e.m_Discriminant.m_NicheOptimized = false;
        e.m_Discriminant.m_TagType = "i32";
        e.m_Fields.push_back({"$tag", "i32", 0, 4, 4, 0, 0, 0});
        uint64_t maxEnd = 4;
        if (k_HasPayload)
        {
            e.m_Fields.push_back(
                {"$payload", "union", payloadOff, k_PayloadSize, k_PayloadAlign, payloadOff - 4, 0, 0});
            maxEnd = payloadOff + k_PayloadSize;
        }
        e.m_TailPadding = e.m_Size >= maxEnd ? (e.m_Size - maxEnd) : 0;
        VariantEntry okV{"ok", "0", k_HasPayload ? payloadOff : 0, k_Ok->m_Size, k_Ok->m_Align, {}};
        if (k_Ok->m_Size > 0)
        {
            okV.m_Fields.push_back(
                {"value", DisplayType(*type.m_Element), okV.m_PayloadOffset, k_Ok->m_Size, k_Ok->m_Align, 0, 0, 0});
        }
        VariantEntry errV{"err", "1", k_HasPayload ? payloadOff : 0, k_Err->m_Size, k_Err->m_Align, {}};
        if (k_Err->m_Size > 0)
        {
            errV.m_Fields.push_back(
                {"error", DisplayType(*type.m_Error), errV.m_PayloadOffset, k_Err->m_Size, k_Err->m_Align, 0, 0, 0});
        }
        e.m_Variants.push_back(std::move(okV));
        e.m_Variants.push_back(std::move(errV));
        return e;
    }
    if (type.m_Form == Type::Form::Tuple && type.m_Params)
    {
        StorageLayout running;
        uint64_t prevEnd = 0;
        TypeEntry e;
        e.m_Name = DisplayType(type);
        e.m_Kind = "struct";
        for (size_t i = 0; i < type.m_Params->size(); ++i)
        {
            const auto& elem = (*type.m_Params)[i];
            const auto k_Own = ComputeExprStorage(program, target, elem, open);
            if (!k_Own)
            {
                return std::nullopt;
            }
            const uint64_t k_Off = Layout::AppendField(running, *k_Own);
            e.m_Fields.push_back({std::to_string(i), DisplayType(elem), k_Off, k_Own->m_Size, k_Own->m_Align,
                                  k_Off >= prevEnd ? (k_Off - prevEnd) : 0, 0, 0});
            prevEnd = k_Off + k_Own->m_Size;
        }
        const StorageLayout k_Whole = Layout::FinishRecord(running);
        e.m_Size = k_Whole.m_Size;
        e.m_Align = k_Whole.m_Align;
        e.m_TailPadding = e.m_Size >= prevEnd ? (e.m_Size - prevEnd) : 0;
        return e;
    }
    if (type.m_Form == Type::Form::Named && program)
    {
        const std::string k_Full = type.m_Name.Str();
        const size_t k_Angle = k_Full.find('<');
        const std::string k_Base = k_Angle == std::string::npos ? k_Full : k_Full.substr(0, k_Angle);
        if (!open.insert(k_Full).second)
        {
            return std::nullopt;
        }
        // Check generic struct templates in program.
        for (const auto& unit : program->m_Units)
        {
            for (const auto& st : unit->m_Module.m_Structures)
            {
                if (st.m_Poisoned || st.m_Placeholder)
                {
                    continue;
                }
                if (!MatchesFilter(st.m_Type.m_Name.Str(), st.m_Name, k_Base))
                {
                    continue;
                }
                const size_t k_ArgCount = type.m_Args ? type.m_Args->size() : 0;
                if (st.m_Generics.size() != k_ArgCount)
                {
                    continue;
                }
                std::map<std::string, Type> subst;
                for (size_t i = 0; i < k_ArgCount; ++i)
                {
                    subst[st.m_Generics[i].m_Name] = (*type.m_Args)[i].m_Type;
                }
                TypeEntry e;
                e.m_Name = k_Full;
                e.m_Kind = st.m_CUnion ? "c union" : st.m_CLayout ? "c struct" : st.m_Distinct ? "distinct" : "struct";
                std::vector<StorageLayout> owns;
                owns.reserve(st.m_Fields.size());
                std::vector<Type> resolvedTypes;
                resolvedTypes.reserve(st.m_Fields.size());
                for (const auto& f : st.m_Fields)
                {
                    Type ft = SubstituteParams(f.m_Type, subst);
                    const auto k_Raw = ComputeExprStorage(program, target, ft, open);
                    if (!k_Raw)
                    {
                        open.erase(k_Full);
                        return std::nullopt;
                    }
                    owns.push_back(st.m_CUnion ? Layout::FieldAligned(*k_Raw, Layout::RecordAlignment(f.m_Annotations))
                                               : Layout::FieldLayout(*k_Raw, st, f, target));
                    resolvedTypes.push_back(std::move(ft));
                }
                StorageLayout natural;
                const bool k_Bitfields = !st.m_CUnion && Layout::HasBitfields(st);
                Layout::RecordPlaces places;
                if (st.m_CUnion)
                {
                    natural = Layout::UnionOf(owns);
                }
                else if (k_Bitfields)
                {
                    places = Layout::CStructPlaces(st, owns, target);
                    natural = places.m_Whole;
                }
                else
                {
                    uint64_t prevEnd = 0;
                    for (size_t i = 0; i < st.m_Fields.size(); ++i)
                    {
                        const uint64_t k_Off = Layout::AppendField(natural, owns[i]);
                        e.m_Fields.push_back({st.m_Fields[i].m_Name, DisplayType(resolvedTypes[i]), k_Off,
                                              owns[i].m_Size, owns[i].m_Align, k_Off >= prevEnd ? (k_Off - prevEnd) : 0,
                                              0, 0});
                        prevEnd = k_Off + owns[i].m_Size;
                    }
                    natural = Layout::FinishRecord(natural);
                }
                if (st.m_CUnion || k_Bitfields)
                {
                    uint64_t prevEnd = 0;
                    for (size_t i = 0; i < st.m_Fields.size(); ++i)
                    {
                        const uint64_t k_Off = st.m_CUnion ? 0 : places.m_Fields[i].m_ByteOffset;
                        const uint64_t k_BitOff = k_Bitfields ? places.m_Fields[i].m_BitOffset : 0;
                        const uint64_t k_BitW = k_Bitfields ? places.m_Fields[i].m_BitWidth : 0;
                        const uint64_t k_Pad = st.m_CUnion ? 0 : (k_Off >= prevEnd ? (k_Off - prevEnd) : 0);
                        e.m_Fields.push_back({st.m_Fields[i].m_Name, DisplayType(resolvedTypes[i]), k_Off,
                                              owns[i].m_Size, owns[i].m_Align, k_Pad, k_BitOff, k_BitW});
                        if (!st.m_CUnion && k_Off + owns[i].m_Size > prevEnd)
                        {
                            prevEnd = k_Off + owns[i].m_Size;
                        }
                    }
                }
                const StorageLayout k_Whole = Layout::Aligned(natural, Layout::RecordAlignment(st.m_Annotations));
                uint64_t maxEnd = 0;
                for (const auto& fe : e.m_Fields)
                {
                    maxEnd = std::max(maxEnd, fe.m_Offset + fe.m_Size);
                }
                e.m_Size = k_Whole.m_Size;
                e.m_Align = k_Whole.m_Align;
                e.m_TailPadding = e.m_Size >= maxEnd ? (e.m_Size - maxEnd) : 0;
                open.erase(k_Full);
                return e;
            }
            for (const auto& en : unit->m_Module.m_Enumerations)
            {
                if (en.m_Poisoned || en.m_Placeholder)
                {
                    continue;
                }
                if (!MatchesFilter(en.m_Type.m_Name.Str(), en.m_Name, k_Base))
                {
                    continue;
                }
                const size_t k_ArgCount = type.m_Args ? type.m_Args->size() : 0;
                if (en.m_Generics.size() != k_ArgCount)
                {
                    continue;
                }
                std::map<std::string, Type> subst;
                for (size_t i = 0; i < k_ArgCount; ++i)
                {
                    subst[en.m_Generics[i].m_Name] = (*type.m_Args)[i].m_Type;
                }
                TypeEntry e;
                e.m_Name = k_Full;
                e.m_Kind = "enum";
                if (en.m_ReprType.HasValue())
                {
                    const auto k_Whole = ComputeExprStorage(program, target, *en.m_ReprType, open);
                    if (!k_Whole)
                    {
                        open.erase(k_Full);
                        return std::nullopt;
                    }
                    e.m_Size = k_Whole->m_Size;
                    e.m_Align = k_Whole->m_Align;
                    e.m_Discriminant = {true, k_Whole->m_Size, 0, false, {}, DisplayType(*en.m_ReprType)};
                    open.erase(k_Full);
                    return e;
                }
                std::vector<StorageLayout> variantLayouts;
                std::vector<std::vector<FieldEntry>> variantFields;
                for (const auto& v : en.m_Variants)
                {
                    StorageLayout running;
                    uint64_t prevEnd = 0;
                    std::vector<FieldEntry> vfields;
                    for (const auto& f : v.m_Fields)
                    {
                        const Type k_Ft = SubstituteParams(f.m_Type, subst);
                        const auto k_Raw = ComputeExprStorage(program, target, k_Ft, open);
                        if (!k_Raw)
                        {
                            open.erase(k_Full);
                            return std::nullopt;
                        }
                        const StorageLayout k_Own =
                            Layout::FieldAligned(*k_Raw, Layout::RecordAlignment(f.m_Annotations));
                        const uint64_t k_Off = Layout::AppendField(running, k_Own);
                        vfields.push_back({f.m_Name, DisplayType(k_Ft), k_Off, k_Own.m_Size, k_Own.m_Align,
                                           k_Off >= prevEnd ? (k_Off - prevEnd) : 0, 0, 0});
                        prevEnd = k_Off + k_Own.m_Size;
                    }
                    variantLayouts.push_back(Layout::FinishRecord(running));
                    variantFields.push_back(std::move(vfields));
                }
                const StorageLayout k_Payload = Layout::UnionOf(variantLayouts);
                StorageLayout whole{4, 4};
                uint64_t payloadOff = 4;
                const bool k_HasPayload = (k_Payload.m_Size > 0 || k_Payload.m_Align > 1);
                if (k_HasPayload)
                {
                    payloadOff = Layout::AppendField(whole, k_Payload);
                }
                whole = Layout::FinishRecord(whole);
                e.m_Size = whole.m_Size;
                e.m_Align = whole.m_Align;
                e.m_Discriminant = {true, 4, 0, false, {}, "i32"};
                e.m_Fields.push_back({"$tag", "i32", 0, 4, 4, 0, 0, 0});
                uint64_t maxEnd = 4;
                if (k_HasPayload)
                {
                    e.m_Fields.push_back(
                        {"$payload", "union", payloadOff, k_Payload.m_Size, k_Payload.m_Align, payloadOff - 4, 0, 0});
                    maxEnd = payloadOff + k_Payload.m_Size;
                }
                e.m_TailPadding = e.m_Size >= maxEnd ? (e.m_Size - maxEnd) : 0;
                for (size_t i = 0; i < en.m_Variants.size(); ++i)
                {
                    VariantEntry ve;
                    ve.m_Name = en.m_Variants[i].m_Name;
                    ve.m_Discriminant = en.m_Variants[i].m_HasDiscriminant
                                            ? WideDecimal(en.m_Variants[i].m_DiscriminantValue)
                                            : std::to_string(i);
                    ve.m_PayloadOffset = k_HasPayload ? payloadOff : 0;
                    ve.m_PayloadSize = variantLayouts[i].m_Size;
                    ve.m_PayloadAlign = variantLayouts[i].m_Align;
                    for (auto& vf : variantFields[i])
                    {
                        vf.m_Offset += ve.m_PayloadOffset;
                        ve.m_Fields.push_back(std::move(vf));
                    }
                    e.m_Variants.push_back(std::move(ve));
                }
                open.erase(k_Full);
                return e;
            }
        }
        open.erase(k_Full);
        return std::nullopt;
    }

    // Primitive, pointer, reference, slice, or array type.
    const auto k_Whole = ComputeExprStorage(program, target, type, open);
    if (!k_Whole || (k_Whole->m_Size == 0 && type.m_Name != "void"))
    {
        return std::nullopt;
    }
    TypeEntry e;
    e.m_Name = DisplayType(type);
    e.m_Kind = "struct";
    if (type.Bits() != 0 || type.Pointer() || type.FnPointer() || type.Reference())
    {
        e.m_Kind = type.Slice() ? "struct" : "primitive";
    }
    e.m_Size = k_Whole->m_Size;
    e.m_Align = k_Whole->m_Align;
    e.m_TailPadding = 0;
    return e;
}

auto CollectTypeEntries(const Program& program, const LayoutReportOptions& options) -> std::vector<TypeEntry>
{
    std::map<std::string, TypeEntry> entries;
    const bool k_Filtered = !options.m_TypeFilter.empty();
    const uint64_t k_CL = options.m_CacheLineBytes == 0 ? 64 : options.m_CacheLineBytes;

    const auto k_ConsiderStruct = [&](const Structure& st, bool isStd)
    {
        if (!k_Filtered && isStd)
        {
            return;
        }
        if (!st.m_Generics.empty() || st.m_Poisoned || st.m_Placeholder || st.m_COpaque)
        {
            return;
        }
        const std::string k_Key = st.m_Type.m_Name.Str();
        if (!MatchesFilter(k_Key, st.m_Name, options.m_TypeFilter))
        {
            return;
        }
        if (!CanUseExactRecordLayout(program, st))
        {
            return;
        }
        entries.emplace(k_Key, BuildStructureEntry(program, st, k_CL));
    };

    const auto k_ConsiderEnum = [&](const Enumeration& en, bool isStd)
    {
        if (!k_Filtered && isStd)
        {
            return;
        }
        if (!en.m_Generics.empty() || en.m_Poisoned || en.m_Placeholder)
        {
            return;
        }
        const std::string k_Key = en.m_Type.m_Name.Str();
        if (!MatchesFilter(k_Key, en.m_Name, options.m_TypeFilter))
        {
            return;
        }
        if (!program.m_NominalLayouts || !program.m_NominalLayouts->contains(k_Key))
        {
            return;
        }
        entries.emplace(k_Key, BuildEnumEntry(program, en, k_CL));
    };

    for (const auto& unit : program.m_Units)
    {
        const bool k_IsStd = unit->m_ShippedStd || IsStdModuleName(unit->m_Module.m_Name);
        for (const auto& st : unit->m_Module.m_Structures)
        {
            k_ConsiderStruct(st, k_IsStd);
        }
        for (const auto& en : unit->m_Module.m_Enumerations)
        {
            k_ConsiderEnum(en, k_IsStd);
        }
    }

    // Instantiated generic structs, tuple structs, generic enums, and Result shapes.
    for (const auto& st : program.m_StructureInstances)
    {
        if (st)
        {
            k_ConsiderStruct(*st, false);
        }
    }
    for (const auto& st : program.m_TupleStructures)
    {
        if (st)
        {
            k_ConsiderStruct(*st, false);
        }
    }
    for (const auto& en : program.m_EnumerationInstances)
    {
        if (en)
        {
            k_ConsiderEnum(*en, false);
        }
    }
    if (k_Filtered)
    {
        for (const auto& en : program.m_ResultShapes)
        {
            if (en)
            {
                k_ConsiderEnum(*en, false);
            }
        }
    }

    // If a specific type expression was requested and not found among laid-out nominals,
    // parse it as a generic instantiation / composite / primitive type expression.
    if (k_Filtered && entries.empty() && program.m_Target)
    {
        TypeExprParser parser{options.m_TypeFilter, 0};
        if (auto parsed = parser.ParseType(); parsed)
        {
            parser.SkipWs();
            if (parser.m_Pos == parser.m_Src.size())
            {
                std::set<std::string> open;
                if (auto computed = ComputeExprLayout(&program, *program.m_Target, *parsed, open))
                {
                    ComputeCacheLineCrossings(*computed, k_CL);
                    entries.emplace(computed->m_Name, std::move(*computed));
                }
            }
        }
    }

    std::vector<TypeEntry> out;
    out.reserve(entries.size());
    for (auto& [k_Name, entry] : entries)
    {
        (void)k_Name;
        out.push_back(std::move(entry));
    }
    return out;
}

auto FormatEntriesJson(const std::vector<TypeEntry>& entries, std::string_view targetProfile,
                       std::string_view targetTriple) -> std::string
{
    std::string out = "{\"schema_version\":\"1.0\",\"target\":";
    out += Agni::Support::JsonString(targetProfile);
    out += ",\"target_triple\":";
    out += Agni::Support::JsonString(targetTriple);
    out += ",\"types\":[";

    for (size_t ti = 0; ti < entries.size(); ++ti)
    {
        if (ti > 0)
        {
            out.push_back(',');
        }
        const auto& e = entries[ti];
        out += "{\"name\":";
        out += Agni::Support::JsonString(e.m_Name);
        out += ",\"kind\":";
        out += Agni::Support::JsonString(e.m_Kind);
        out += ",\"size\":" + std::to_string(e.m_Size);
        out += ",\"align\":" + std::to_string(e.m_Align);
        out += ",\"tail_padding\":" + std::to_string(e.m_TailPadding);
        out += ",\"cache_line_bytes\":" + std::to_string(e.m_CacheLineBytes);
        out += ",\"cache_line_crossings\":" + std::to_string(e.m_CacheLineCrossings);
        out += ",\"crossing_fields\":[";
        for (size_t ci = 0; ci < e.m_CrossingFields.size(); ++ci)
        {
            if (ci > 0)
            {
                out.push_back(',');
            }
            out += Agni::Support::JsonString(e.m_CrossingFields[ci]);
        }
        out += "],\"discriminant\":";
        if (e.m_Discriminant.m_Present)
        {
            out += "{\"size\":" + std::to_string(e.m_Discriminant.m_Size);
            out += ",\"offset\":" + std::to_string(e.m_Discriminant.m_Offset);
            out += std::string(",\"niche_optimized\":") + (e.m_Discriminant.m_NicheOptimized ? "true" : "false");
            if (!e.m_Discriminant.m_NicheField.empty())
            {
                out += ",\"niche_field\":" + Agni::Support::JsonString(e.m_Discriminant.m_NicheField);
            }
            out += ",\"tag_type\":" + Agni::Support::JsonString(e.m_Discriminant.m_TagType);
            out += '}';
        }
        else
        {
            out += "null";
        }
        out += ",\"fields\":[";
        for (size_t fi = 0; fi < e.m_Fields.size(); ++fi)
        {
            if (fi > 0)
            {
                out.push_back(',');
            }
            const auto& f = e.m_Fields[fi];
            out += "{\"name\":" + Agni::Support::JsonString(f.m_Name);
            out += ",\"type\":" + Agni::Support::JsonString(f.m_Type);
            out += ",\"offset\":" + std::to_string(f.m_Offset);
            out += ",\"size\":" + std::to_string(f.m_Size);
            out += ",\"align\":" + std::to_string(f.m_Align);
            out += ",\"padding_before\":" + std::to_string(f.m_PaddingBefore);
            if (f.m_BitWidth != 0)
            {
                out += ",\"bit_offset\":" + std::to_string(f.m_BitOffset);
                out += ",\"bit_width\":" + std::to_string(f.m_BitWidth);
            }
            out += '}';
        }
        out += ']';
        if (!e.m_Variants.empty())
        {
            out += ",\"variants\":[";
            for (size_t vi = 0; vi < e.m_Variants.size(); ++vi)
            {
                if (vi > 0)
                {
                    out.push_back(',');
                }
                const auto& v = e.m_Variants[vi];
                out += "{\"name\":" + Agni::Support::JsonString(v.m_Name);
                out += ",\"discriminant\":" + v.m_Discriminant;
                out += ",\"payload_offset\":" + std::to_string(v.m_PayloadOffset);
                out += ",\"payload_size\":" + std::to_string(v.m_PayloadSize);
                out += ",\"payload_align\":" + std::to_string(v.m_PayloadAlign);
                out += ",\"fields\":[";
                for (size_t fi = 0; fi < v.m_Fields.size(); ++fi)
                {
                    if (fi > 0)
                    {
                        out.push_back(',');
                    }
                    const auto& f = v.m_Fields[fi];
                    out += "{\"name\":" + Agni::Support::JsonString(f.m_Name);
                    out += ",\"type\":" + Agni::Support::JsonString(f.m_Type);
                    out += ",\"offset\":" + std::to_string(f.m_Offset);
                    out += ",\"size\":" + std::to_string(f.m_Size);
                    out += ",\"align\":" + std::to_string(f.m_Align);
                    out += ",\"padding_before\":" + std::to_string(f.m_PaddingBefore);
                    out += '}';
                }
                out += "]}";
            }
            out += ']';
        }
        out += '}';
    }
    out += "]}\n";
    return out;
}

auto FormatEntriesText(const std::vector<TypeEntry>& entries, std::string_view targetProfile,
                       std::string_view targetTriple) -> std::string
{
    std::string out = "target: " + std::string(targetProfile) + " (" + std::string(targetTriple) + ")\n";
    for (const auto& e : entries)
    {
        out += e.m_Kind + " " + e.m_Name + " (size=" + std::to_string(e.m_Size) +
               ", align=" + std::to_string(e.m_Align) + ", tail_padding=" + std::to_string(e.m_TailPadding) +
               ", cache_line_crossings=" + std::to_string(e.m_CacheLineCrossings) + ")\n";
        if (e.m_Discriminant.m_Present)
        {
            out += "  discriminant: tag=" + e.m_Discriminant.m_TagType +
                   ", size=" + std::to_string(e.m_Discriminant.m_Size) +
                   ", offset=" + std::to_string(e.m_Discriminant.m_Offset) +
                   ", niche_optimized=" + (e.m_Discriminant.m_NicheOptimized ? "true" : "false") + "\n";
        }
        for (const auto& f : e.m_Fields)
        {
            out += "  +" + std::to_string(f.m_Offset) + " " + f.m_Name + ": " + f.m_Type +
                   " (size=" + std::to_string(f.m_Size) + ", align=" + std::to_string(f.m_Align) +
                   ", pad=" + std::to_string(f.m_PaddingBefore) + ")\n";
        }
        for (const auto& v : e.m_Variants)
        {
            out += "  variant " + v.m_Name + " = " + v.m_Discriminant +
                   " (payload_offset=" + std::to_string(v.m_PayloadOffset) +
                   ", payload_size=" + std::to_string(v.m_PayloadSize) + ")\n";
        }
    }
    return out;
}

} // namespace

auto LayoutReport(const Program& program) -> std::string
{
    std::map<std::string, std::string> records;
    for (const auto& unit : program.m_Units)
    {
        const auto& module = unit->m_Module;
        if (module.m_Name == "std" || module.m_Name.starts_with("std::") || module.m_Name.starts_with("std."))
        {
            continue;
        }
        for (const auto& structure : module.m_Structures)
        {
            const std::string k_Key = structure.m_Type.m_Name.Str();
            if (!structure.m_Generics.empty() || structure.m_Poisoned || !program.m_NominalLayouts ||
                !program.m_NominalLayouts->contains(k_Key))
            {
                continue;
            }
            const auto k_Laid = RecordLayout(program, structure);
            const auto k_Whole = k_Laid.m_Whole;
            std::string fields;
            for (size_t i = 0; i < structure.m_Fields.size(); ++i)
            {
                const auto& field = structure.m_Fields[i];
                const auto& place = k_Laid.m_Fields[i];
                std::string bits;
                if (place.m_BitWidth != 0)
                {
                    bits = ",\"bit_offset\":" + std::to_string(place.m_BitOffset) +
                           ",\"bit_width\":" + std::to_string(place.m_BitWidth);
                }
                fields += std::string(fields.empty() ? "" : ",") +
                          "{\"name\":" + Agni::Support::JsonString(field.m_Name) +
                          ",\"offset\":" + std::to_string(place.m_Offset) + bits +
                          ",\"size\":" + std::to_string(place.m_Storage.m_Size) +
                          ",\"align\":" + std::to_string(place.m_Storage.m_Align) + "}";
            }
            const char* kind = structure.m_CUnion     ? "c union"
                               : structure.m_CLayout  ? "c struct"
                               : structure.m_Distinct ? "distinct"
                                                      : "struct";
            records[k_Key] = "{\"name\":" + Agni::Support::JsonString(k_Key) + ",\"kind\":\"" + kind +
                             "\",\"size\":" + std::to_string(k_Whole.m_Size) +
                             ",\"align\":" + std::to_string(k_Whole.m_Align) + ",\"fields\":[" + fields + "]}";
        }
    }
    std::string out = "{\"records\":[";
    bool first = true;
    for (const auto& [k_Name, k_Record] : records)
    {
        out += (first ? "" : ",") + k_Record;
        first = false;
    }
    return out + "]}\n";
}

auto DetailedLayoutReportJson(const Program& program, const LayoutReportOptions& options) -> std::string
{
    const std::string_view k_TargetName =
        !options.m_TargetName.empty()
            ? std::string_view(options.m_TargetName)
            : (program.m_Target && program.m_Target->m_Name ? std::string_view(program.m_Target->m_Name)
                                                            : std::string_view{});
    const std::string_view k_Triple = (program.m_Target && program.m_Target->m_LlvmTriple)
                                          ? std::string_view(program.m_Target->m_LlvmTriple)
                                          : std::string_view{};
    const auto k_Entries = CollectTypeEntries(program, options);
    return FormatEntriesJson(k_Entries, k_TargetName, k_Triple);
}

auto DetailedLayoutReportText(const Program& program, const LayoutReportOptions& options) -> std::string
{
    const std::string_view k_TargetName =
        !options.m_TargetName.empty()
            ? std::string_view(options.m_TargetName)
            : (program.m_Target && program.m_Target->m_Name ? std::string_view(program.m_Target->m_Name)
                                                            : std::string_view{});
    const std::string_view k_Triple = (program.m_Target && program.m_Target->m_LlvmTriple)
                                          ? std::string_view(program.m_Target->m_LlvmTriple)
                                          : std::string_view{};
    const auto k_Entries = CollectTypeEntries(program, options);
    return FormatEntriesText(k_Entries, k_TargetName, k_Triple);
}

auto StandaloneTypeLayoutJson(std::string_view typeExpr, const TargetDescription& target,
                              std::string_view targetProfile, uint64_t cacheLineBytes) -> std::string
{
    std::vector<TypeEntry> entries;
    TypeExprParser parser{typeExpr, 0};
    if (auto parsed = parser.ParseType(); parsed)
    {
        parser.SkipWs();
        if (parser.m_Pos == parser.m_Src.size())
        {
            std::set<std::string> open;
            if (auto computed = ComputeExprLayout(nullptr, target, *parsed, open))
            {
                ComputeCacheLineCrossings(*computed, cacheLineBytes);
                entries.push_back(std::move(*computed));
            }
        }
    }
    const std::string_view k_Name =
        !targetProfile.empty() ? targetProfile : (target.m_Name ? std::string_view(target.m_Name) : std::string_view{});
    const std::string_view k_Triple = target.m_LlvmTriple ? std::string_view(target.m_LlvmTriple) : std::string_view{};
    return FormatEntriesJson(entries, k_Name, k_Triple);
}

auto StandaloneTypeLayoutText(std::string_view typeExpr, const TargetDescription& target,
                              std::string_view targetProfile, uint64_t cacheLineBytes) -> std::string
{
    std::vector<TypeEntry> entries;
    TypeExprParser parser{typeExpr, 0};
    if (auto parsed = parser.ParseType(); parsed)
    {
        parser.SkipWs();
        if (parser.m_Pos == parser.m_Src.size())
        {
            std::set<std::string> open;
            if (auto computed = ComputeExprLayout(nullptr, target, *parsed, open))
            {
                ComputeCacheLineCrossings(*computed, cacheLineBytes);
                entries.push_back(std::move(*computed));
            }
        }
    }
    const std::string_view k_Name =
        !targetProfile.empty() ? targetProfile : (target.m_Name ? std::string_view(target.m_Name) : std::string_view{});
    const std::string_view k_Triple = target.m_LlvmTriple ? std::string_view(target.m_LlvmTriple) : std::string_view{};
    return FormatEntriesText(entries, k_Name, k_Triple);
}

} // namespace Agni
