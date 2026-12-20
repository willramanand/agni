#pragma once

#include <cstdint>
#include <utility>

namespace Agni
{

struct Program;
struct Type;

// Stable 128-bit identities returned by std::reflect, high word first.
auto ReflectTypeId(const Type& type) -> std::pair<uint64_t, uint64_t>;
auto ReflectLayoutId(const Program& program, const Type& type) -> std::pair<uint64_t, uint64_t>;

} // namespace Agni
