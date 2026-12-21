#pragma once

#include <string>
#include <string_view>
#include <vector>

namespace Agni
{

struct Function;
struct Interface;
struct Program;
struct Type;
auto DisplayType(const Type& type) -> std::string;

// Like display_type, but name inferred closure and async types by their source
// in diagnostics, including inside composites.
auto DisplayDiagnosticType(const Program& program, const Type& type) -> std::string;

auto DisplayFunction(const Function& function, std::string_view sourceText = {}) -> std::string;
// c7 slice 5 (D737): the Program::conformance_homes / conformance_methods args
// text of interface `interface` for `self`: the written args, then each omitted
// one's default (`Self` = self).
auto BoundArgumentsText(const Interface& interface, const std::vector<Type>& written, const Type& self) -> std::string;

} // namespace Agni
