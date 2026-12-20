#pragma once

namespace Agni {

struct Program;
struct Structure;
struct Type;
// A type that can be stored as a field in a c struct or union.
bool IsCCompatible(const Program& program, const Type& type);
const Structure* CRecord(const Program& program, const Type& type);
const Structure* DistinctStructure(const Program& program, const Type& type);
bool IsCDistinctValue(const Program& program, const Type& type);
// First nested field kind the target cannot pass by value, or null.
const char* CRecordHolds(const Program& program, const Type& root, bool simd);

}  // namespace Agni
