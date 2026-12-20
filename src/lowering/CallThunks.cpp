#include "lowering/api/options.h"
#include "lowering/backend.hpp"
#include "model/declarations.h"
#include "model/function.h"
#include "model/program.h"
#include "model/type.h"

#include <algorithm>
#include <cctype>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace crux::lowering {
namespace {
Function fn_pointer_shape(const Type& pointer, std::string_view link_name) {
    Function shape;
    shape.result = *pointer.element;
    for (const auto& param : *pointer.params) {
        crux::Parameter p{};
        p.type = param;
        shape.parameters.push_back(std::move(p));
    }
    shape.link_name = std::string(link_name);
    return shape;
}
std::string mangle_fn_thunk(const Callee& target, std::string_view prefix, const IrTypes& types,
                            const std::function<std::string(const Attributes&)>& attr_text) {
    std::string name(prefix);
    name += target.result.text();
    const auto mangle = [&](const IrType& type) {
        name += '$';
        for (const char c : type.text()) {
            name += std::isalnum(static_cast<unsigned char>(c)) ? c : '_';
        }
    };
    const auto attributes = [&](const Attributes& a) {
        if (!a.empty()) {
            name += '$' + attr_text(a);
        }
    };
    mangle(target.sret ? target.sret : types.void_type());
    attributes(target.result_attributes);
    for (size_t i = 0; i < target.params.size(); ++i) {
        mangle(target.params[i]);
        if (target.pointees[i]) {
            mangle(target.pointees[i]);
        }
        if (i < target.param_attributes.size()) {
            attributes(target.param_attributes[i]);
        }
    }
    for (char& c : name) {
        c = std::isalnum(static_cast<unsigned char>(c)) || c == '$' ? c : '_';
    }
    return name;
}
Callee make_env_thunk_callee(const Callee& target, const std::string& name, const IrTypes& types) {
    Callee thunk = target;
    thunk.name = name;
    thunk.symbol.clear(); // its own symbol, never the target's
    thunk.params.insert(thunk.params.begin(), types.ptr());
    thunk.pointees.insert(thunk.pointees.begin(), IrType());
    thunk.param_attributes.insert(thunk.param_attributes.begin(), Attributes{});
    thunk.foreign = false;
    return thunk;
}
} // namespace

std::string Backend::fn_pointer_thunk(const Type& pointer) {
    auto target = signature(fn_pointer_shape(pointer, "fnptr"));
    const std::string name = mangle_fn_thunk(
        target, "crux_fnthunk$", types, [&](const Attributes& a) { return attributes_text(a); });
    if (fn_thunks.insert(name).second) {
        module.declare(make_env_thunk_callee(target, name, types));
        fn_thunk_queue.emplace_back(name, target);
    }
    return name;
}
void Backend::emit_fn_pointer_thunk(const std::string& name, const Callee& target) {
    std::vector<Parameter> parameters{{{}, "%env"}};
    for (size_t i = 0; i < target.params.size(); ++i) {
        parameters.push_back({{}, "%a" + std::to_string(i)});
    }
    fn.define(cgu.whole_program ? "internal" : "linkonce_odr hidden", module.callee(name),
              parameters, {});
    if (debug()) {
        sink.debug_artificial(name);
    }
    const auto pointer = fn.load(fn.parameter("%env", types.ptr()));
    std::vector<Arg> arguments;
    for (size_t i = 0; i < target.params.size(); ++i) {
        const auto arg_name = "%a" + std::to_string(i);
        if (target.pointees[i]) {
            arguments.emplace_back(fn.parameter(arg_name, target.pointees[i]), types);
        } else {
            arguments.emplace_back(fn.argument(arg_name));
        }
    }
    if (target.sret) {
        const auto dest = fn.parameter("%ret", target.sret);
        fn.call_indirect(target, pointer, arguments, &dest);
        fn.ret();
    } else if (const auto result = fn.call_indirect(target, pointer, arguments)) {
        fn.ret(*result);
    } else {
        fn.ret();
    }
    close_function();
}
std::string Backend::once_thunk(const Type& env, const std::string& closure) {
    if (closure == "$refonce_own0" || closure == "$refonce_own1") {
        const Callee target = signature(fn_pointer_shape(env, "refonce_own"));
        const std::string name = mangle_fn_thunk(
            target, closure == "$refonce_own1" ? "crux_refonce_own1$" : "crux_refonce_own0$", types,
            [&](const Attributes& a) { return attributes_text(a); });
        if (once_thunks.insert(name).second) {
            module.declare(make_env_thunk_callee(target, name, types));
            once_thunk_queue.push_back({name, closure, env});
        }
        return name;
    }
    if (env.fn_pointer()) {
        const Callee target =
            closure.empty() ? signature(fn_pointer_shape(env, "fnptr")) : module.callee(closure);
        const std::string name =
            closure.empty()
                ? mangle_fn_thunk(target, "crux_fnptrowner$", types,
                                  [&](const Attributes& a) { return attributes_text(a); })
                : ("crux_fnstatic$" + closure);
        if (once_thunks.insert(name).second) {
            module.declare(make_env_thunk_callee(target, name, types));
            once_thunk_queue.push_back({name, closure, env});
        }
        return name;
    }
    const bool ref_once = closure.starts_with("$refonce$");
    const std::string& real_closure = ref_once ? closure.substr(9) : closure;
    std::string name = (ref_once ? "crux_refoncethunk$" : "crux_oncethunk$") + real_closure;
    if (once_thunks.insert(name).second) {
        // The env leads the closure fn's IR parameters: a pointer (Fn / FnMut), or the env
        // by value (body-FnOnce: one Scalar / Indirect parameter or its Direct leaves).
        Callee thunk = module.callee(real_closure);
        size_t lead = 1;
        const auto found = program.structures->find(env.name.str());
        if (found != program.structures->end() && found->second->closure_once &&
            passing(env) == Passing::Direct) {
            lead = types.leaves(ir(env)).size();
        }
        thunk.name = name;
        thunk.symbol.clear(); // its own symbol, never the copied closure's `.copy` (G0.3 A3)
        const auto drop_lead = [&](auto& list) {
            list.erase(list.begin(), std::next(list.begin(), static_cast<std::ptrdiff_t>(
                                                                 std::min(lead, list.size()))));
        };
        drop_lead(thunk.params);
        drop_lead(thunk.pointees);
        drop_lead(thunk.param_attributes);
        thunk.params.insert(thunk.params.begin(), types.ptr());
        thunk.pointees.insert(thunk.pointees.begin(), IrType());
        thunk.param_attributes.insert(thunk.param_attributes.begin(), Attributes{});
        thunk.foreign = false;
        module.declare(thunk);
        if (env.needs_cleanup()) {
            drop_name(env); // queued before the drop glue loop ends
        }
        once_thunk_queue.push_back({name, closure, env});
    }
    return name;
}
void Backend::emit_once_thunk(const OnceThunk& thunk) {
    if (thunk.closure == "$refonce_own0" || thunk.closure == "$refonce_own1") {
        const bool once_owned = thunk.closure == "$refonce_own1";
        const Callee target = signature(fn_pointer_shape(thunk.env, "refonce_own"));
        const Callee indirect = make_env_thunk_callee(target, thunk.name, types);
        std::vector<Parameter> parameters{{{}, "%env"}};
        for (size_t i = 0; i < target.params.size(); ++i) {
            parameters.push_back({{}, "%a" + std::to_string(i)});
        }
        fn.define(cgu.whole_program ? "internal" : "linkonce_odr hidden", indirect, parameters, {});
        if (debug()) {
            sink.debug_artificial(thunk.name);
        }
        const IrType wrapper_type = types.literal({types.ptr(), types.ptr()}, false);
        const Addr wrapper = fn.parameter("%env", wrapper_type);
        const Value box_slot = fn.load(fn.field(wrapper, 0));
        const Value flag_ptr = fn.load(fn.field(wrapper, 1));
        auto clear_flag = label(), call_block = label();
        fn.br(fn.icmp(Pred::Ne, flag_ptr, fn.null_pointer()), clear_flag, call_block);
        begin(clear_flag);
        fn.store(fn.boolean(false), Addr{flag_ptr.ref, types.i1(), flag_ptr.ref});
        jump(call_block);
        begin(call_block);
        const Value box_fat = fn.load(Addr{box_slot.ref, types.fat_ptr_type(), box_slot.ref});
        const Value box_data = fn.extract(box_fat, 0);
        const Value box_vtable = fn.extract(box_fat, 1);
        const Value slot0 = vtable_slot(box_vtable, 4, 0);
        std::vector<Arg> arguments{Arg(box_data)};
        for (size_t i = 0; i < target.params.size(); ++i) {
            const auto arg_name = "%a" + std::to_string(i);
            if (target.pointees[i]) {
                arguments.emplace_back(fn.parameter(arg_name, target.pointees[i]), types);
            } else {
                arguments.emplace_back(fn.argument(arg_name));
            }
        }
        std::optional<Value> result;
        if (target.sret) {
            const auto dest = fn.parameter("%ret", target.sret);
            fn.call_indirect(indirect, slot0, arguments, &dest);
        } else {
            result = fn.call_indirect(indirect, slot0, arguments);
        }
        release_owned_closure(box_fat, !once_owned);
        if (result) {
            fn.ret(*result);
        } else {
            fn.ret();
        }
        close_function();
        return;
    }
    if (thunk.env.fn_pointer()) {
        const Callee target = thunk.closure.empty()
                                  ? signature(fn_pointer_shape(thunk.env, "fnptr"))
                                  : module.callee(thunk.closure);
        const Callee& own = module.callee(thunk.name);
        std::vector<Parameter> parameters{{{}, "%env"}};
        for (size_t i = 0; i < target.params.size(); ++i) {
            parameters.push_back({{}, "%a" + std::to_string(i)});
        }
        fn.define(cgu.whole_program ? "internal" : "linkonce_odr hidden", own, parameters, {});
        if (debug()) {
            sink.debug_artificial(thunk.name);
        }
        std::vector<Arg> arguments;
        for (size_t i = 0; i < target.params.size(); ++i) {
            const auto arg_name = "%a" + std::to_string(i);
            if (target.pointees[i]) {
                arguments.emplace_back(fn.parameter(arg_name, target.pointees[i]), types);
            } else {
                arguments.emplace_back(fn.argument(arg_name));
            }
        }
        const auto finish = [&](const std::optional<Value>& result) {
            if (result) {
                fn.ret(*result);
            } else {
                fn.ret();
            }
        };
        if (thunk.closure.empty()) {
            const auto pointer = fn.argument("%env");
            if (target.sret) {
                const auto dest = fn.parameter("%ret", target.sret);
                fn.call_indirect(target, pointer, arguments, &dest);
                fn.ret();
            } else {
                finish(fn.call_indirect(target, pointer, arguments));
            }
        } else if (target.sret) {
            const auto dest = fn.parameter("%ret", target.sret);
            fn.call(target, arguments, &dest);
            fn.ret();
        } else {
            finish(fn.call(target, arguments));
        }
        close_function();
        return;
    }
    const bool ref_once = thunk.closure.starts_with("$refonce$");
    const std::string& real_closure = ref_once ? thunk.closure.substr(9) : thunk.closure;
    const Callee target = module.callee(real_closure);
    const Callee& own = module.callee(thunk.name);
    std::vector<Parameter> parameters{{{}, "%env"}};
    for (size_t i = 1; i < own.params.size(); ++i) {
        parameters.push_back({{}, "%a" + std::to_string(i)});
    }
    fn.define(cgu.whole_program ? "internal" : "linkonce_odr hidden", own, parameters, {});
    if (debug()) {
        sink.debug_artificial(thunk.name);
    }
    Value pointer = fn.argument("%env");
    if (ref_once) {
        const IrType wrapper_type = types.literal({types.ptr(), types.ptr()}, false);
        const Addr wrapper{pointer.ref, wrapper_type, pointer.ref};
        pointer = fn.load(fn.field(wrapper, 0));
        const Value flag_ptr = fn.load(fn.field(wrapper, 1));
        auto clear_flag = label(), call_block = label();
        fn.br(fn.icmp(Pred::Ne, flag_ptr, fn.null_pointer()), clear_flag, call_block);
        begin(clear_flag);
        fn.store(fn.boolean(false), Addr{flag_ptr.ref, types.i1(), flag_ptr.ref});
        jump(call_block);
        begin(call_block);
    }
    const Addr env{pointer.ref, ir(thunk.env),
                   pointer.ref}; // the box or caller slot holding the env
    const auto found = program.structures->find(thunk.env.name.str());
    const bool once = found != program.structures->end() && found->second->closure_once;
    std::vector<Arg> arguments;
    if (!once) {
        arguments.emplace_back(pointer);
    } else if (const auto how = passing(thunk.env); how == Passing::Direct) {
        for (auto& leaf : fn.load_leaves(env)) {
            arguments.emplace_back(leaf.type == types.i1() ? widen_bool(leaf) : leaf);
        }
    } else if (how == Passing::Indirect) {
        // The callee owns its by-value copy: the box itself serves (freed after, not dropped).
        arguments.emplace_back(env, types);
    } else {
        arguments.emplace_back(fn.load(env));
    }
    for (size_t i = 1; i < own.params.size(); ++i) {
        const auto arg_name = "%a" + std::to_string(i);
        if (own.pointees[i]) {
            arguments.emplace_back(fn.parameter(arg_name, own.pointees[i]), types);
        } else {
            arguments.emplace_back(fn.argument(arg_name));
        }
    }
    std::optional<Value> result;
    if (target.sret) {
        const auto dest = fn.parameter("%ret", target.sret);
        fn.call(target, arguments, &dest);
    } else {
        result = fn.call(target, arguments);
    }
    if (!once && thunk.env.needs_cleanup()) {
        drop_at(thunk.env, env);
    }
    if (result) {
        fn.ret(*result);
    } else {
        fn.ret();
    }
    close_function();
}
} // namespace crux::lowering
