#ifndef AGNI_SRC_SEMA_GENERICS_PARAMETER_LOOKUP_H_
#define AGNI_SRC_SEMA_GENERICS_PARAMETER_LOOKUP_H_

#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

#include "model/GenericParam.hpp"

namespace Agni {

struct Program;
struct Type;
const GenericParam* ScopeTypeParameter(const Program& program,
                                       const Type& type);
// R4-2 (D1013): calls `visit` on each non-projection scope parameter named
// `name` and each bounded projection `T.Name` (GenericParam::projections) of
// that spelling.
template <typename Visit>
void EachNamedParameter(const std::vector<GenericParam>* scope,
                        const std::string& name, Visit&& visit) {
  for (size_t i = 0; scope && i < scope->size(); ++i) {
    const auto& p = (*scope)[i];
    if (p.m_Name == name) {
      visit(p);
    }
    for (const auto& q : p.m_Projections) {
      if (q.m_Name == name) {
        visit(q);
      }
    }
  }
}

// Ordinary template parameters only. A named projection is not a positional
// argument.
inline const GenericParam* FindTemplateParam(
    const std::vector<GenericParam>& generics, std::string_view name,
    size_t* index_out = nullptr) {
  for (size_t i = 0; i < generics.size(); ++i) {
    if (generics[i].m_Name == name) {
      if (index_out) {
        *index_out = i;
      }
      return &generics[i];
    }
  }
  return nullptr;
}

}  // namespace Agni

#endif  // AGNI_SRC_SEMA_GENERICS_PARAMETER_LOOKUP_H_
