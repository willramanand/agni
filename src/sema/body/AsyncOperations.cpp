#include "sema/body/AsyncOperations.hpp"

#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "CapabilityGraph.hpp"
#include "diagnostics/Recovery.hpp"
#include "language/LangItems.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/GenericParam.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/Traits.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "sema/body/WorkerContext.hpp"
#include "sema/effects/Capture.hpp"
#include "sema/effects/Record.hpp"
#include "sema/types/FrameLayout.hpp"
#include "sema/types/Construction.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"

namespace Agni
{

namespace
{
// R9 step 4: `fn <f>$op.poll(self: &mut Self, cx: &mut task::Context):
// task::Poll<R>`, whose body lowering makes from f's (Function::async_body),
// and the operation's std::task::Operation conformance with `Output = R`, so an
// executor (`block_on`) drives it like a hand-written leaf.
void MakePollMethod(Program& program, Unit& unit, Source& source, Function& f, const Structure& op)
{
    const auto* operation = program.LangInterface(LangItem::Operation);
    const auto* poll = program.LangEnum(LangItem::Poll);
    const auto* context = program.LangStruct(LangItem::Context);
    if (!operation || !poll || !context)
    {
        RecordThreadStop(source, "E0901",
                         "an `async fn` needs std::task in the program (`import "
                         "std::task;`): its "
                         "operation implements std::task::Operation",
                         f.m_Span);
        return;
    }
    auto made = std::make_unique<Function>();
    auto& p = *made;
    p.m_Name = f.m_Name + "$poll";
    p.m_LinkName = "agni_fn_" + op.m_ModuleName + '$' + op.m_Name + ".poll";
    p.m_Span = f.m_Span;
    p.m_PublicSymbol = f.m_PublicSymbol;
    p.m_Receiver = true;
    p.m_MethodType = op.m_Type;
    p.m_AsyncBody = &f;
    Parameter self;
    self.m_Name = "self";
    self.m_Type = Type::Compose(Type::Form::MutableReference, op.m_Type);
    if (!f.m_Generics.empty())
    {
        // R9 s5: a generic async fn's poll is a method of its operation template
        // (owner generics = the fn's), so `op.poll(cx)` on an instance binds them
        // like any template method; Self is the template's instance over its own
        // parameters.
        p.m_Generics = f.m_Generics;
        p.m_OwnerGenerics = f.m_Generics.size();
        std::vector<Type> own;
        own.reserve(f.m_Generics.size());
        for (const auto& g : f.m_Generics)
        {
            own.push_back(g.m_Type);
        }
        const Type k_Instance = InstantiateType(program, &op, nullptr, own);
        if (HasThreadBail())
        {
            return;
        }
        self.m_Type = Type::Compose(Type::Form::MutableReference, k_Instance);
        p.m_MethodType = *self.m_Type.m_Element;
    }
    self.m_Span = f.m_Span;
    self.m_MutableBinding = false;
    Parameter cx;
    cx.m_Name = "cx";
    cx.m_Type = Type::Compose(Type::Form::MutableReference, context->m_Type);
    cx.m_Span = f.m_Span;
    cx.m_MutableBinding = false;
    p.m_Parameters.push_back(std::move(self));
    p.m_Parameters.push_back(std::move(cx));
    p.m_Result = InstantiateType(program, nullptr, poll, {f.m_Result}, &unit, f.m_Span);
    if (HasThreadBail())
    {
        return;
    }
    f.m_AsyncPoll = &p;
    program.m_AsyncPolls.push_back(std::move(made));
    program.m_Conformances.insert({operation, op.m_Type.m_Name.Str()});
    program.m_AssociatedTypes[{operation, op.m_Type.m_Name.Str()}]["Output"] = f.m_Result;
}
} // namespace
// The operation type a call of async fn `f` returns: `<module>.<f>$op`,
// noncopyable, made once per fn (the transform gives it the frame's fields).
auto EnsureAsyncOperation(Program& program, Unit& unit, Source& source, const Function& f) -> Type
{
    const EffectCaptureScope k_Effects(program);
    if (auto effect = k_Effects.Recorder())
    {
        effect->AsyncOperation(f);
    }
    // The fn's own module (a call may come from another): its link name is
    // `agni_fn_<module>$<name>`.
    std::string home = unit.m_Module.m_Name;
    if (const std::string_view k_Prefix = "agni_fn_";
        f.m_LinkName.starts_with(k_Prefix) && f.m_LinkName.ends_with("$" + f.m_Name))
    {
        home = f.m_LinkName.substr(k_Prefix.size(), f.m_LinkName.size() - k_Prefix.size() - f.m_Name.size() - 1);
    }
    const std::string k_Name = home + "." + f.m_Name + "$op";
    if (const auto k_Found = program.m_Structures->find(k_Name); k_Found != program.m_Structures->end())
    {
        if (f.m_Generics.empty() && program.m_NominalLayouts && !program.m_NominalLayouts->contains(k_Name))
        {
            MeasureAsyncFrame(program, *k_Found->second, source);
            if (HasThreadBail())
            {
                return {};
            }
            SettleFields(*k_Found->second);
        }
        return k_Found->second->m_Type;
    }
    if (g_ActiveBodyCtx && g_ActiveBodyCtx->m_Speculative)
    {
        DeferNonInstanceTask();
        return {};
    }
    auto made = std::make_unique<Structure>();
    auto& op = *made;
    op.m_Name = f.m_Name + "$op";
    op.m_ModuleName = home;
    op.m_Span = f.m_Span;
    op.m_AsyncFn = &f;
    op.m_PublicSymbol = f.m_PublicSymbol;
    // R9 s5: a generic async fn's operation is a template over the fn's
    // parameters; a call returns its instance (async_operation_instance), whose
    // frame the instantiator lays out.
    op.m_Generics = f.m_Generics;
    op.m_GenericUnit = &unit;
    op.m_Type = Type{k_Name};
    op.m_Type.m_Traits = std::make_shared<TypeTraits>();
    op.m_Type.m_Traits->m_Copyable = false;
    // R9 step 4: a frame may hold resources (live locals, an awaited child), so
    // an operation always drops through its flagged drop glue (lowering
    // emit_drop).
    op.m_Type.m_Traits->m_Cleanup = true;
    // A poll or next may acquire a linear local even if the signature has
    // no linear argument. Callers cannot see the current state of a frame.
    op.m_Type.m_Traits->m_ReleasedLinear = true;
    // R9 step 5 (D1088): the operation holds every borrowed argument's loans
    // until it is dropped (spec 12), so it is a `ref struct`; until the transform
    // lays out the frame its fields carry the borrowed parameters, the paths the
    // borrow check puts those loans at. Generic instances also need the
    // substituted owned types for marker checks at calls.
    for (const auto& p : f.m_Parameters)
    {
        if (p.m_Type.ContainsBorrow())
        {
            op.m_RefStruct = true;
            op.m_Type.m_Traits->m_Borrows = true;
            op.m_Type.m_Traits->m_LoanDrop = true;
            op.m_Type.m_Traits->m_MutableBorrows =
                op.m_Type.m_Traits->m_MutableBorrows || p.m_Type.ContainsMutableBorrow();
        }
        if (p.m_Type.ContainsBorrow() || !f.m_Generics.empty())
        {
            Field held;
            held.m_Name = p.m_Type.ContainsBorrow() ? p.m_Name : "$arg_" + p.m_Name;
            held.m_Type = p.m_Type;
            held.m_Span = p.m_Span;
            op.m_Fields.push_back(std::move(held));
        }
    }
    (*program.m_Structures)[k_Name] = &op;
    program.m_ClosureEnvironments.push_back(std::move(made));
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-const-cast) -- public API takes const Function&; checker owns it
    auto& asyncFunction = const_cast<Function&>(f);
    asyncFunction.m_AsyncOp = &op;
    // A generic field such as T* validates its pointee before the async
    // transform. Give a non-generic operation the same provisional layout
    // as an operation instance. The transform remeasures the actual frame.
    if (f.m_Generics.empty() && program.m_NominalLayouts)
    {
        MeasureAsyncFrame(program, op, source);
        if (HasThreadBail())
        {
            return op.m_Type;
        }
        SettleFields(op);
    }
    else
    {
        op.m_Type.m_Traits->m_ReloadSafe = false;
    }
    MakePollMethod(program, unit, source, asyncFunction, op);
    return op.m_Type;
}
// R9 s5: the operation a call `f<A..>(..)` of a generic async fn returns: the
// instance of f's operation template for the call's bound args (parametric
// inside a generic body).
auto InstantiateAsyncOperation(Program& program, Unit& unit, Source& source, const Function& f,
                               const std::vector<Type>& args, Span span) -> Type
{
    EnsureAsyncOperation(program, unit, source, f);
    if (HasThreadBail())
    {
        return {};
    }
    return InstantiateType(program, f.m_AsyncOp, nullptr, args, &unit, span);
}

void RecordAssociatedOperation(Program& program, Unit& unit, Source* operationSource, const Function& fn,
                               const std::string& method, std::map<std::string, Type>& types)
{
    if (!operationSource)
    {
        return;
    }
    Type operationType = EnsureAsyncOperation(program, unit, *operationSource, fn);
    if (HasThreadBail())
    {
        return;
    }
    if (!fn.m_Generics.empty() && fn.m_AsyncOp)
    {
        std::vector<Type> identity;
        identity.reserve(fn.m_Generics.size());
        for (const auto& g : fn.m_Generics)
        {
            identity.push_back(g.m_Type);
        }
        operationType = InstantiateType(program, fn.m_AsyncOp, nullptr, identity, &unit, fn.m_Span);
        if (HasThreadBail())
        {
            return;
        }
    }
    types[method + ".Op"] = std::move(operationType);
}

} // namespace Agni
