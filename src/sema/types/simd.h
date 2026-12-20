#ifndef AGNI_SRC_SEMA_TYPES_SIMD_H_
#define AGNI_SRC_SEMA_TYPES_SIMD_H_

#include <cstdint>
#include <optional>
#include <string>
#include <utility>

#include "model/WideConstant.hpp"
#include "source/Span.hpp"

namespace Agni {

struct Program;
struct Source;
struct Type;
struct Unit;

// Compact lane spellings are fallbacks after declared and imported names.
std::optional<std::pair<std::string, uint64_t>> SimdAlias(
    const std::string& name);
bool ShadowsSimd(const Program& program, const Unit& unit,
                 const std::string& name);
bool SimdTemplate(Program& program, Unit& unit, const std::string& name);
Type SimdType(Source& source, const Type& lane, Wide lanes, Span span);

}  // namespace Agni

#endif  // AGNI_SRC_SEMA_TYPES_SIMD_H_
