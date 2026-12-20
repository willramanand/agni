#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace Agni
{

struct Program;
struct Unit;
struct Type;
struct Structure;
struct Expr;
auto CUnionType(const Program& program, const Type& type) -> bool;
auto PackedRecord(const Program& program, const Type& type) -> const Structure*;
auto BuiltinArgumentError(const Expr& call, size_t types, std::optional<size_t> values = {}) -> const char*;
auto ModuleShadowsName(const Unit& unit, std::string_view name) -> bool;
auto MemoryLayoutQuery(std::string_view name) -> bool;
auto LayoutQueryName(Program& program, Unit& unit, const Expr& e) -> std::optional<std::string>;
auto OffsetPath(const Program& program, const Unit& unit, const Type& root, const Expr& call) -> uint64_t;

} // namespace Agni
