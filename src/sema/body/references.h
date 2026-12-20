#ifndef AGNI_SRC_SEMA_BODY_REFERENCES_H_
#define AGNI_SRC_SEMA_BODY_REFERENCES_H_

#include <cstddef>
#include <optional>
#include <string>

#include "source/Span.hpp"

namespace Agni {

struct Program;
struct Unit;
struct Source;
struct SymbolReference;
// Use first declaration order even while indexing unresolved modules.
const Unit* FindUnitByModule(const Program& program, const std::string& name);
std::optional<size_t> IndexLink(Program& program, const Source& source,
                                Span use, SymbolReference target);

}  // namespace Agni

#endif  // AGNI_SRC_SEMA_BODY_REFERENCES_H_
