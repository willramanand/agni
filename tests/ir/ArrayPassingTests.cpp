#include "base/StringHash.hpp"
#include "ir/ArrayPassing.hpp"
#include "model/Annotation.hpp"
#include "model/Declarations.hpp"
#include "model/Program.hpp"
#include "model/Traits.hpp"
#include "model/Type.hpp"
#include <cstdio>
#include <memory>

namespace
{
using Agni::Enumeration;
using Agni::Program;
using Agni::StringUnorderedMap;
using Agni::Structure;
using Agni::Type;

auto Check(bool ok, const char* why) -> bool
{
    if (!ok)
    {
        std::fprintf(stderr, "%s\n", why);
    }
    return ok;
}

auto CheckPassing() -> bool
{
    const Type k_Word("i32");
    const Type k_Words = Type::Array(k_Word, 4);
    Structure row;
    row.m_Fields.push_back({"values", k_Words, {}});
    Structure link;
    link.m_Fields.push_back({"address", Type::Compose(Type::Form::Pointer, k_Words), {}});
    Structure packed;
    packed.m_Annotations.push_back({"layout", "packed", {}, {}, {}});
    Structure bits;
    bits.m_Fields.push_back({"tag", k_Word, {}});
    bits.m_Fields.back().m_Annotations.push_back({"layout", "bits", 1, {}, {}});
    Structure overlay;
    overlay.m_CUnion = true;
    Enumeration choice;
    choice.m_Variants.emplace_back().m_Fields.push_back({"row", Type("Row"), {}});
    Type tag("Choice");
    tag.m_Traits = std::make_shared<Agni::TypeTraits>();
    tag.m_Traits->m_Enumeration = true;
    Program program;
    program.m_Structures = std::make_unique<StringUnorderedMap<Structure*>>();
    program.m_Enumerations = std::make_unique<StringUnorderedMap<Enumeration*>>();
    program.m_NominalContainsArray = std::make_unique<StringUnorderedMap<bool>>();
    program.m_Structures->emplace("Row", &row);
    program.m_Structures->emplace("Link", &link);
    program.m_Structures->emplace("Packed", &packed);
    program.m_Structures->emplace("Bits", &bits);
    program.m_Structures->emplace("Overlay", &overlay);
    program.m_Enumerations->emplace("Choice", &choice);
    bool ok = true;
    Agni::SettleLoweringMemos(program);
    ok &= Check(Agni::ContainsArray(program, tag) && program.m_NominalContainsArray->empty(),
                "unfinalized traits entered the shared memo");

    program.m_TraitsFinal = true;
    ok &= Check(Agni::ContainsArray(program, tag) && program.m_NominalContainsArray->empty(),
                "a worker query published a new passing fact");
    Agni::SettleLoweringMemos(program);
    const auto k_Snapshot = *program.m_NominalContainsArray;
    ok &= Check(k_Snapshot.size() == 6 && k_Snapshot.at("Row") && !k_Snapshot.at("Link") && k_Snapshot.at("Packed") &&
                    k_Snapshot.at("Bits") && k_Snapshot.at("Overlay") && k_Snapshot.at("Choice"),
                "aggregate passing classification changed");
    ok &= Check(Agni::ContainsArray(program, tag) &&
                    Agni::ContainsArray(program, Type::Compose(Type::Form::Optional, tag)),
                "nested by-value array was missed");
    ok &= Check(!Agni::ContainsArray(program, Type::Compose(Type::Form::Owner, tag)) &&
                    !Agni::ContainsArray(program, Type::Compose(Type::Form::SharedReference, k_Words)),
                "indirection counted as a value array");
    ok &= Check(!Agni::ContainsArray(program, Type("Unknown")), "unknown type classified as holding an array");
    Agni::SettleLoweringMemos(program);
    ok &= Check(*program.m_NominalContainsArray == k_Snapshot, "subsequent queries changed settled passing facts");
    return ok;
}
} // namespace

auto main() -> int
{
    return CheckPassing() ? 0 : 1;
}
