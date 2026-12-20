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

bool Check(bool ok, const char* why)
{
    if (!ok)
    {
        std::fprintf(stderr, "%s\n", why);
    }
    return ok;
}

bool CheckPassing()
{
    const Type k_Word("i32");
    const Type k_Words = Type::array(k_Word, 4);
    Structure row;
    row.fields.push_back({"values", k_Words, {}});
    Structure link;
    link.fields.push_back({"address", Type::compose(Type::Pointer, k_Words), {}});
    Structure packed;
    packed.annotations.push_back({"layout", "packed", {}, {}, {}});
    Structure bits;
    bits.fields.push_back({"tag", k_Word, {}});
    bits.fields.back().annotations.push_back({"layout", "bits", 1, {}, {}});
    Structure overlay;
    overlay.c_union = true;
    Enumeration choice;
    choice.variants.emplace_back().fields.push_back({"row", Type("Row"), {}});
    Type tag("Choice");
    tag.traits = std::make_shared<Agni::TypeTraits>();
    tag.traits->enumeration = true;
    Program program;
    program.structures = std::make_unique<StringUnorderedMap<Structure*>>();
    program.enumerations = std::make_unique<StringUnorderedMap<Enumeration*>>();
    program.nominal_contains_array = std::make_unique<StringUnorderedMap<bool>>();
    program.structures->emplace("Row", &row);
    program.structures->emplace("Link", &link);
    program.structures->emplace("Packed", &packed);
    program.structures->emplace("Bits", &bits);
    program.structures->emplace("Overlay", &overlay);
    program.enumerations->emplace("Choice", &choice);
    bool ok = true;
    Agni::SettleLoweringMemos(program);
    ok &= Check(Agni::ContainsArray(program, tag) && program.nominal_contains_array->empty(),
                "unfinalized traits entered the shared memo");

    program.traits_final = true;
    ok &= Check(Agni::ContainsArray(program, tag) && program.nominal_contains_array->empty(),
                "a worker query published a new passing fact");
    Agni::SettleLoweringMemos(program);
    const auto k_Snapshot = *program.nominal_contains_array;
    ok &= Check(k_Snapshot.size() == 6 && k_Snapshot.at("Row") && !k_Snapshot.at("Link") && k_Snapshot.at("Packed") &&
                    k_Snapshot.at("Bits") && k_Snapshot.at("Overlay") && k_Snapshot.at("Choice"),
                "aggregate passing classification changed");
    ok &= Check(Agni::ContainsArray(program, tag) && Agni::ContainsArray(program, Type::compose(Type::Optional, tag)),
                "nested by-value array was missed");
    ok &= Check(!Agni::ContainsArray(program, Type::compose(Type::Owner, tag)) &&
                    !Agni::ContainsArray(program, Type::compose(Type::SharedReference, k_Words)),
                "indirection counted as a value array");
    ok &= Check(!Agni::ContainsArray(program, Type("Unknown")), "unknown type classified as holding an array");
    Agni::SettleLoweringMemos(program);
    ok &= Check(*program.nominal_contains_array == k_Snapshot, "subsequent queries changed settled passing facts");
    return ok;
}
} // namespace

int main()
{
    return CheckPassing() ? 0 : 1;
}
