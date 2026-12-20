#pragma once

#include <string>

namespace Agni
{

struct Program;
struct Type;
// DF.4a (E0208): how to end a value of `type`, which holds a linear value:
// names the first linear type inside it and its consumers (`; consume it by
// moving it, or with L.finish`).
auto LinearConsumeHint(const Program& program, const Type& type) -> std::string;

} // namespace Agni
