#pragma once

#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

#include "base/Hash.hpp"
#include "model/Ast.hpp"
#include "model/Program.hpp"

namespace Agni::CacheInternal
{

auto LayoutText(const Program& program, const std::vector<std::string>& roots) -> std::string;
void AppendImportedSurfaces(Hasher& hasher, const Program& program, size_t index);
void CollectBodyCallsStmt(const Stmt& st, std::vector<std::string_view>& out);

} // namespace Agni::CacheInternal
