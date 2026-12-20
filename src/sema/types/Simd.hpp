#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <utility>

#include "model/WideConstant.hpp"
#include "source/Span.hpp"

namespace Agni
{

struct Program;
struct Source;
struct Type;
struct Unit;

// Compact lane spellings are fallbacks after declared and imported names.
auto SimdAlias(const std::string& name) -> std::optional<std::pair<std::string, uint64_t>>;
auto ShadowsSimd(const Program& program, const Unit& unit, const std::string& name) -> bool;
auto SimdTemplate(Program& program, Unit& unit, const std::string& name) -> bool;
auto SimdType(Source& source, const Type& lane, Wide lanes, Span span) -> Type;

} // namespace Agni
