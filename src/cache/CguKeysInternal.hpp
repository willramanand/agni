#ifndef AGNI_SRC_CACHE_CGU_KEYS_INTERNAL_H_
#define AGNI_SRC_CACHE_CGU_KEYS_INTERNAL_H_

#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

#include "base/Hash.hpp"
#include "model/Ast.hpp"
#include "model/Program.hpp"

namespace Agni::cache_internal {

std::string LayoutText(const Program& program,
                       const std::vector<std::string>& roots);
void AppendImportedSurfaces(Hasher& hasher, const Program& program,
                            size_t index);
void CollectBodyCallsStmt(const Stmt& st, std::vector<std::string_view>& out);

}  // namespace Agni::cache_internal

#endif  // AGNI_SRC_CACHE_CGU_KEYS_INTERNAL_H_
