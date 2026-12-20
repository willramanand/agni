#ifndef AGNI_SRC_SEMA_GENERICS_CONST_ARGUMENTS_H_
#define AGNI_SRC_SEMA_GENERICS_CONST_ARGUMENTS_H_

#include <string>

#include "model/WideConstant.hpp"
#include "sema/types/resolve.h"
#include "source/Span.hpp"

namespace Agni {

struct Program;
struct GenericParam;
struct Unit;
struct Source;
struct Type;
struct TypeArgument;
Type ConstArgRangeCheck(Source& source, const GenericParam& param,
                        const std::string& owner, Wide value, Span span);
Type ConstTypeArgument(Program& program, Unit& unit, const GenericParam& param,
                       const std::string& owner, const TypeArgument& written,
                       const LocalNames* locals);

}  // namespace Agni

#endif  // AGNI_SRC_SEMA_GENERICS_CONST_ARGUMENTS_H_
