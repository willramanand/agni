#ifndef AGNI_SRC_SEMA_TYPES_LAYOUT_QUERIES_H_
#define AGNI_SRC_SEMA_TYPES_LAYOUT_QUERIES_H_

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace crux {

struct Program;
struct Unit;
struct Type;
struct Structure;
struct Expr;
bool CUnionType(const Program& program, const Type& type);
const Structure* PackedRecord(const Program& program, const Type& type);
const char* BuiltinArgumentError(const Expr& call, size_t types,
                                 std::optional<size_t> values = {});
bool ModuleShadowsName(const Unit& unit, std::string_view name);
bool MemoryLayoutQuery(std::string_view name);
std::optional<std::string> LayoutQueryName(Program& program, Unit& unit,
                                           const Expr& e);
uint64_t OffsetPath(const Program& program, const Unit& unit, const Type& root,
                    const Expr& call);

}  // namespace crux

#endif  // AGNI_SRC_SEMA_TYPES_LAYOUT_QUERIES_H_
