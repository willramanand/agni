#include "ir/CheckedShape.hpp"

#include <bit>
#include <cstdint>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "ir/Builder.hpp"
#include "ir/TypeShape.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "Target.hpp"

namespace Agni
{

namespace
{
auto CheckedShapeKey(const Program& program, const std::string& name) -> std::optional<std::string>
{
    const void* declaration = nullptr;
    if (program.m_Enumerations)
    {
        if (const auto k_Found = program.m_Enumerations->find(name); k_Found != program.m_Enumerations->end())
        {
            declaration = k_Found->second;
        }
    }
    if (!declaration && program.m_Structures)
    {
        if (const auto k_Found = program.m_Structures->find(name); k_Found != program.m_Structures->end())
        {
            declaration = k_Found->second;
        }
    }
    if (!declaration)
    {
        return std::nullopt;
    }
    std::string key = "checked$";
    if (program.m_Target)
    {
        key.append(program.m_Target->m_LlvmTriple ? program.m_Target->m_LlvmTriple : "");
        key.push_back('\x1f');
        key.append(program.m_Target->m_Abi ? program.m_Target->m_Abi : "");
        key.push_back('\x1f');
        key.append(std::to_string(program.m_Target->m_PointerBits));
        key.push_back('\x1f');
    }
    else
    {
        key.append("default\x1f");
    }
    key.append(std::to_string(std::bit_cast<uintptr_t>(declaration)));
    key.push_back('\x1f');
    key.append(name);
    return key;
}
} // namespace

// H2.3a (D666, D668): the IR shape lowering gives `t`, from the walker lowering
// itself uses (ir/type_shape.h IrShape + NamedBody), memoized as shared named
// nodes keyed by target context and concrete declaration so repeated-child DAGs
// stay linear in size and time while IrTypes answers LLVM's alloc size and ABI
// alignment. Empty when the type is not laid out yet: a generic parameter
// (lowering answers per instance), void, an unsized array, a cycle or an
// unknown name.
auto CheckedIrShape(Lowering::IrTypes& types, const Program& program, const Type& t, std::set<std::string>& open)
    -> std::optional<Lowering::IrType>
{
    const Lowering::NamedShape k_Named = [&](const Type& user) -> std::optional<Lowering::IrType>
    {
        if (user.m_Name == "void")
        {
            return std::nullopt;
        }
        const std::string k_Name = user.m_Name.Str();
        if (!open.insert(k_Name).second)
        {
            return std::nullopt; // a by-value cycle is refused where the type is
                                 // declared
        }
        const auto k_CacheKey = CheckedShapeKey(program, k_Name);
        if (!k_CacheKey)
        {
            open.erase(k_Name);
            return std::nullopt;
        }
        if (const auto k_Cached = types.FindCheckedShape(*k_CacheKey))
        {
            open.erase(k_Name);
            return *k_Cached;
        }
        std::vector<Lowering::IrType> unionMembers;
        std::vector<Lowering::IrType> variantPayloads;
        auto body = Lowering::NamedBody(
            types, program, k_Name,
            [&](const Type& field)
            {
                return CheckedIrShape(types, program, field, open);
            },
            &unionMembers, &variantPayloads);
        open.erase(k_Name);
        if (!body)
        {
            return std::nullopt;
        }
        Lowering::IrType result = *body;
        if (result->m_Kind == Lowering::IrTypeNode::Kind::Struct && !result->m_Named)
        {
            const auto k_Node = types.Named(*k_CacheKey);
            types.SetBody(k_Node, result->m_Fields);
            if (!unionMembers.empty())
            {
                types.SetUnion(k_Node, std::move(unionMembers));
            }
            if (!variantPayloads.empty())
            {
                types.SetVariantPayloads(k_Node, std::move(variantPayloads));
            }
            else if (!result->m_VariantPayloads.empty())
            {
                types.SetVariantPayloads(k_Node, result->m_VariantPayloads);
            }
            if (!result->m_PackedMembers.empty())
            {
                types.SetPacked(k_Node, result->m_PackedMembers);
            }
            if (types.HasError())
            {
                return std::nullopt;
            }
            result = k_Node;
        }
        types.CacheCheckedShape(*k_CacheKey, result);
        return result;
    };
    return Lowering::IrShape(types, t, k_Named, true);
}

} // namespace Agni
