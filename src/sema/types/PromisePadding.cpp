#include "sema/types/PromisePadding.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "ir/data_layout.h"
#include "ir/record_layout.h"
#include "ir/type_storage.h"
#include "model/Declarations.hpp"
#include "model/GenericParam.hpp"
#include "model/Program.hpp"
#include "model/StorageLayout.hpp"
#include "model/Type.hpp"
#include "sema/generics/parameter_lookup.h"
#include "sema/generics/parameters.h"
#include "target.hpp"

namespace Agni
{

namespace
{
uint64_t ProbeAppendField(StorageLayout& record, StorageLayout field)
{
    const auto align = std::max<uint64_t>(field.align, 1);
    const auto offset = (record.size + align - 1) / align * align;
    record.size = offset + field.size;
    record.align = std::max(record.align, align);
    return offset;
}

StorageLayout ProbeFinishRecord(StorageLayout record)
{
    record.align = std::max<uint64_t>(record.align, 1);
    record.size = (record.size + record.align - 1) / record.align * record.align;
    return record;
}

std::optional<StorageLayout> ProbeTypeLayout(const Program& program, const Type& t,
                                             const std::vector<GenericParam>& generics,
                                             const std::vector<StorageLayout>& param_layouts,
                                             uint64_t symbolic_array_len, std::set<std::string>& active,
                                             std::string& pad_error)
{
    switch (t.form)
    {
    case Type::Parameter:
    {
        size_t idx = 0;
        if (!FindTemplateParam(generics, t.name.str(), &idx) || idx >= param_layouts.size())
        {
            return std::nullopt;
        }
        return param_layouts[idx];
    }
    case Type::Array:
    {
        if (t.length == Type::unsized || !t.element)
        {
            return std::nullopt;
        }
        const auto elem =
            ProbeTypeLayout(program, *t.element, generics, param_layouts, symbolic_array_len, active, pad_error);
        if (!elem)
        {
            return std::nullopt;
        }
        const uint64_t count = (t.length == 0 && !t.length_text.Empty()) ? symbolic_array_len : t.length;
        return StorageLayout{elem->size * count, elem->align};
    }
    case Type::Tuple:
    {
        if (!t.params)
        {
            return std::nullopt;
        }
        StorageLayout running;
        uint64_t packed = 0;
        for (const auto& elem : *t.params)
        {
            const auto part =
                ProbeTypeLayout(program, elem, generics, param_layouts, symbolic_array_len, active, pad_error);
            if (!part)
            {
                return std::nullopt;
            }
            ProbeAppendField(running, *part);
            packed += part->size;
        }
        const StorageLayout whole = ProbeFinishRecord(running);
        if (whole.size != packed)
        {
            pad_error = "tuple field has layout padding";
            return std::nullopt;
        }
        return whole;
    }
    case Type::Named:
        break;
    default:
        return std::nullopt;
    }
    if (auto bits = static_cast<uint64_t>(t.bits()))
    {
        const auto bytes = (bits + 7) / 8;
        return StorageLayout{bytes, bytes};
    }
    if (t.simd())
    {
        return simd_layout(t);
    }
    if (!t.traits || !t.traits->parametric)
    {
        if (!program.nominal_layouts)
        {
            return std::nullopt;
        }
        const auto found = program.nominal_layouts->find(t.name.str());
        if (found == program.nominal_layouts->end())
        {
            return std::nullopt;
        }
        return found->second;
    }
    if (!program.structures)
    {
        return std::nullopt;
    }
    const auto sfound = program.structures->find(t.name.str());
    if (sfound == program.structures->end())
    {
        return std::nullopt;
    }
    const auto& inst = *sfound->second;
    if (inst.tuple)
    {
        StorageLayout running;
        uint64_t packed = 0;
        for (const auto& field : inst.fields)
        {
            const auto part =
                ProbeTypeLayout(program, field.type, generics, param_layouts, symbolic_array_len, active, pad_error);
            if (!part)
            {
                return std::nullopt;
            }
            ProbeAppendField(running, *part);
            packed += part->size;
        }
        const StorageLayout whole = ProbeFinishRecord(running);
        if (whole.size != packed)
        {
            pad_error = "tuple field has layout padding";
            return std::nullopt;
        }
        return whole;
    }
    if (!inst.instance_of)
    {
        return std::nullopt;
    }
    const auto* root = inst.instance_of;
    if (!active.insert(root->name).second)
    {
        return std::nullopt;
    }
    std::vector<StorageLayout> child_layouts;
    child_layouts.reserve(inst.instance_args.size());
    for (const auto& arg : inst.instance_args)
    {
        const auto part = ProbeTypeLayout(program, arg, generics, param_layouts, symbolic_array_len, active, pad_error);
        if (!part)
        {
            active.erase(root->name);
            return std::nullopt;
        }
        child_layouts.push_back(*part);
    }
    StorageLayout running;
    std::vector<StorageLayout> owns;
    owns.reserve(root->fields.size());
    uint64_t packed = 0;
    for (const auto& field : root->fields)
    {
        const auto part =
            ProbeTypeLayout(program, field.type, root->generics, child_layouts, symbolic_array_len, active, pad_error);
        if (!part)
        {
            active.erase(root->name);
            return std::nullopt;
        }
        packed += part->size;
        owns.push_back(layout::FieldLayout(*part, *root, field, *program.target));
        ProbeAppendField(running, owns.back());
    }
    active.erase(root->name);
    const bool bitfields = layout::HasBitfields(*root);
    const StorageLayout natural =
        bitfields ? layout::CStructPlaces(*root, owns, *program.target).whole : ProbeFinishRecord(running);
    const StorageLayout whole = layout::Aligned(natural, layout::RecordAlignment(root->annotations));
    if (bitfields)
    {
        uint64_t bits = 0;
        for (size_t i = 0; i < root->fields.size(); ++i)
        {
            const auto width = layout::BitWidth(root->fields[i]);
            bits += width != 0 ? width : owns[i].size * 8;
        }
        if (bits != whole.size * 8)
        {
            pad_error = "field struct `" + root->name + "` has bitfield padding";
            return std::nullopt;
        }
    }
    else if (whole.size != packed)
    {
        pad_error = "field struct `" + root->name + "` has layout padding";
        return std::nullopt;
    }
    return whole;
}

std::string CheckProbePadding(const Program& program, const Structure& decl,
                              const std::vector<StorageLayout>& param_layouts, uint64_t symbolic_array_len)
{
    std::vector<StorageLayout> owns;
    std::vector<uint64_t> offsets;
    owns.reserve(decl.fields.size());
    offsets.reserve(decl.fields.size());
    StorageLayout running;
    uint64_t packed = 0;
    std::set<std::string> active;
    active.insert(decl.name);
    for (const auto& field : decl.fields)
    {
        std::string pad_error;
        const auto base =
            ProbeTypeLayout(program, field.type, decl.generics, param_layouts, symbolic_array_len, active, pad_error);
        if (!base)
        {
            return pad_error.empty() ? "cannot verify layout padding for field `" + field.name + "`" : pad_error;
        }
        const StorageLayout fl = layout::FieldLayout(*base, decl, field, *program.target);
        owns.push_back(fl);
        offsets.push_back(ProbeAppendField(running, fl));
        packed += base->size;
    }
    const bool bitfields = layout::HasBitfields(decl);
    const StorageLayout natural =
        bitfields ? layout::CStructPlaces(decl, owns, *program.target).whole : ProbeFinishRecord(running);
    const StorageLayout whole = layout::Aligned(natural, layout::RecordAlignment(decl.annotations));
    if (bitfields)
    {
        uint64_t bits = 0;
        for (size_t i = 0; i < decl.fields.size(); ++i)
        {
            const auto width = layout::BitWidth(decl.fields[i]);
            bits += width != 0 ? width : owns[i].size * 8;
        }
        if (bits == whole.size * 8)
        {
            return {};
        }
        return std::to_string(whole.size * 8 - bits) + " padding bits (bitfield record)";
    }
    if (whole.size == packed)
    {
        return {};
    }
    std::vector<std::pair<uint64_t, size_t>> placed;
    placed.reserve(decl.fields.size());
    for (size_t i = 0; i < decl.fields.size(); ++i)
    {
        placed.emplace_back(offsets[i], i);
    }
    std::sort(placed.begin(), placed.end());
    uint64_t end = 0;
    for (const auto& [offset, index] : placed)
    {
        if (offset > end)
        {
            return "padding at offset " + std::to_string(end) + " (" + std::to_string(offset - end) +
                   " bytes before field `" + decl.fields[index].name + "`)";
        }
        end = std::max(end, offset + owns[index].size);
    }
    return "padding at offset " + std::to_string(end) + " (" + std::to_string(whole.size - end) + " trailing bytes)";
}

} // namespace
std::string GenericPlainPaddingReason(const Program& program, const Structure& decl)
{
    static constexpr StorageLayout k_Candidates[] = {
        {1, 1}, {2, 2}, {3, 1}, {4, 4}, {8, 8},
    };
    std::vector<size_t> type_indices;
    for (size_t i = 0; i < decl.generics.size(); ++i)
    {
        if (!decl.generics[i].const_type)
        {
            type_indices.push_back(i);
        }
    }
    std::vector<StorageLayout> probe(decl.generics.size(), {8, 8});
    const auto check_array_lens = [&](const std::vector<StorageLayout>& cur) -> std::string
    {
        for (const uint64_t n : {uint64_t{1}, uint64_t{3}})
        {
            if (auto msg = CheckProbePadding(program, decl, cur, n); !msg.empty())
            {
                return msg;
            }
        }
        return {};
    };
    if (type_indices.empty())
    {
        return check_array_lens(probe);
    }
    if (type_indices.size() <= 2)
    {
        std::string found;
        auto rec = [&](auto& self, size_t pos) -> bool
        {
            if (pos == type_indices.size())
            {
                found = check_array_lens(probe);
                return !found.empty();
            }
            for (const auto& cand : k_Candidates)
            {
                probe[type_indices[pos]] = cand;
                if (self(self, pos + 1))
                {
                    return true;
                }
            }
            return false;
        };
        rec(rec, 0);
        return found;
    }
    for (const auto& cand : k_Candidates)
    {
        for (const size_t idx : type_indices)
        {
            probe[idx] = cand;
        }
        if (auto msg = check_array_lens(probe); !msg.empty())
        {
            return msg;
        }
    }
    for (const size_t pivot : type_indices)
    {
        for (const auto& pivot_cand : k_Candidates)
        {
            for (const auto& rest_cand : {StorageLayout{1, 1}, StorageLayout{8, 8}})
            {
                for (const size_t idx : type_indices)
                {
                    probe[idx] = idx == pivot ? pivot_cand : rest_cand;
                }
                if (auto msg = check_array_lens(probe); !msg.empty())
                {
                    return msg;
                }
            }
        }
    }
    return {};
}

} // namespace Agni
