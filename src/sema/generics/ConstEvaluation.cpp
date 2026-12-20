#include "sema/generics/ConstEvaluation.hpp"

#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "const_eval.hpp"
#include "ir/builder.h"
#include "ir/checked_shape.h"
#include "model/Ast.hpp"
#include "model/Function.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/WideConstant.hpp"
#include "sema/Substitution.hpp"

namespace Agni {

// The const_eval resolvers: `any` = every const fn (the v1 subset check of a
// body), else only one whose checked body passed it (evaluation).
const Function* const_callee_of(const Program& program, const Expr& call,
                                bool any) {
  // L-7 slice 6: a generic call names its template (its own link name is the
  // instance's, or empty inside a generic body).
  const std::string& key = call.m_InstanceCall && call.m_InstanceCall->m_Generic
                               ? call.m_InstanceCall->m_Generic->m_LinkName
                               : call.m_LinkName.Str();
  if (call.m_Kind != Expr::Kind::Call || key.empty()) {
    return nullptr;
  }
  const auto found = program.m_ConstFunctions.find(key);
  if (found == program.m_ConstFunctions.end() ||
      (!any && !found->second->m_ConstReady)) {
    return nullptr;
  }
  return found->second;
}
// L-7 slice 6: the Machine's hooks for generic const fns (substitution,
// layouts); `types` caches the layouts and must outlive the hooks.
const_eval::Generics ConstGenericsOf(Program& program, lowering::IrTypes& types,
                                     std::string site_module) {
  return {[&program](const Function& f, const std::vector<Type>& args,
                     const Type& t) {
            return substitute_type_params(program, f.m_Generics, args, t);
          },
          [&program, &types](const std::string& query,
                             const Type& t) -> std::optional<Wide> {
            std::set<std::string> open;
            const auto laid = CheckedIrShape(types, program, t, open);
            if (!laid) {
              return std::nullopt;
            }
            return Wide(query == "size_of" ? types.alloc_size(*laid)
                                           : types.alignment(*laid));
          },
          &program, std::move(site_module)};
}

}  // namespace Agni
