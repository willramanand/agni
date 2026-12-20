#include "ir/CheckedShape.hpp"

#include <optional>
#include <set>
#include <string>

#include "ir/Builder.hpp"
#include "ir/TypeShape.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"

namespace Agni {

// H2.3a (D666, D668): the IR shape lowering gives `t`, from the walker lowering
// itself uses (ir/type_shape.h IrShape + NamedBody), named structs /
// enums expanded to their literal bodies, so IrTypes answers LLVM's alloc size
// and ABI alignment (one datalayout family, tests/layout_probe.cpp). Empty when
// the type is not laid out yet: a generic parameter (lowering answers per
// instance), void, an unsized array or an unknown name.
std::optional<Lowering::IrType> CheckedIrShape(Lowering::IrTypes& types,
                                               const Program& program,
                                               const Type& t,
                                               std::set<std::string>& open) {
  const Lowering::NamedShape named =
      [&](const Type& user) -> std::optional<Lowering::IrType> {
    if (user.m_Name == "void") {
      return std::nullopt;
    }
    const std::string name = user.m_Name.Str();
    if (!open.insert(name).second) {
      return std::nullopt;  // a by-value cycle is refused where the type is
                            // declared
    }
    auto body =
        Lowering::NamedBody(types, program, name, [&](const Type& field) {
          return CheckedIrShape(types, program, field, open);
        });
    open.erase(name);
    return body;
  };
  return Lowering::IrShape(types, t, named, true);
}

}  // namespace Agni
