#include "sema/instance_types.h"

#include <cstddef>
#include <functional>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "diagnostics/stop.h"
#include "ir/builder.h"
#include "ir/checked_shape.h"
#include "language/lang_items.h"
#include "model/declarations.h"
#include "model/display.h"
#include "model/program.h"
#include "model/type.h"
#include "model/unit.h"
#include "sema/body/worker_context.h"
#include "sema/generics/plain_bounds.h"
#include "sema/types/construction.h"
#include "source/span.h"

namespace crux
{

// R8.1: a generic instance's clone forms `T fails E` shapes nothing spelled
// (`JoinHandle<bool> fails i32` from `R fails i32`); lowering matches on them,
// so make the enum on demand.
Type instance_result_shape(Program& program, size_t unit, const Type& result)
{
    const bool existed = program.enumerations && program.enumerations->contains(result.name);
    Type out = ResolveResultShape(program, *program.units[unit], result, Span{});
    if (!existed && program.enumerations)
    {
        if (auto found = program.enumerations->find(out.name); found != program.enumerations->end())
        {
            found->second->post_check_only = true;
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
        while (inner->form == Type::Optional || inner->form == Type::Array)
        {
            inner = inner->element.get();
        }
        if (inner->form == Type::Result && !program.enumerations->contains(inner->name))
        {
            if (program.navigating)
            {
                RecordThreadPoisoned();
                return mapped;
            }
            const auto* unit = ActiveCheckingUnit(program);
            ResolveResultShape(program, unit ? *unit : *program.units.front(), *inner, {});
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
    if (auto s = program.structures->find(parametric.name); s != program.structures->end())
    {
        if (s->second->tuple)
        {
            std::vector<Type> concrete;
            concrete.reserve(s->second->instance_args.size());
            for (const auto& arg : s->second->instance_args)
            {
                concrete.push_back(argument(arg));
                if (HasThreadBail())
                {
                    return Type{};
                }
            }
            return MakeTuple(program, s->second->generic_unit, std::move(concrete), s->second->span);
        }
        structure = s->second->instance_of;
        args = &s->second->instance_args;
    }
    else if (auto e = program.enumerations->find(parametric.name); e != program.enumerations->end())
    {
        enumeration = e->second->instance_of;
        args = &e->second->instance_args;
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
                       display_diagnostic_type(program, *t) + "`";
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
        return spelled + " needs equal sizes; this generic instance makes `" + display_diagnostic_type(program, from) +
               "` " + size(a) + " and `" + display_diagnostic_type(program, to) + "` " + size(b);
    }
    return {};
}
// H4.2: why `type` is an `Atomic<T>` instance whose T has no lock-free atomic
// (E0860), or empty. A generic clone's `Atomic<T>` is made by substitution with
// no use site, so the clone pass checks it.
std::string atomic_instance_lock_free(const Program& program, const Type& type)
{
    if (type.form != Type::Named)
    {
        return {};
    }
    const auto found = program.structures->find(type.name.str());
    if (found == program.structures->end())
    {
        return {};
    }
    const Structure* atomic = found->second;
    if (!program.is_lang_item(LangItem::Atomic, atomic) || atomic->instance_args.size() != 1)
    {
        return {};
    }
    return AtomicLockFree(program, atomic->instance_args[0]);
}

} // namespace crux
