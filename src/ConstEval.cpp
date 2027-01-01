// L-7 slice 3: the `const fn` interpreter (const_eval.hpp).
#include "ConstEval.hpp"
#include "sema/const_eval/Internal.hpp"

#include <bit>
#include <cstdint>
#include <optional>
#include <unordered_map>
#include <utility>
#include <vector>

namespace Agni::ConstEval
{

auto FloatValue(Wide bits) -> double
{
    return std::bit_cast<double>(static_cast<uint64_t>(bits));
}

auto Expression(const Expr& e, const Resolve& resolve, const Generics* generics) -> Outcome
{
    std::unordered_map<int, Value> frame;
    Internal::Machine machine{resolve};
    machine.m_Locals = &frame;
    machine.m_Generics = generics;
    Value v = machine.Eval(e);
    if (machine.m_Failure)
    {
        return {std::nullopt, std::nullopt, std::move(machine.m_Failure->m_Why), machine.m_Failure->m_At};
    }
    return {v.m_Bits, std::move(v), {}, {}};
}

auto ExpressionIn(const Expr& e, const Resolve& resolve, const Generics& generics, const Function& instanceOf,
                  std::vector<Type> typeArgs) -> Outcome
{
    std::unordered_map<int, Value> frame;
    Internal::Machine machine{resolve};
    machine.m_Locals = &frame;
    machine.m_Generics = &generics;
    machine.m_InstanceOf = &instanceOf;
    machine.m_InstanceArgs = std::move(typeArgs);
    Value v = machine.Eval(e);
    if (machine.m_Failure)
    {
        return {std::nullopt, std::nullopt, std::move(machine.m_Failure->m_Why), machine.m_Failure->m_At};
    }
    return {v.m_Bits, std::move(v), {}, {}};
}

auto Call(const Function& f, const std::vector<Wide>& args, const Resolve& resolve, const Generics* generics,
          std::vector<Type> typeArgs) -> Outcome
{
    Internal::Machine machine{resolve};
    machine.m_Generics = generics;
    if (!f.m_Generics.empty() && (!generics || typeArgs.size() != f.m_Generics.size()))
    {
        return {std::nullopt, std::nullopt, "a generic const fn call cannot run here at compile time", f.m_Span};
    }
    Value v = machine.Invoke(f, {args.begin(), args.end()}, f.m_Span, std::move(typeArgs));
    if (machine.m_Failure)
    {
        return {std::nullopt, std::nullopt, std::move(machine.m_Failure->m_Why), machine.m_Failure->m_At};
    }
    return {v.m_Bits, std::move(v), {}, {}};
}

} // namespace Agni::ConstEval
