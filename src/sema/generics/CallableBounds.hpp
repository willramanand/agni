#pragma once

#include <optional>

#include "model/Type.hpp"

namespace Agni
{

struct Function;
struct GenericParam;
struct Program;
struct FnConformance
{
    Type m_Signature; // as a native `fn(A): R` pointer type
    bool m_MutableBody = false;
    bool m_OnceBody = false;
    const Function* m_Literal = nullptr;
};

// A generic async closure may require constructing its operation type.
auto ClosureFnConformance(Program& program, const Type& argument) -> std::optional<FnConformance>;
auto SatisfiesFnBound(Program& program, const GenericParam& p, const Type& sig, const Type& argument,
                      const GenericParam* own = nullptr) -> bool;

} // namespace Agni
