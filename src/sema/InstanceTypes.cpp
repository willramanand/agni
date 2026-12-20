#include "sema/InstanceTypes.hpp"

#include <cstddef>
#include <functional>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "ir/Builder.hpp"
#include "ir/CheckedShape.hpp"
#include "language/LangItems.hpp"
#include "model/Declarations.hpp"
#include "model/Display.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "sema/body/WorkerContext.hpp"
#include "sema/generics/PlainBounds.hpp"
#include "sema/types/Construction.hpp"
#include "source/Span.hpp"

namespace Agni
{

// R8.1: a generic instance's clone forms `T fails E` shapes nothing spelled
// (`JoinHandle<bool> fails i32` from `R fails i32`); lowering matches on them,
// so make the enum on demand.
auto InstanceResultShape(Program& program, size_t unit, const Type& result) -> Type
{
    const bool k_Existed = program.m_Enumerations && program.m_Enumerations->contains(result.m_Name);
    Type out = ResolveResultShape(program, *program.m_Units[unit], result, Span{});
    if (!k_Existed && program.m_Enumerations)
    {
        if (const auto k_Found = program.m_Enumerations->find(out.m_Name); k_Found != program.m_Enumerations->end())
        {
            k_Found->second->m_PostCheckOnly = true;
        }
    }
    return out;
}
// R4c c5 (D473): a generic fn instance's clone maps a parametric shape
// (`Pair<T, u8>`) to the concrete instance for its substituted arguments, made
// on demand after checking.
auto OperationInstanceType(Program& program, const Structure& op, const std::vector<Type>& args) -> Type
{
    return InstantiateType(program, &op, nullptr, args);
}
auto SubstituteInstanceType(Program& program, const Type& parametric,
                            const std::function<Type(const Type&)>& substitute) -> Type
{
    // A substitution can form a new Result inside a by-value argument (for
    // example Poll<Result<T?, E>>). Its enclosing instance needs the enum
    // before it can settle its fields, just as a directly spelled Result does.
    const auto k_Argument = [&](const Type& arg)
    {
        Type mapped = substitute(arg);
        const Type* inner = &mapped;
        while (inner->m_Form == Type::Form::Optional || inner->m_Form == Type::Form::Array)
        {
            inner = inner->m_Element.get();
        }
        if (inner->m_Form == Type::Form::Result && !program.m_Enumerations->contains(inner->m_Name))
        {
            if (program.m_Navigating)
            {
                RecordThreadPoisoned();
                return mapped;
            }
            const auto* unit = ActiveCheckingUnit(program);
            ResolveResultShape(program, unit ? *unit : *program.m_Units.front(), *inner, {});
            if (HasThreadBail())
            {
                return mapped;
            }
        }
        return mapped;
    };
    const Structure* structure = nullptr;
    const Enumeration* enumeration = nullptr;
    const std::vector<Type>* args = nullptr;
    if (const auto k_S = program.m_Structures->find(parametric.m_Name); k_S != program.m_Structures->end())
    {
        if (k_S->second->m_Tuple)
        {
            std::vector<Type> concrete;
            concrete.reserve(k_S->second->m_InstanceArgs.size());
            for (const auto& arg : k_S->second->m_InstanceArgs)
            {
                concrete.push_back(k_Argument(arg));
                if (HasThreadBail())
                {
                    return Type{};
                }
            }
            return MakeTuple(program, k_S->second->m_GenericUnit, std::move(concrete), k_S->second->m_Span);
        }
        structure = k_S->second->m_InstanceOf;
        args = &k_S->second->m_InstanceArgs;
    }
    else if (const auto k_E = program.m_Enumerations->find(parametric.m_Name); k_E != program.m_Enumerations->end())
    {
        enumeration = k_E->second->m_InstanceOf;
        args = &k_E->second->m_InstanceArgs;
    }
    if (!args || (!structure && !enumeration))
    {
        return parametric;
    }
    std::vector<Type> concrete;
    for (const auto& arg : *args)
    {
        concrete.push_back(k_Argument(arg));
        if (HasThreadBail())
        {
            return Type{};
        }
    }
    return InstantiateType(program, structure, enumeration, std::move(concrete));
}
// RF1.d (D1027): a generic body's `transmute<U>(v)` / `bitcast<U>(v)` with a
// type-parameter side, checked per instance once both sides are concrete: why
// the instance is refused (E0831 sizes differ, E0832 bitcast of a non-Plain
// type), or empty.
auto ByteCastInstanceError(const Program& program, const std::string& name, const Type& from, const Type& to)
    -> std::string
{
    const std::string k_Spelled = "memory::" + name;
    if (name == "bitcast")
    {
        for (const Type* t : {&from, &to})
        {
            if (!PlainType(program, *t))
            {
                return k_Spelled + " needs a Plain type; this generic instance makes it `" +
                       DisplayDiagnosticType(program, *t) + "`";
            }
        }
    }
    Lowering::IrTypes types;
    std::set<std::string> open;
    const auto k_A = CheckedIrShape(types, program, from, open);
    open.clear();
    const auto k_B = CheckedIrShape(types, program, to, open);
    const auto k_Size = [&](const std::optional<Lowering::IrType>& t)
    {
        return t ? std::to_string(types.alloc_size(*t)) + " bytes" : std::string("not sized");
    };
    if (!k_A || !k_B || types.alloc_size(*k_A) != types.alloc_size(*k_B))
    {
        return k_Spelled + " needs equal sizes; this generic instance makes `" + DisplayDiagnosticType(program, from) +
               "` " + k_Size(k_A) + " and `" + DisplayDiagnosticType(program, to) + "` " + k_Size(k_B);
    }
    return {};
}
// H4.2: why `type` is an `Atomic<T>` instance whose T has no lock-free atomic
// (E0860), or empty. A generic clone's `Atomic<T>` is made by substitution with
// no use site, so the clone pass checks it.
auto AtomicInstanceLockFree(const Program& program, const Type& type) -> std::string
{
    if (type.m_Form != Type::Form::Named)
    {
        return {};
    }
    const auto k_Found = program.m_Structures->find(type.m_Name.Str());
    if (k_Found == program.m_Structures->end())
    {
        return {};
    }
    const Structure* atomic = k_Found->second;
    if (!program.IsLangItem(LangItem::Atomic, atomic) || atomic->m_InstanceArgs.size() != 1)
    {
        return {};
    }
    return AtomicLockFree(program, atomic->m_InstanceArgs[0]);
}

} // namespace Agni
