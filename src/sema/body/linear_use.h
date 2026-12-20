#ifndef AGNI_SRC_SEMA_BODY_LINEAR_USE_H_
#define AGNI_SRC_SEMA_BODY_LINEAR_USE_H_

#include <string_view>

#include "source/Span.hpp"

namespace Agni {

struct Program;
struct Source;
struct Type;
struct Expr;
bool MayNeedDrop(const Type& type);
void FailForeignDestructure(const Program& program, Source& s, const Type& type,
                            std::string_view what, Span span);
void FailUnconsumed(const Program& program, Source& s, const Type& type,
                    std::string_view what, Span span,
                    const Expr* value = nullptr,
                    const char* operation = "match-pattern");

}  // namespace Agni

#endif  // AGNI_SRC_SEMA_BODY_LINEAR_USE_H_
