#ifndef AGNI_SRC_SEMA_VISIBILITY_H_
#define AGNI_SRC_SEMA_VISIBILITY_H_

#include <string>
#include <string_view>

#include "source/Span.hpp"

namespace Agni {

struct Field;
struct Module;
struct Program;
struct Unit;
// A pub(pkg) field is hidden when its declaring unit belongs to another
// package.
bool PackageHidden(const Program& program, const Unit& from, const Field& field,
                   const std::string& module_name);
// Validate pub(std) before pub(pkg) and report on the requesting worker.
void RequireVisibleMember(const Program& program, const Unit& from,
                          const Module& target, std::string_view member,
                          const std::string& shown, Span span);

}  // namespace Agni

#endif  // AGNI_SRC_SEMA_VISIBILITY_H_
