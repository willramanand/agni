#include "sema/body/declaration_owner.h"

#include <type_traits>
#include <vector>

#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/Unit.hpp"
#include "sema/context.h"
#include "sema/declaration_index.h"

namespace Agni {

namespace {
template <typename Declaration>
const Unit* UnitOwning(const Program& program, const Declaration& declaration,
                       std::vector<Declaration> Module::* members) {
  if constexpr (std::is_same_v<Declaration, Function>) {
    if (program.check_index && members == &Module::functions) {
      return program.check_index->Declarations().UnitFor(&declaration);
    }
  }
  for (const auto& candidate : program.units) {
    const auto& list = candidate->module.*members;
    if (!list.empty() && &declaration >= list.data() &&
        &declaration < list.data() + list.size()) {
      return candidate.get();
    }
  }
  return nullptr;
}

}  // namespace
const Unit* FindDeclarationOwner(const Program& program,
                                 const Function& declaration) {
  return UnitOwning(program, declaration, &Module::functions);
}
const Unit* FindDeclarationOwner(const Program& program,
                                 const Constant& declaration) {
  return UnitOwning(program, declaration, &Module::constants);
}

}  // namespace Agni
