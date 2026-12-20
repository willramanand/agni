#pragma once

namespace Agni
{

struct Program;
struct Structure;
struct Type;
// A type that can be stored as a field in a c struct or union.
auto IsCCompatible(const Program& program, const Type& type) -> bool;
auto CRecord(const Program& program, const Type& type) -> const Structure*;
auto DistinctStructure(const Program& program, const Type& type) -> const Structure*;
auto IsCDistinctValue(const Program& program, const Type& type) -> bool;
// First nested field kind the target cannot pass by value, or null.
auto CRecordHolds(const Program& program, const Type& root, bool simd) -> const char*;

} // namespace Agni
