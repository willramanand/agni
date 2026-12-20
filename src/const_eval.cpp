// L-7 slice 3: the `const fn` interpreter (const_eval.hpp).
#include "const_eval.hpp"
#include "sema/const_eval/Internal.hpp"

#include <bit>
#include <cstdint>
#include <optional>
#include <utility>
#include <vector>

namespace Agni::ConstEval {

double float_value(Wide bits) {
    return std::bit_cast<double>(static_cast<uint64_t>(bits));
}

Outcome expression(const Expr& e, const Resolve& resolve, const Generics* generics) {
    Internal::Machine machine{resolve};
    machine.m_Generics = generics;
    Value v = machine.Eval(e);
    if (machine.m_Failure) {
        return {std::nullopt, std::nullopt, std::move(machine.m_Failure->m_Why), machine.m_Failure->m_At};
    }
    return {v.bits, std::move(v), {}, {}};
}

Outcome expression_in(const Expr& e, const Resolve& resolve, const Generics& generics,
                      const Function& instance_of, std::vector<Type> type_args) {
    Internal::Machine machine{resolve};
    machine.m_Generics = &generics;
    machine.m_InstanceOf = &instance_of;
    machine.m_InstanceArgs = std::move(type_args);
    Value v = machine.Eval(e);
    if (machine.m_Failure) {
        return {std::nullopt, std::nullopt, std::move(machine.m_Failure->m_Why), machine.m_Failure->m_At};
    }
    return {v.bits, std::move(v), {}, {}};
}

Outcome call(const Function& f, const std::vector<Wide>& args, const Resolve& resolve,
             const Generics* generics, std::vector<Type> type_args) {
    Internal::Machine machine{resolve};
    machine.m_Generics = generics;
    if (!f.m_Generics.empty() && (!generics || type_args.size() != f.m_Generics.size())) {
        return {std::nullopt, std::nullopt,
                "a generic const fn call cannot run here at compile time", f.m_Span};
    }
    Value v = machine.Invoke(f, {args.begin(), args.end()}, f.m_Span, std::move(type_args));
    if (machine.m_Failure) {
        return {std::nullopt, std::nullopt, std::move(machine.m_Failure->m_Why), machine.m_Failure->m_At};
    }
    return {v.bits, std::move(v), {}, {}};
}

} // namespace Agni::ConstEval
