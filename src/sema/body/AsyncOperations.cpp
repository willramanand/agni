#include "sema/body/AsyncOperations.hpp"

#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "capability_graph.hpp"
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
#include "sema/body/worker_context.h"
#include "sema/effects/capture.h"
#include "sema/effects/record.h"
#include "sema/types/FrameLayout.hpp"
#include "sema/types/construction.h"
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
void MakePollMethod(Program& program, Unit& unit, Source& source, Function& f, Structure& op)
{
    const auto* operation = program.lang_interface(LangItem::Operation);
    const auto* poll = program.lang_enum(LangItem::Poll);
    const auto* context = program.lang_struct(LangItem::Context);
    if (!operation || !poll || !context)
    {
        RecordThreadStop(source, "E0901",
                         "an `async fn` needs std::task in the program (`import "
                         "std::task;`): its "
                         "operation implements std::task::Operation",
                         f.span);
        return;
    }
    auto made = std::make_unique<Function>();
    auto& p = *made;
    p.name = f.name + "$poll";
    p.link_name = "crux_fn_" + op.module_name + '$' + op.name + ".poll";
    p.span = f.span;
    p.public_symbol = f.public_symbol;
    p.receiver = true;
    p.method_type = op.type;
    p.async_body = &f;
    Parameter self;
    self.name = "self";
    self.type = Type::compose(Type::MutableReference, op.type);
    if (!f.generics.empty())
    {
        // R9 s5: a generic async fn's poll is a method of its operation template
        // (owner generics = the fn's), so `op.poll(cx)` on an instance binds them
        // like any template method; Self is the template's instance over its own
        // parameters.
        p.generics = f.generics;
        p.owner_generics = f.generics.size();
        std::vector<Type> own;
        own.reserve(f.generics.size());
        for (const auto& g : f.generics)
        {
            own.push_back(g.type);
        }
        const Type instance = InstantiateType(program, &op, nullptr, own);
        if (HasThreadBail())
        {
            return;
        }
        self.type = Type::compose(Type::MutableReference, instance);
        p.method_type = *self.type.element;
    }
    self.span = f.span;
    self.mutable_binding = false;
    Parameter cx;
    cx.name = "cx";
    cx.type = Type::compose(Type::MutableReference, context->type);
    cx.span = f.span;
    cx.mutable_binding = false;
    p.parameters.push_back(std::move(self));
    p.parameters.push_back(std::move(cx));
    p.result = InstantiateType(program, nullptr, poll, {f.result}, &unit, f.span);
    if (HasThreadBail())
    {
        return;
    }
    f.async_poll = &p;
    program.async_polls.push_back(std::move(made));
    program.conformances.insert({operation, op.type.name.str()});
    program.associated_types[{operation, op.type.name.str()}]["Output"] = f.result;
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
    // `crux_fn_<module>$<name>`.
    std::string home = unit.module.name;
    if (const std::string_view prefix = "crux_fn_";
        f.link_name.starts_with(prefix) && f.link_name.ends_with("$" + f.name))
    {
        home = f.link_name.substr(prefix.size(), f.link_name.size() - prefix.size() - f.name.size() - 1);
    }
    const std::string name = home + "." + f.name + "$op";
    if (auto found = program.structures->find(name); found != program.structures->end())
    {
        if (f.generics.empty() && program.nominal_layouts && !program.nominal_layouts->contains(name))
        {
            MeasureAsyncFrame(program, *found->second, source);
            if (HasThreadBail())
            {
                return {};
            }
            settle_fields(*found->second);
        }
        return found->second->type;
    }
    if (active_body_ctx && active_body_ctx->speculative)
    {
        DeferNonInstanceTask();
        return {};
    }
    auto made = std::make_unique<Structure>();
    auto& op = *made;
    op.name = f.name + "$op";
    op.module_name = home;
    op.span = f.span;
    op.async_fn = &f;
    op.public_symbol = f.public_symbol;
    // R9 s5: a generic async fn's operation is a template over the fn's
    // parameters; a call returns its instance (async_operation_instance), whose
    // frame the instantiator lays out.
    op.generics = f.generics;
    op.generic_unit = &unit;
    op.type = Type{name};
    op.type.traits = std::make_shared<TypeTraits>();
    op.type.traits->copyable = false;
    // R9 step 4: a frame may hold resources (live locals, an awaited child), so
    // an operation always drops through its flagged drop glue (lowering
    // emit_drop).
    op.type.traits->cleanup = true;
    // A poll or next may acquire a linear local even if the signature has
    // no linear argument. Callers cannot see the current state of a frame.
    op.type.traits->released_linear = true;
    // R9 step 5 (D1088): the operation holds every borrowed argument's loans
    // until it is dropped (spec 12), so it is a `ref struct`; until the transform
    // lays out the frame its fields carry the borrowed parameters, the paths the
    // borrow check puts those loans at. Generic instances also need the
    // substituted owned types for marker checks at calls.
    for (const auto& p : f.parameters)
    {
        if (p.type.contains_borrow())
        {
            op.ref_struct = true;
            op.type.traits->borrows = true;
            op.type.traits->mutable_borrows = op.type.traits->mutable_borrows || p.type.contains_mutable_borrow();
        }
        if (p.type.contains_borrow() || !f.generics.empty())
        {
            Field held;
            held.name = p.type.contains_borrow() ? p.name : "$arg_" + p.name;
            held.type = p.type;
            held.span = p.span;
            op.fields.push_back(std::move(held));
        }
    }
    (*program.structures)[name] = &op;
    program.closure_environments.push_back(std::move(made));
    auto& asyncFunction = const_cast<Function&>(f); // the checker owns every unit's functions
    asyncFunction.async_op = &op;
    // A generic field such as T* validates its pointee before the async
    // transform. Give a non-generic operation the same provisional layout
    // as an operation instance. The transform remeasures the actual frame.
    if (f.generics.empty() && program.nominal_layouts)
    {
        MeasureAsyncFrame(program, op, source);
        if (HasThreadBail())
        {
            return op.type;
        }
        settle_fields(op);
    }
    else
    {
        op.type.traits->reload_safe = false;
    }
    MakePollMethod(program, unit, source, asyncFunction, op);
    return op.type;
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
    return InstantiateType(program, f.async_op, nullptr, args, &unit, span);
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
    if (!fn.generics.empty() && fn.async_op)
    {
        std::vector<Type> identity;
        identity.reserve(fn.generics.size());
        for (const auto& g : fn.generics)
        {
            identity.push_back(g.type);
        }
        operationType = InstantiateType(program, fn.async_op, nullptr, identity, &unit, fn.span);
        if (HasThreadBail())
        {
            return;
        }
    }
    types[method + ".Op"] = std::move(operationType);
}

} // namespace Agni
