#ifndef AGNI_SRC_SEMA_SUBSTITUTION_H_
#define AGNI_SRC_SEMA_SUBSTITUTION_H_

#include <functional>
#include <string>
#include <string_view>
#include <vector>

#include "model/generic_param.h"
#include "model/type.h"
#include "model/wide_constant.h"
#include "source/span.h"

namespace crux {

struct Expr;
struct Program;
struct Function;
struct Source;
// DF.5: canonical spelling and substitution of parametric array length
// expressions (`u8[N]`, `u64[(BITS + 63) / 64]`), shared between the checker
// and generic monomorphization.
std::string canonical_length_text(const Expr& expr);
Type rebuild_array_type(Type element, const Type& template_array);
Type substitute_array_length(
    const Program& program, Type element, const Type& array_type,
    const std::function<const Type*(std::string_view)>& lookup, Source* source,
    Span span);
Type substitute_type_params(Program& program,
                            const std::vector<GenericParam>& generics,
                            const std::vector<Type>& args, const Type& t);
const Function* const_callee_of(const Program& program, const Expr& call,
                                bool any = false);
bool const_argument(const Type& t);
Wide const_argument_value(const Type& t);
std::string const_argument_text(Wide value);

}  // namespace crux

#endif  // AGNI_SRC_SEMA_SUBSTITUTION_H_
