#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

#include "model/Ast.hpp"
#include "model/WideConstant.hpp"
#include "sema/types/Resolve.hpp"
#include "source/Span.hpp"

namespace Agni
{

struct Program;
struct Unit;
struct GenericParam;
struct Type;
struct Source;
auto ConstParameter(const Program& program, std::string_view name) -> const GenericParam*;
auto FindCheckedIntConstant(Program& program, Unit& unit, const std::string& name, Span span, const LocalNames* locals,
                            const char* context, bool requireFound) -> std::optional<Wide>;

// A top-level fold isolates the placeholder flag from enclosing work, even
// when the entire expression is a single unresolved parameter.
class PlaceholderScope
{
public:
    PlaceholderScope();
    ~PlaceholderScope();
    PlaceholderScope(const PlaceholderScope&) = delete;
    auto operator=(const PlaceholderScope&) -> PlaceholderScope& = delete;

private:
    bool m_Saved;
};
struct LengthFold
{
    Wide m_Value = 0;
    E m_Expr;
};

auto FoldLengthNode(Program& program, Unit& unit, const Expr& e, const LocalNames* locals) -> LengthFold;
auto FoldLengthValue(Program& program, Unit& unit, const Expr& e, const LocalNames* locals) -> Wide;
auto FoldLength(Program& program, Unit& unit, const Expr& e, const LocalNames* locals) -> uint64_t;
auto ResolveArrayType(Program& program, Unit& unit, Type element, const Expr& lengthExpr, const LocalNames* locals)
    -> Type;

} // namespace Agni
