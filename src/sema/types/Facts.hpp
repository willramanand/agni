#pragma once

namespace Agni
{

struct Program;
struct Type;
struct TypeFacts;
struct Caps;
struct StorageLayout;
// Serial callers initialize program.type_facts. Workers only observe complete
// shared entries. Missing fields are filled on task-local copies.
// Parameter-dependent results live in scratch and expire with their caller.
auto LookupTypeFacts(const Program& program, const Type& type, TypeFacts& scratch) -> TypeFacts&;
auto TypeCapabilities(const Program& program, const Type& type) -> Caps;
auto MemoizedLayout(const Program& program, const Type& type) -> StorageLayout;

struct Structure;
auto TupleStructure(const Program& program, const Type& type) -> const Structure*;
} // namespace Agni
