#ifndef AGNI_SRC_SEMA_TYPES_FACTS_H_
#define AGNI_SRC_SEMA_TYPES_FACTS_H_

namespace crux {

struct Program;
struct Type;
struct TypeFacts;
struct Caps;
struct StorageLayout;
// Serial callers initialize program.type_facts. Workers only observe complete
// shared entries. Missing fields are filled on task-local copies.
// Parameter-dependent results live in scratch and expire with their caller.
TypeFacts& LookupTypeFacts(const Program& program, const Type& type,
                           TypeFacts& scratch);
Caps TypeCapabilities(const Program& program, const Type& type);
StorageLayout MemoizedLayout(const Program& program, const Type& type);

struct Structure;
const Structure* TupleStructure(const Program& program, const Type& type);
}  // namespace crux

#endif  // AGNI_SRC_SEMA_TYPES_FACTS_H_
