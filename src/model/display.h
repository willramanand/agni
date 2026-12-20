#ifndef AGNI_SRC_MODEL_DISPLAY_H_
#define AGNI_SRC_MODEL_DISPLAY_H_

#include <string>
#include <vector>

namespace crux {

struct Function;
struct Interface;
struct Program;
struct Type;
std::string display_type(const Type& type);

// Like display_type, but name inferred closure and async types by their source
// in diagnostics, including inside composites.
std::string display_diagnostic_type(const Program& program, const Type& type);

std::string display_function(const Function& function);
// c7 slice 5 (D737): the Program::conformance_homes / conformance_methods args
// text of interface `interface` for `self`: the written args, then each omitted
// one's default (`Self` = self).
std::string bound_arguments_text(const Interface& interface,
                                 const std::vector<Type>& written,
                                 const Type& self);

}  // namespace crux

#endif  // AGNI_SRC_MODEL_DISPLAY_H_
