#pragma once
// L-7 slice 3: the `const fn` interpreter (docs/history.md#rhift-language-needs `## L-7`).
// Walks a const fn's checked body (Expr / Stmt trees after the checker typed them) over
// integer and bool scalars: locals, arithmetic, comparisons, `if` / `while` / `break` /
// `continue` / `return`, calls to other checked const fns. Fixed budget (D1055): 1M steps and
// call depth 256 per top-level evaluation; going over is an error, never a hang.
#include "model/Ast.hpp"
#include "model/Function.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/WideConstant.hpp"
#include "source/Span.hpp"

#include <functional>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace Agni::ConstEval
{

constexpr uint64_t k_StepBudget = 1'000'000;
constexpr int k_DepthBudget = 256;

// The checked const fn a Call names (by its resolved callee), or nullptr when the callee is
// no const fn whose body is ready to run.
using Resolve = std::function<const Function*(const Expr& call)>;

// L-7 slice 6: a generic const fn runs per call with its type arguments. The checker
// substitutes them into a type that mentions the fn's parameters and lays out the concrete
// result of `memory::size_of` / `align_of` (an unfolded layout query in a generic body).
struct Generics
{
    std::function<Type(const Function& generic, const std::vector<Type>& args, const Type& t)> m_Substitute;
    std::function<std::optional<Wide>(const std::string& query, const Type& t)> m_Layout;
    const Program* m_Program = nullptr;
    std::string m_SiteModule;
    // Static storage (zero-filled .bss/.data) allows Uninit<T*> fields to hold zero bytes without
    // fabricating a non-null pointer constant in user `const` evaluation.
    bool m_AllowUninitRaw = false;
};

// L-7 slice 4b: a Machine value. A scalar is `bits` (a float = its f64 bit pattern); a struct
// is `parts` in field-index order, an array its elements, a `StringView` literal `text` (the
// static type says which).
struct Value
{
    Wide m_Bits = 0;
    std::vector<Value> m_Parts;
    std::optional<std::string> m_Text = std::nullopt;
    Value() = default;
    Value(Wide b) // NOLINT(google-explicit-constructor): scalars read as values
        : m_Bits(b)
    {
    }
};

struct Outcome
{
    std::optional<Wide> m_Value;
    // The whole result (an aggregate's parts too); set whenever `value` is.
    std::optional<Value> m_Full;
    // Set when evaluation started but failed (budget, overflow, division by zero): the
    // reason, reported by the caller as a diagnostic naming its constant context.
    std::string m_Error;
    Span m_At = {};
};

// L-7 slice 4: a float-typed Outcome value is the f64 bit pattern; this decodes it.
auto FloatValue(Wide bits) -> double;

// Evaluates a checked expression with no locals (a const initializer, a static_assert
// condition): folded constants, operators, calls to const fns.
// Without `generics`, a generic const fn call fails evaluation (E0835 at the caller).
auto Expression(const Expr& e, const Resolve& resolve, const Generics* generics = nullptr) -> Outcome;
// UA2: `e` from the body of generic `instance_of` (a default interface body, a generic fn),
// evaluated as that body's instance for `type_args` (a deferred block `static_assert` over
// `meta::has_hidden<Self>()`).
auto ExpressionIn(const Expr& e, const Resolve& resolve, const Generics& generics, const Function& instanceOf,
                  std::vector<Type> typeArgs) -> Outcome;
// Calls `f` with already folded argument values; a generic `f` runs as the instance for
// `type_args` through `generics` (an array length `u8[stride_of<T>()]`).
auto Call(const Function& f, const std::vector<Wide>& args, const Resolve& resolve, const Generics* generics = nullptr,
          std::vector<Type> typeArgs = {}) -> Outcome;

// The first construct of a checked const fn body outside the v1 subset (E0901 names it), as
// (span, what); nullopt when the whole body can run at compile time.
auto RefusedConstruct(const Function& f, const Resolve& resolve, const Program* program = nullptr)
    -> std::optional<std::pair<Span, std::string>>;

} // namespace Agni::ConstEval
