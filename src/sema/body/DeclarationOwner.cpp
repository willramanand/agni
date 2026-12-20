#include "sema/body/DeclarationOwner.hpp"

#include <type_traits>
#include <vector>

#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/Unit.hpp"
#include "sema/Context.hpp"
#include "sema/DeclarationIndex.hpp"

namespace Agni {

namespace {
template <typename Declaration>
const Unit* UnitOwning(const Program& program, const Declaration& declaration,
                       std::vector<Declaration> Module::* members) {
  if constexpr (std::is_same_v<Declaration, Function>) {
    if (program.m_CheckIndex && members == &Module::m_Functions) {
      return program.m_CheckIndex->Declarations().UnitFor(&declaration);
    }
  }
  for (const auto& candidate : program.m_Units) {
    const auto& list = candidate->m_Module.*members;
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
  return UnitOwning(program, declaration, &Module::m_Functions);
}
const Unit* FindDeclarationOwner(const Program& program,
                                 const Constant& declaration) {
  return UnitOwning(program, declaration, &Module::m_Constants);
}

}  // namespace Agni
