#include "sema/InstanceTypes.hpp"

#include <cstddef>
#include <functional>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "ir/builder.h"
#include "ir/checked_shape.h"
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
Type instance_result_shape(Program& program, size_t unit, const Type& result)
{
    const bool existed = program.m_Enumerations && program.m_Enumerations->contains(result.m_Name);
    Type out = ResolveResultShape(program, *program.m_Units[unit], result, Span{});
    if (!existed && program.m_Enumerations)
    {
        if (auto found = program.m_Enumerations->find(out.m_Name); found != program.m_Enumerations->end())
        {
            found->second->m_PostCheckOnly = true;
        }
    }
    return out;
}
// R4c c5 (D473): a generic fn instance's clone maps a parametric shape
// (`Pair<T, u8>`) to the concrete instance for its substituted arguments, made
// on demand after checking.
Type operation_instance_type(Program& program, const Structure& op, const std::vector<Type>& args)
{
    return InstantiateType(program, &op, nullptr, args);
}
Type substitute_instance_type(Program& program, const Type& parametric,
                              const std::function<Type(const Type&)>& substitute)
{
    // A substitution can form a new Result inside a by-value argument (for
    // example Poll<Result<T?, E>>). Its enclosing instance needs the enum
    // before it can settle its fields, just as a directly spelled Result does.
    const auto argument = [&](const Type& arg)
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
    if (auto s = program.m_Structures->find(parametric.m_Name); s != program.m_Structures->end())
    {
        if (s->second->m_Tuple)
        {
            std::vector<Type> concrete;
            concrete.reserve(s->second->m_InstanceArgs.size());
            for (const auto& arg : s->second->m_InstanceArgs)
            {
                concrete.push_back(argument(arg));
                if (HasThreadBail())
                {
                    return Type{};
                }
            }
            return MakeTuple(program, s->second->m_GenericUnit, std::move(concrete), s->second->m_Span);
        }
        structure = s->second->m_InstanceOf;
        args = &s->second->m_InstanceArgs;
    }
    else if (auto e = program.m_Enumerations->find(parametric.m_Name); e != program.m_Enumerations->end())
    {
        enumeration = e->second->m_InstanceOf;
        args = &e->second->m_InstanceArgs;
    }
    if (!args || (!structure && !enumeration))
    {
        return parametric;
    }
    std::vector<Type> concrete;
    for (const auto& arg : *args)
    {
        concrete.push_back(argument(arg));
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
std::string byte_cast_instance_error(const Program& program, const std::string& name, const Type& from, const Type& to)
{
    const std::string spelled = "memory::" + name;
    if (name == "bitcast")
    {
        for (const Type* t : {&from, &to})
        {
            if (!PlainType(program, *t))
            {
                return spelled + " needs a Plain type; this generic instance makes it `" +
                       DisplayDiagnosticType(program, *t) + "`";
            }
        }
    }
    lowering::IrTypes types;
    std::set<std::string> open;
    const auto a = CheckedIrShape(types, program, from, open);
    open.clear();
    const auto b = CheckedIrShape(types, program, to, open);
    const auto size = [&](const std::optional<lowering::IrType>& t)
    {
        return t ? std::to_string(types.alloc_size(*t)) + " bytes" : std::string("not sized");
    };
    if (!a || !b || types.alloc_size(*a) != types.alloc_size(*b))
    {
        return spelled + " needs equal sizes; this generic instance makes `" + DisplayDiagnosticType(program, from) +
               "` " + size(a) + " and `" + DisplayDiagnosticType(program, to) + "` " + size(b);
    }
    return {};
}
// H4.2: why `type` is an `Atomic<T>` instance whose T has no lock-free atomic
// (E0860), or empty. A generic clone's `Atomic<T>` is made by substitution with
// no use site, so the clone pass checks it.
std::string atomic_instance_lock_free(const Program& program, const Type& type)
{
    if (type.m_Form != Type::Form::Named)
    {
        return {};
    }
    const auto found = program.m_Structures->find(type.m_Name.Str());
    if (found == program.m_Structures->end())
    {
        return {};
    }
    const Structure* atomic = found->second;
    if (!program.IsLangItem(LangItem::Atomic, atomic) || atomic->m_InstanceArgs.size() != 1)
    {
        return {};
    }
    return AtomicLockFree(program, atomic->m_InstanceArgs[0]);
}

} // namespace Agni
