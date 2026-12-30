#include "ir/CheckedShape.hpp"

#include <optional>
#include <set>
#include <string>

#include "ir/Builder.hpp"
#include "ir/TypeShape.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"

namespace Agni
{

// H2.3a (D666, D668): the IR shape lowering gives `t`, from the walker lowering
// itself uses (ir/type_shape.h IrShape + NamedBody), named structs /
// enums expanded to their literal bodies, so IrTypes answers LLVM's alloc size
// and ABI alignment (one datalayout family, tests/layout_probe.cpp). Empty when
// the type is not laid out yet: a generic parameter (lowering answers per
// instance), void, an unsized array or an unknown name.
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
        auto body = Lowering::NamedBody(types, program, k_Name,
                                        [&](const Type& field)
                                        {
                                            return CheckedIrShape(types, program, field, open);
                                        });
        open.erase(k_Name);
        return body;
    };
    return Lowering::IrShape(types, t, k_Named, true);
}

} // namespace Agni
