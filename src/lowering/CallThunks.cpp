#include "lowering/Backend.hpp"
#include <algorithm>
#include <cctype>
#include <cstddef>
#include <iterator>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>
#include "ir/Builder.hpp"
#include "ir/Sink.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "partition/Partition.hpp"

namespace Agni::Lowering
{
namespace
{
[[nodiscard]]
auto PointerShape(const Type& pointer, std::string_view linkName) -> Function
{
    Function shape;
    shape.m_Result = *pointer.m_Element;
    for (const auto& param : *pointer.m_Params)
    {
        Agni::Parameter p{};
        p.m_Type = param;
        shape.m_Parameters.push_back(std::move(p));
    }
    shape.m_LinkName = std::string(linkName);
    return shape;
}

[[nodiscard]]
auto MangleThunk(const Callee& target, std::string_view prefix, const IrTypes& types) -> std::string
{
    std::string name(prefix);
    name += target.result.text();
    const auto k_Mangle = [&](const IrType& type)
    {
        name += '$';
        for (const char k_Character : type.text())
        {
            name += std::isalnum(static_cast<unsigned char>(k_Character)) ? k_Character : '_';
        }
    };
    const auto k_Attributes = [&](const Attributes& a)
    {
        if (!a.empty())
        {
            name += '$' + attributes_text(a);
        }
    };
    k_Mangle(target.sret ? target.sret : types.void_type());
    k_Attributes(target.result_attributes);
    for (size_t i = 0; i < target.params.size(); ++i)
    {
        k_Mangle(target.params[i]);
        if (target.pointees[i])
        {
            k_Mangle(target.pointees[i]);
        }
        if (i < target.param_attributes.size())
        {
            k_Attributes(target.param_attributes[i]);
        }
    }
    for (char& c : name)
    {
        c = std::isalnum(static_cast<unsigned char>(c)) || c == '$' ? c : '_';
    }
    return name;
}

[[nodiscard]]
auto WithEnvironment(const Callee& target, const std::string& name, const IrTypes& types) -> Callee
{
    Callee thunk = target;
    thunk.name = name;
    thunk.symbol.clear(); // its own symbol, never the target's
    thunk.params.insert(thunk.params.begin(), types.ptr());
    thunk.pointees.insert(thunk.pointees.begin(), IrType());
    thunk.param_attributes.insert(thunk.param_attributes.begin(), Attributes{});
    thunk.foreign = false;
    return thunk;
}

// The environment is a separate leading argument. A closure signature
// already includes it, so its user arguments keep their original indices.
[[nodiscard]]
auto ThunkParameters(const Callee& signature, size_t first) -> std::vector<Parameter>
{
    std::vector<Parameter> parameters{{{}, "%env"}};
    for (size_t i = first; i < signature.params.size(); ++i)
    {
        parameters.push_back({{}, "%a" + std::to_string(i)});
    }
    return parameters;
}

void AppendArguments(FunctionBuilder& fn, IrTypes& types, const Callee& signature, size_t first,
                     std::vector<Arg>& arguments)
{
    for (size_t i = first; i < signature.params.size(); ++i)
    {
        const auto k_Name = "%a" + std::to_string(i);
        if (signature.pointees[i])
        {
            arguments.emplace_back(fn.parameter(k_Name, signature.pointees[i]), types);
        }
        else
        {
            arguments.emplace_back(fn.argument(k_Name));
        }
    }
}
} // namespace

auto Backend::GetPointerThunk(const Type& pointer) -> std::string
{
    auto target = signature(PointerShape(pointer, "fnptr"));
    const std::string k_Name = MangleThunk(target, "crux_fnthunk$", types);
    if (fn_thunks.insert(k_Name).second)
    {
        module.declare(WithEnvironment(target, k_Name, types));
        fn_thunk_queue.emplace_back(k_Name, target);
    }
    return k_Name;
}

void Backend::EmitPointerThunk(const std::string& name, const Callee& target)
{
    const auto k_Parameters = ThunkParameters(target, 0);
    fn.define(cgu.whole_program ? "internal" : "linkonce_odr hidden", module.callee(name), k_Parameters, {});
    if (debug())
    {
        sink.debug_artificial(name);
    }
    const auto k_Pointer = fn.load(fn.parameter("%env", types.ptr()));
    std::vector<Arg> arguments;
    AppendArguments(fn, types, target, 0, arguments);
    if (target.sret)
    {
        const auto k_Dest = fn.parameter("%ret", target.sret);
        fn.call_indirect(target, k_Pointer, arguments, &k_Dest);
        fn.ret();
    }
    else if (const auto k_Result = fn.call_indirect(target, k_Pointer, arguments))
    {
        fn.ret(*k_Result);
    }
    else
    {
        fn.ret();
    }
    close_function();
}

auto Backend::GetOnceThunk(const Type& env, const std::string& closure) -> std::string
{
    if (closure == "$refonce_own0" || closure == "$refonce_own1")
    {
        const Callee k_Target = signature(PointerShape(env, "refonce_own"));
        const std::string k_Name =
            MangleThunk(k_Target, closure == "$refonce_own1" ? "crux_refonce_own1$" : "crux_refonce_own0$", types);
        if (once_thunks.insert(k_Name).second)
        {
            module.declare(WithEnvironment(k_Target, k_Name, types));
            once_thunk_queue.push_back({k_Name, closure, env});
        }
        return k_Name;
    }
    if (env.FnPointer())
    {
        const Callee k_Target = closure.empty() ? signature(PointerShape(env, "fnptr")) : module.callee(closure);
        const std::string k_Name =
            closure.empty() ? MangleThunk(k_Target, "crux_fnptrowner$", types) : ("crux_fnstatic$" + closure);
        if (once_thunks.insert(k_Name).second)
        {
            module.declare(WithEnvironment(k_Target, k_Name, types));
            once_thunk_queue.push_back({k_Name, closure, env});
        }
        return k_Name;
    }
    const bool k_RefOnce = closure.starts_with("$refonce$");
    const std::string& realClosure = k_RefOnce ? closure.substr(9) : closure;
    std::string name = (k_RefOnce ? "crux_refoncethunk$" : "crux_oncethunk$") + realClosure;
    if (once_thunks.insert(name).second)
    {
        // The env leads the closure fn's IR parameters: a pointer (Fn / FnMut), or the env
        // by value (body-FnOnce: one Scalar / Indirect parameter or its Direct leaves).
        Callee thunk = module.callee(realClosure);
        size_t lead = 1;
        const auto k_Found = program.m_Structures->find(env.m_Name.Str());
        if (k_Found != program.m_Structures->end() && k_Found->second->m_ClosureOnce && passing(env) == Passing::Direct)
        {
            lead = types.leaves(ir(env)).size();
        }
        thunk.name = name;
        thunk.symbol.clear(); // its own symbol, never the copied closure's `.copy` (G0.3 A3)
        const auto k_DropLead = [&](auto& list)
        {
            list.erase(list.begin(), std::next(list.begin(), static_cast<std::ptrdiff_t>(std::min(lead, list.size()))));
        };
        k_DropLead(thunk.params);
        k_DropLead(thunk.pointees);
        k_DropLead(thunk.param_attributes);
        thunk.params.insert(thunk.params.begin(), types.ptr());
        thunk.pointees.insert(thunk.pointees.begin(), IrType());
        thunk.param_attributes.insert(thunk.param_attributes.begin(), Attributes{});
        thunk.foreign = false;
        module.declare(thunk);
        if (env.NeedsCleanup())
        {
            drop_name(env); // queued before the drop glue loop ends
        }
        once_thunk_queue.push_back({name, closure, env});
    }
    return name;
}

void Backend::EmitOnceThunk(const OnceThunk& thunk)
{
    if (thunk.closure == "$refonce_own0" || thunk.closure == "$refonce_own1")
    {
        const bool k_OnceOwned = thunk.closure == "$refonce_own1";
        const Callee k_Target = signature(PointerShape(thunk.env, "refonce_own"));
        const Callee k_Indirect = WithEnvironment(k_Target, thunk.name, types);
        const auto k_Parameters = ThunkParameters(k_Target, 0);
        fn.define(cgu.whole_program ? "internal" : "linkonce_odr hidden", k_Indirect, k_Parameters, {});
        if (debug())
        {
            sink.debug_artificial(thunk.name);
        }
        const IrType k_WrapperType = types.literal({types.ptr(), types.ptr()}, false);
        const Addr k_Wrapper = fn.parameter("%env", k_WrapperType);
        const Value k_BoxSlot = fn.load(fn.field(k_Wrapper, 0));
        const Value k_FlagPtr = fn.load(fn.field(k_Wrapper, 1));
        auto clearFlag = label();
        auto callBlock = label();
        fn.br(fn.icmp(Pred::Ne, k_FlagPtr, fn.null_pointer()), clearFlag, callBlock);
        begin(clearFlag);
        fn.store(fn.boolean(false), Addr{k_FlagPtr.ref, types.i1(), k_FlagPtr.ref});
        jump(callBlock);
        begin(callBlock);
        const Value k_BoxFat = fn.load(Addr{k_BoxSlot.ref, types.fat_ptr_type(), k_BoxSlot.ref});
        const Value k_BoxData = fn.extract(k_BoxFat, 0);
        const Value k_BoxVtable = fn.extract(k_BoxFat, 1);
        const Value k_Slot0 = vtable_slot(k_BoxVtable, 4, 0);
        std::vector<Arg> arguments{Arg(k_BoxData)};
        AppendArguments(fn, types, k_Target, 0, arguments);
        std::optional<Value> result;
        if (k_Target.sret)
        {
            const auto k_Dest = fn.parameter("%ret", k_Target.sret);
            fn.call_indirect(k_Indirect, k_Slot0, arguments, &k_Dest);
        }
        else
        {
            result = fn.call_indirect(k_Indirect, k_Slot0, arguments);
        }
        release_owned_closure(k_BoxFat, !k_OnceOwned);
        if (result)
        {
            fn.ret(*result);
        }
        else
        {
            fn.ret();
        }
        close_function();
        return;
    }
    if (thunk.env.FnPointer())
    {
        const Callee k_Target =
            thunk.closure.empty() ? signature(PointerShape(thunk.env, "fnptr")) : module.callee(thunk.closure);
        const Callee& own = module.callee(thunk.name);
        const auto k_Parameters = ThunkParameters(k_Target, 0);
        fn.define(cgu.whole_program ? "internal" : "linkonce_odr hidden", own, k_Parameters, {});
        if (debug())
        {
            sink.debug_artificial(thunk.name);
        }
        std::vector<Arg> arguments;
        AppendArguments(fn, types, k_Target, 0, arguments);
        const auto k_Finish = [&](const std::optional<Value>& result)
        {
            if (result)
            {
                fn.ret(*result);
            }
            else
            {
                fn.ret();
            }
        };
        if (thunk.closure.empty())
        {
            const auto k_Pointer = fn.argument("%env");
            if (k_Target.sret)
            {
                const auto k_Dest = fn.parameter("%ret", k_Target.sret);
                fn.call_indirect(k_Target, k_Pointer, arguments, &k_Dest);
                fn.ret();
            }
            else
            {
                k_Finish(fn.call_indirect(k_Target, k_Pointer, arguments));
            }
        }
        else if (k_Target.sret)
        {
            const auto k_Dest = fn.parameter("%ret", k_Target.sret);
            fn.call(k_Target, arguments, &k_Dest);
            fn.ret();
        }
        else
        {
            k_Finish(fn.call(k_Target, arguments));
        }
        close_function();
        return;
    }
    const bool k_RefOnce = thunk.closure.starts_with("$refonce$");
    const std::string& realClosure = k_RefOnce ? thunk.closure.substr(9) : thunk.closure;
    const Callee k_Target = module.callee(realClosure);
    const Callee& own = module.callee(thunk.name);
    const auto k_Parameters = ThunkParameters(own, 1);
    fn.define(cgu.whole_program ? "internal" : "linkonce_odr hidden", own, k_Parameters, {});
    if (debug())
    {
        sink.debug_artificial(thunk.name);
    }
    Value pointer = fn.argument("%env");
    if (k_RefOnce)
    {
        const IrType k_WrapperType = types.literal({types.ptr(), types.ptr()}, false);
        const Addr k_Wrapper{pointer.ref, k_WrapperType, pointer.ref};
        pointer = fn.load(fn.field(k_Wrapper, 0));
        const Value k_FlagPtr = fn.load(fn.field(k_Wrapper, 1));
        auto clearFlag = label();
        auto callBlock = label();
        fn.br(fn.icmp(Pred::Ne, k_FlagPtr, fn.null_pointer()), clearFlag, callBlock);
        begin(clearFlag);
        fn.store(fn.boolean(false), Addr{k_FlagPtr.ref, types.i1(), k_FlagPtr.ref});
        jump(callBlock);
        begin(callBlock);
    }
    const Addr k_Env{pointer.ref, ir(thunk.env), pointer.ref}; // the box or caller slot holding the env
    const auto k_Found = program.m_Structures->find(thunk.env.m_Name.Str());
    const bool k_Once = k_Found != program.m_Structures->end() && k_Found->second->m_ClosureOnce;
    std::vector<Arg> arguments;
    if (!k_Once)
    {
        arguments.emplace_back(pointer);
    }
    else if (const auto k_How = passing(thunk.env); k_How == Passing::Direct)
    {
        for (auto& leaf : fn.load_leaves(k_Env))
        {
            arguments.emplace_back(leaf.type == types.i1() ? widen_bool(leaf) : leaf);
        }
    }
    else if (k_How == Passing::Indirect)
    {
        // The callee owns its by-value copy: the box itself serves (freed after, not dropped).
        arguments.emplace_back(k_Env, types);
    }
    else
    {
        arguments.emplace_back(fn.load(k_Env));
    }
    AppendArguments(fn, types, own, 1, arguments);
    std::optional<Value> result;
    if (k_Target.sret)
    {
        const auto k_Dest = fn.parameter("%ret", k_Target.sret);
        fn.call(k_Target, arguments, &k_Dest);
    }
    else
    {
        result = fn.call(k_Target, arguments);
    }
    if (!k_Once && thunk.env.NeedsCleanup())
    {
        drop_at(thunk.env, k_Env);
    }
    if (result)
    {
        fn.ret(*result);
    }
    else
    {
        fn.ret();
    }
    close_function();
}
} // namespace Agni::Lowering
