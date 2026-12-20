#ifndef AGNI_SRC_SEMA_GENERICS_PLAIN_BOUNDS_H_
#define AGNI_SRC_SEMA_GENERICS_PLAIN_BOUNDS_H_

#include <set>
#include <string>

#include "source/Span.hpp"

namespace Agni {

struct Program;
struct Type;

std::string LocateDeclSpan(const Program& program, const std::string& module,
                           Span span);
bool PlainType(const Program& program, const Type& type);
bool PlainRule(const Program& program, const Type& type,
               std::set<std::string>& open, std::string* why);
std::string PlainFailure(const Program& program, const Type& type);
std::string PlainFailureTail(const Program& program, const Type& type);
std::string ZeroValidFailure(const Program& program, const Type& type,
                             std::set<std::string>& open);

}  // namespace Agni

#endif  // AGNI_SRC_SEMA_GENERICS_PLAIN_BOUNDS_H_
