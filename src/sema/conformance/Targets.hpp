#pragma once

#include <optional>
#include <string>

#include "model/type.h"
#include "source/span.h"

namespace crux
{

struct Function;
struct Program;
struct StatementRecord;
struct Structure;
struct Unit;
[[nodiscard]]
auto IsStatementMethodTarget(const Program& program, const Type& t) -> bool;
[[nodiscard]]
auto NamesForeignType(Program& program, Unit& unit, const std::string& written, const std::string& name,
                      const std::string& moduleName) -> bool;
[[nodiscard]]
auto ResolveConformanceTarget(Program& program, Unit& unit, const Type& written, Span writtenSpan) -> Type;
[[nodiscard]]
auto ResolveStatementTarget(Program& program, Unit& unit, const StatementRecord& impl) -> Type;
[[nodiscard]]
auto ResolveStatementMethodType(Program& program, Unit& unit, Function& f, const std::string& method)
    -> std::optional<Type>;
[[nodiscard]]
auto RegisterStatementMethod(Program& program, Unit& unit, Function& f, const std::string& owner,
                             const std::string& method) -> Structure*;

} // namespace crux
