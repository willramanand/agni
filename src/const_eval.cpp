// L-7 slice 3: the `const fn` interpreter (const_eval.hpp).
#include "const_eval.hpp"
#include "sema/const_eval/Internal.hpp"

#include <bit>
#include <cstdint>
#include <optional>
#include <utility>
#include <vector>

namespace Agni::const_eval {

double float_value(Wide bits) {
    return std::bit_cast<double>(static_cast<uint64_t>(bits));
}

Outcome expression(const Expr& e, const Resolve& resolve, const Generics* generics) {
    internal::Machine machine{resolve};
    machine.generics = generics;
    Value v = machine.eval(e);
    if (machine.failure) {
        return {std::nullopt, std::nullopt, std::move(machine.failure->why), machine.failure->at};
    }
    return {v.bits, std::move(v), {}, {}};
}

Outcome expression_in(const Expr& e, const Resolve& resolve, const Generics& generics,
                      const Function& instance_of, std::vector<Type> type_args) {
    internal::Machine machine{resolve};
    machine.generics = &generics;
    machine.instance_of = &instance_of;
    machine.instance_args = std::move(type_args);
    Value v = machine.eval(e);
    if (machine.failure) {
        return {std::nullopt, std::nullopt, std::move(machine.failure->why), machine.failure->at};
    }
    return {v.bits, std::move(v), {}, {}};
}

Outcome call(const Function& f, const std::vector<Wide>& args, const Resolve& resolve,
             const Generics* generics, std::vector<Type> type_args) {
    internal::Machine machine{resolve};
    machine.generics = generics;
    if (!f.m_Generics.empty() && (!generics || type_args.size() != f.m_Generics.size())) {
        return {std::nullopt, std::nullopt,
                "a generic const fn call cannot run here at compile time", f.m_Span};
    }
    Value v = machine.invoke(f, {args.begin(), args.end()}, f.m_Span, std::move(type_args));
    if (machine.failure) {
        return {std::nullopt, std::nullopt, std::move(machine.failure->why), machine.failure->at};
    }
    return {v.bits, std::move(v), {}, {}};
}

} // namespace Agni::const_eval
