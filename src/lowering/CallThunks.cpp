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
auto MangleThunk(const Callee& target, std::string_view prefix) -> std::string
{
    constexpr std::string_view k_Hex = "0123456789ABCDEF";
    std::string name(prefix);
    const auto k_Encode = [&](std::string_view text)
    {
        for (const char k_Character : text)
        {
            const auto k_Byte = static_cast<unsigned char>(k_Character);
            if (std::isalnum(k_Byte))
            {
                name += k_Character;
            }
            else
            {
                name += '_';
                name += k_Hex[k_Byte >> 4U];
                name += k_Hex[k_Byte & 0x0FU];
            }
        }
    };
    const auto k_MangleType = [&](const class IrType& type)
    {
        name += '$';
        k_Encode(type.Text());
    };
    const auto k_MangleAttributes = [&](const Attributes& a)
    {
        if (a.Empty())
        {
            name += "$0";
            return;
        }
        name += "$1";
        name += std::to_string(a.m_Kinds.size());
        for (const Attribute k_Kind : a.m_Kinds)
        {
            name += '$';
            name += std::to_string(static_cast<unsigned>(k_Kind));
        }
        name += '$';
        name += std::to_string(a.m_Strings.size());
        for (const auto& entry : a.m_Strings)
        {
            name += '$';
            k_Encode(entry.first);
            name += '$';
            k_Encode(entry.second);
        }
        if (a.m_Byval)
        {
            name += "$b";
            k_Encode(a.m_Byval.Text());
            name += '$';
            name += std::to_string(a.m_ByvalAlign);
        }
        else
        {
            name += "$n";
        }
        name += '$';
        name += std::to_string(a.m_StackAlign);
        name += '$';
        name += std::to_string(a.m_Align);
        name += '$';
        name += std::to_string(a.m_Dereferenceable);
    };
    k_MangleType(target.m_Result);
    k_MangleAttributes(target.m_ResultAttributes);
    if (target.m_Sret)
    {
        name += "$s";
        k_Encode(target.m_Sret.Text());
    }
    else
    {
        name += "$n";
    }
    k_MangleAttributes(target.m_SretAttributes);
    name += '$';
    name += std::to_string(target.m_CallConv);
    if (target.m_Variadic)
    {
        name += "$v1$";
        name += std::to_string(target.m_Fixed);
    }
    else
    {
        name += "$v0";
    }
    name += '$';
    name += std::to_string(target.m_Params.size());
    const Attributes k_EmptyAttributes{};
    for (size_t i = 0; i < target.m_Params.size(); ++i)
    {
        k_MangleType(target.m_Params[i]);
        if (i < target.m_Pointees.size() && target.m_Pointees[i])
        {
            name += "$p";
            k_Encode(target.m_Pointees[i].Text());
        }
        else
        {
            name += "$n";
        }
        k_MangleAttributes(i < target.m_ParamAttributes.size() ? target.m_ParamAttributes[i] : k_EmptyAttributes);
    }
    return name;
}

[[nodiscard]]
auto WithEnvironment(const Callee& target, const std::string& name, const IrTypes& types) -> Callee
{
    Callee thunk = target;
    thunk.m_Name = name;
    thunk.m_Symbol.clear(); // its own symbol, never the target's
    thunk.m_Params.insert(thunk.m_Params.begin(), types.Ptr());
    thunk.m_Pointees.insert(thunk.m_Pointees.begin(), IrType());
    thunk.m_ParamAttributes.insert(thunk.m_ParamAttributes.begin(), Attributes{});
    thunk.m_Foreign = false;
    return thunk;
}

// The environment is a separate leading argument. A closure signature
// already includes it, so its user arguments keep their original indices.
[[nodiscard]]
auto ThunkParameters(const Callee& signature, size_t first) -> std::vector<Parameter>
{
    std::vector<Parameter> parameters{{{}, "%env"}};
    for (size_t i = first; i < signature.m_Params.size(); ++i)
    {
        parameters.push_back({{}, "%a" + std::to_string(i)});
    }
    return parameters;
}

void AppendArguments(FunctionBuilder& fn, const IrTypes& types, const Callee& signature, size_t first,
                     std::vector<Arg>& arguments)
{
    for (size_t i = first; i < signature.m_Params.size(); ++i)
    {
        const auto k_Name = "%a" + std::to_string(i);
        if (signature.m_Pointees[i])
        {
            arguments.emplace_back(fn.ParamAddr(k_Name, signature.m_Pointees[i]), types);
        }
        else
        {
            arguments.emplace_back(fn.Argument(k_Name));
        }
    }
}
} // namespace

auto Backend::GetPointerThunk(const Type& pointer) -> std::string
{
    const auto k_Target = Signature(PointerShape(pointer, "fnptr"));
    const std::string k_Name = MangleThunk(k_Target, "agni_fnthunk$");
    if (m_FnThunks.insert(k_Name).second)
    {
        m_Module.Declare(WithEnvironment(k_Target, k_Name, m_Types));
        m_FnThunkQueue.emplace_back(k_Name, k_Target);
    }
    return k_Name;
}

void Backend::EmitPointerThunk(const std::string& name, const Callee& target)
{
    const auto k_Parameters = ThunkParameters(target, 0);
    m_Fn.Define(m_Cgu.m_WholeProgram ? "internal" : "linkonce_odr hidden", m_Module.LookupCallee(name), k_Parameters,
                {});
    if (Debug())
    {
        m_Sink.DebugArtificial(name);
    }
    const auto k_Pointer = m_Fn.Load(m_Fn.ParamAddr("%env", m_Types.Ptr()));
    std::vector<Arg> arguments;
    AppendArguments(m_Fn, m_Types, target, 0, arguments);
    if (target.m_Sret)
    {
        const auto k_Dest = m_Fn.ParamAddr("%ret", target.m_Sret);
        m_Fn.CallIndirect(target, k_Pointer, arguments, &k_Dest);
        m_Fn.Ret();
    }
    else if (const auto k_Result = m_Fn.CallIndirect(target, k_Pointer, arguments))
    {
        m_Fn.Ret(*k_Result);
    }
    else
    {
        m_Fn.Ret();
    }
    CloseFunction();
}

auto Backend::GetOnceThunk(const Type& env, const std::string& closure) -> std::string
{
    if (closure == "$refonce_own0" || closure == "$refonce_own1")
    {
        const Callee k_Target = Signature(PointerShape(env, "refonce_own"));
        const std::string k_Name =
            MangleThunk(k_Target, closure == "$refonce_own1" ? "agni_refonce_own1$" : "agni_refonce_own0$");
        if (m_OnceThunks.insert(k_Name).second)
        {
            m_Module.Declare(WithEnvironment(k_Target, k_Name, m_Types));
            m_OnceThunkQueue.push_back({k_Name, closure, env});
        }
        return k_Name;
    }
    if (env.FnPointer())
    {
        const Callee k_Target =
            closure.empty() ? Signature(PointerShape(env, "fnptr")) : m_Module.LookupCallee(closure);
        const std::string k_Name =
            closure.empty() ? MangleThunk(k_Target, "agni_fnptrowner$") : ("agni_fnstatic$" + closure);
        if (m_OnceThunks.insert(k_Name).second)
        {
            m_Module.Declare(WithEnvironment(k_Target, k_Name, m_Types));
            m_OnceThunkQueue.push_back({k_Name, closure, env});
        }
        return k_Name;
    }
    const bool k_RefOnce = closure.starts_with("$refonce$");
    const std::string& realClosure = k_RefOnce ? closure.substr(9) : closure;
    std::string name = (k_RefOnce ? "agni_refoncethunk$" : "agni_oncethunk$") + realClosure;
    if (m_OnceThunks.insert(name).second)
    {
        // The env leads the closure fn's IR parameters: a pointer (Fn / FnMut), or the env
        // by value (body-FnOnce: one Scalar / Indirect parameter or its Direct leaves).
        Callee thunk = m_Module.LookupCallee(realClosure);
        size_t lead = 1;
        const auto k_Found = m_Program.m_Structures->find(env.m_Name.Str());
        if (k_Found != m_Program.m_Structures->end() && k_Found->second->m_ClosureOnce &&
            ClassifyPassing(env) == Passing::Direct)
        {
            lead = m_Types.Leaves(Ir(env)).size();
        }
        thunk.m_Name = name;
        thunk.m_Symbol.clear(); // its own symbol, never the copied closure's `.copy` (G0.3 A3)
        const auto k_DropLead = [&](auto& list)
        {
            list.erase(list.begin(), std::next(list.begin(), static_cast<std::ptrdiff_t>(std::min(lead, list.size()))));
        };
        k_DropLead(thunk.m_Params);
        k_DropLead(thunk.m_Pointees);
        k_DropLead(thunk.m_ParamAttributes);
        thunk.m_Params.insert(thunk.m_Params.begin(), m_Types.Ptr());
        thunk.m_Pointees.insert(thunk.m_Pointees.begin(), IrType());
        thunk.m_ParamAttributes.insert(thunk.m_ParamAttributes.begin(), Attributes{});
        thunk.m_Foreign = false;
        m_Module.Declare(thunk);
        if (env.NeedsCleanup())
        {
            DropName(env); // queued before the drop glue loop ends
        }
        m_OnceThunkQueue.push_back({name, closure, env});
    }
    return name;
}

void Backend::EmitOnceThunk(const OnceThunk& thunk)
{
    if (thunk.m_Closure == "$refonce_own0" || thunk.m_Closure == "$refonce_own1")
    {
        const bool k_OnceOwned = thunk.m_Closure == "$refonce_own1";
        const Callee k_Target = Signature(PointerShape(thunk.m_Env, "refonce_own"));
        const Callee k_Indirect = WithEnvironment(k_Target, thunk.m_Name, m_Types);
        const auto k_Parameters = ThunkParameters(k_Target, 0);
        m_Fn.Define(m_Cgu.m_WholeProgram ? "internal" : "linkonce_odr hidden", k_Indirect, k_Parameters, {});
        if (Debug())
        {
            m_Sink.DebugArtificial(thunk.m_Name);
        }
        const IrType k_WrapperType = m_Types.Literal({m_Types.Ptr(), m_Types.Ptr()}, false);
        const Addr k_Wrapper = m_Fn.ParamAddr("%env", k_WrapperType);
        const Value k_BoxSlot = m_Fn.Load(m_Fn.Field(k_Wrapper, 0));
        const Value k_FlagPtr = m_Fn.Load(m_Fn.Field(k_Wrapper, 1));
        const auto k_ClearFlag = Label();
        const auto k_CallBlock = Label();
        m_Fn.Br(m_Fn.Icmp(Pred::Ne, k_FlagPtr, m_Fn.NullPointer()), k_ClearFlag, k_CallBlock);
        Begin(k_ClearFlag);
        m_Fn.Store(m_Fn.Boolean(false), Addr{k_FlagPtr.m_Ref, m_Types.I1(), k_FlagPtr.m_Ref});
        Jump(k_CallBlock);
        Begin(k_CallBlock);
        const Value k_BoxFat = m_Fn.Load(Addr{k_BoxSlot.m_Ref, m_Types.FatPtrType(), k_BoxSlot.m_Ref});
        const Value k_BoxData = m_Fn.Extract(k_BoxFat, 0);
        const Value k_BoxVtable = m_Fn.Extract(k_BoxFat, 1);
        const Value k_Slot0 = VtableSlot(k_BoxVtable, 4, 0);
        std::vector<Arg> arguments{Arg(k_BoxData)};
        AppendArguments(m_Fn, m_Types, k_Target, 0, arguments);
        std::optional<Value> result;
        if (k_Target.m_Sret)
        {
            const auto k_Dest = m_Fn.ParamAddr("%ret", k_Target.m_Sret);
            m_Fn.CallIndirect(k_Indirect, k_Slot0, arguments, &k_Dest);
        }
        else
        {
            result = m_Fn.CallIndirect(k_Indirect, k_Slot0, arguments);
        }
        ReleaseOwnedClosure(k_BoxFat, !k_OnceOwned);
        if (result)
        {
            m_Fn.Ret(*result);
        }
        else
        {
            m_Fn.Ret();
        }
        CloseFunction();
        return;
    }
    if (thunk.m_Env.FnPointer())
    {
        const Callee k_Target = thunk.m_Closure.empty() ? Signature(PointerShape(thunk.m_Env, "fnptr"))
                                                        : m_Module.LookupCallee(thunk.m_Closure);
        const Callee& own = m_Module.LookupCallee(thunk.m_Name);
        const auto k_Parameters = ThunkParameters(k_Target, 0);
        m_Fn.Define(m_Cgu.m_WholeProgram ? "internal" : "linkonce_odr hidden", own, k_Parameters, {});
        if (Debug())
        {
            m_Sink.DebugArtificial(thunk.m_Name);
        }
        std::vector<Arg> arguments;
        AppendArguments(m_Fn, m_Types, k_Target, 0, arguments);
        const auto k_Finish = [&](const std::optional<Value>& result)
        {
            if (result)
            {
                m_Fn.Ret(*result);
            }
            else
            {
                m_Fn.Ret();
            }
        };
        if (thunk.m_Closure.empty())
        {
            const auto k_Pointer = m_Fn.Argument("%env");
            if (k_Target.m_Sret)
            {
                const auto k_Dest = m_Fn.ParamAddr("%ret", k_Target.m_Sret);
                m_Fn.CallIndirect(k_Target, k_Pointer, arguments, &k_Dest);
                m_Fn.Ret();
            }
            else
            {
                k_Finish(m_Fn.CallIndirect(k_Target, k_Pointer, arguments));
            }
        }
        else if (k_Target.m_Sret)
        {
            const auto k_Dest = m_Fn.ParamAddr("%ret", k_Target.m_Sret);
            m_Fn.Call(k_Target, arguments, &k_Dest);
            m_Fn.Ret();
        }
        else
        {
            k_Finish(m_Fn.Call(k_Target, arguments));
        }
        CloseFunction();
        return;
    }
    const bool k_RefOnce = thunk.m_Closure.starts_with("$refonce$");
    const std::string& realClosure = k_RefOnce ? thunk.m_Closure.substr(9) : thunk.m_Closure;
    const Callee k_Target = m_Module.LookupCallee(realClosure);
    const Callee& own = m_Module.LookupCallee(thunk.m_Name);
    const auto k_Parameters = ThunkParameters(own, 1);
    m_Fn.Define(m_Cgu.m_WholeProgram ? "internal" : "linkonce_odr hidden", own, k_Parameters, {});
    if (Debug())
    {
        m_Sink.DebugArtificial(thunk.m_Name);
    }
    Value pointer = m_Fn.Argument("%env");
    if (k_RefOnce)
    {
        const IrType k_WrapperType = m_Types.Literal({m_Types.Ptr(), m_Types.Ptr()}, false);
        const Addr k_Wrapper{pointer.m_Ref, k_WrapperType, pointer.m_Ref};
        pointer = m_Fn.Load(m_Fn.Field(k_Wrapper, 0));
        const Value k_FlagPtr = m_Fn.Load(m_Fn.Field(k_Wrapper, 1));
        const auto k_ClearFlag = Label();
        const auto k_CallBlock = Label();
        m_Fn.Br(m_Fn.Icmp(Pred::Ne, k_FlagPtr, m_Fn.NullPointer()), k_ClearFlag, k_CallBlock);
        Begin(k_ClearFlag);
        m_Fn.Store(m_Fn.Boolean(false), Addr{k_FlagPtr.m_Ref, m_Types.I1(), k_FlagPtr.m_Ref});
        Jump(k_CallBlock);
        Begin(k_CallBlock);
    }
    const Addr k_Env{pointer.m_Ref, Ir(thunk.m_Env), pointer.m_Ref}; // the box or caller slot holding the env
    const auto k_Found = m_Program.m_Structures->find(thunk.m_Env.m_Name.Str());
    const bool k_Once = k_Found != m_Program.m_Structures->end() && k_Found->second->m_ClosureOnce;
    std::vector<Arg> arguments;
    if (!k_Once)
    {
        arguments.emplace_back(pointer);
    }
    else if (const auto k_How = ClassifyPassing(thunk.m_Env); k_How == Passing::Direct)
    {
        for (const auto& leaf : m_Fn.LoadLeaves(k_Env))
        {
            arguments.emplace_back(leaf.m_Type == m_Types.I1() ? WidenBool(leaf) : leaf);
        }
    }
    else if (k_How == Passing::Indirect)
    {
        // The callee owns its by-value copy: the box itself serves (freed after, not dropped).
        arguments.emplace_back(k_Env, m_Types);
    }
    else
    {
        arguments.emplace_back(m_Fn.Load(k_Env));
    }
    AppendArguments(m_Fn, m_Types, own, 1, arguments);
    std::optional<Value> result;
    if (k_Target.m_Sret)
    {
        const auto k_Dest = m_Fn.ParamAddr("%ret", k_Target.m_Sret);
        m_Fn.Call(k_Target, arguments, &k_Dest);
    }
    else
    {
        result = m_Fn.Call(k_Target, arguments);
    }
    if (!k_Once && thunk.m_Env.NeedsCleanup())
    {
        DropAt(thunk.m_Env, k_Env);
    }
    if (result)
    {
        m_Fn.Ret(*result);
    }
    else
    {
        m_Fn.Ret();
    }
    CloseFunction();
}
} // namespace Agni::Lowering
