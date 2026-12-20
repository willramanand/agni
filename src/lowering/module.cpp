#include "lowering/SourcePaths.hpp"
#include "lowering/api/lower.h"
#include "lowering/api/options.h"
#include "lowering/backend.hpp"
#include "model/ast.h"
#include "model/declarations.h"
#include "model/function.h"
#include "model/link_name.h"
#include "model/program.h"
#include "model/type.h"
#include "target.hpp"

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
// RF2.d.6 F-044 (D1092): a struct with a `drop fn` is not linear through an optional field
// holding a linear value (`cmd: Cmd?`); after its drop fn runs, a field still set stops the
// program with P0009 (a linear value must never be dropped silently).
void Backend::linear_field_check(const Structure& structure, const Addr& object) {
    const Function* destructor = structure.destructor;
    const Structure* owner = &structure;
    if (!destructor && structure.instance_of) {
        destructor = structure.instance_of->destructor;
        owner = structure.instance_of;
    }
    if (!destructor) {
        return;
    }
    for (size_t field = 0; field < structure.fields.size(); ++field) {
        const auto& member = structure.fields[field];
        if (member.type.form != Type::Optional || member.type.null_niche() ||
            !member.type.contains_linear()) {
            continue;
        }
        // The panic names the drop fn's site in its own unit.
        size_t index = program.units.size();
        for (size_t u = 0; u < program.units.size(); ++u) {
            if (program.units[u].get() == owner->generic_unit ||
                (!owner->generic_unit && program.units[u]->module.name == owner->module_name)) {
                index = u;
                break;
            }
        }
        if (index == program.units.size()) {
            continue; // no unit to name (never for a checked program)
        }
        const auto& unit = *program.units[index];
        auto& file = drop_sources[index];
        if (!file) {
            const auto path = RemapSourcePath(
                unit.runtime_path.empty() ? unit.source->path : unit.runtime_path, options.remap);
            const std::string src_sym = (cgu.std_instances || unit.shipped_std)
                                            ? "@.source.drop." + unit.module.name
                                            : "@.source.drop." + std::to_string(index);
            file = module.global(src_sym, "private unnamed_addr constant",
                                 types.array(path.size() + 1, types.i8()), Init::bytes(path));
        }
        const std::string message = "P0009: linear field '" + owner->name + "." + member.name +
                                    "' still set after its drop fn";
        const auto text = module.global(
            "@.panic.linear." + std::to_string(linear_checks++), "private unnamed_addr constant",
            types.array(message.size() + 1, types.i8()), Init::bytes(message));
        const auto [line, column] = unit.source->position(destructor->span.start);
        const auto active = fn.load(fn.field(fn.field(object, field), 0));
        fn.guard(active, text, file, line, column);
    }
}
void Backend::emit_drop(const Type& type) {
    const auto& name = drop_names.at(type.name);
    fn.define(cgu.whole_program ? "internal" : "linkonce_odr hidden", module.callee(name),
              {{{}, "%object"}}, {});
    if (debug()) {
        sink.debug_artificial(name);
    }
    const auto object = fn.parameter("%object", ir(type));
    // crux_note_drop(label) under --trace-resources.
    auto note = [&] {
        auto label_text = type_label(type).value(types);
        fn.call(module.callee("crux_note_drop"), {label_text});
    };
    if (type.owned_closure()) {
        release_owned_closure(fn.load(object));
    } else if (type.form == Type::Owner && type.element && type.element->form == Type::Interface) {
        std::size_t slots = 0;
        for (const auto& u : program.units) {
            for (const auto& iface : u->module.interfaces) {
                if (u->module.name + '.' + iface.name == type.element->name) {
                    slots = iface.requirements.size();
                    break;
                }
            }
        }
        release_owned_closure(fn.load(object), true, slots, &type);
    } else if ((type.form == Type::Array && type.length == 0) || type.null_niche()) {
        // Nothing to drop (H4.2c: a niche `T*?` is a plain word).
    } else if (type.form == Type::Array) {
        // DF.1a: elements drop in reverse index order (spec section 10 arrays), one loop
        // whatever N is.
        const auto i64 = types.i64();
        const auto last = fn.integer(i64, std::to_string(type.length - 1));
        fn.counter_loop(fn.integer(i64, std::to_string(type.length)), [&](const Value& step) {
            const auto index = fn.binary(BinOp::Sub, last, step);
            drop_at(*type.element, fn.element(object, index, true));
        });
    } else if (type.form == Type::Owner) {
        auto payload = fn.load(object);
        drop_at(*type.element, Addr::assume(payload, ir(*type.element)));
        auto label_text = box_label(*type.element).value(types);
        // R5.1a: the block's size + align pick the matching free (_aligned_free above 16).
        const auto held = ir(*type.element);
        fn.call(module.callee("crux_deallocate"),
                {payload, fn.size_of(held),
                 fn.integer(types.i64(), std::to_string(types.alignment(held))), label_text});
    } else if (type.form == Type::Optional) {
        auto tag = fn.field(object, 0);
        auto active = fn.load(tag);
        auto yes = label(), end = label();
        fn.br(active, yes, end);
        begin(yes);
        auto payload = fn.field(object, 1);
        drop_at(*type.element, payload);
        jump(end);
        begin(end);
    } else if (type.traits && type.traits->enumeration) {
        if (options.trace_resources && type.form != Type::Result) {
            note();
        }
        const auto& enumeration = *program.enumerations->at(type.name);
        // c5 slice 7 (D486): an enum's destructor runs before its payload drops.
        if (enumeration.destructor) {
            fn.call(module.callee(enumeration.destructor->link_name), {Arg(object, types)});
        } else if (enumeration.instance_of && enumeration.instance_of->destructor) {
            const auto link = instance_link_name(enumeration.instance_of->destructor->link_name,
                                                 enumeration.instance_args);
            fn.call(module.callee(link), {Arg(object, types)});
        }
        auto tag_pointer = fn.field(object, 0);
        auto tag = fn.load(tag_pointer);
        auto end = label(), invalid = label();
        std::vector<std::pair<Value, std::string>> variants;
        variants.reserve(enumeration.variants.size());
        for (size_t v = 0; v < enumeration.variants.size(); ++v) {
            variants.emplace_back(fn.integer(types.i32(), std::to_string(v)), label());
        }
        fn.switch_(tag, invalid, variants);
        begin(invalid);
        fn.unreachable();
        for (size_t v = 0; v < enumeration.variants.size(); ++v) {
            begin(variants[v].second);
            const auto& fields = enumeration.variants[v].fields;
            for (size_t f = fields.size(); f > 0; --f) {
                if (fields[f - 1].type.needs_cleanup()) {
                    auto pointer = fn.field(object, v + 1, f - 1);
                    drop_at(fields[f - 1].type, pointer);
                }
            }
            jump(end);
        }
        begin(end);
    } else {
        const auto& structure = *program.structures->at(type.name);
        if (options.trace_resources && !structure.tuple) {
            note();
        }
        if (structure.destructor) {
            const auto& link = structure.destructor->link_name;
            fn.call(module.callee(link), {Arg(object, types)});
        } else if (structure.instance_of && structure.instance_of->destructor) {
            // c5 slice 5: a generic struct's destructor, instantiated with the instance's args
            // (place_instances puts that instance in every CGU).
            const auto link = instance_link_name(structure.instance_of->destructor->link_name,
                                                 structure.instance_args);
            fn.call(module.callee(link), {Arg(object, types)});
        }
        linear_field_check(structure, object);
        if (structure.async_fn) {
            // R9 step 6 (D1061): cancellation = drop at any state: each frame slot drops only
            // while its flag says it holds a live value (zeroed frame = nothing live).
            drop_async_frame(structure, object);
        }
        for (size_t field = structure.fields.size(); field > 0 && !structure.async_fn; --field) {
            const auto& member = structure.fields[field - 1];
            if (member.type.needs_cleanup()) {
                auto pointer = fn.field(object, field - 1);
                drop_at(member.type, pointer);
            }
        }
    }
    fn.ret();
    close_function();
}
Backend::Backend(const Program& program, const Partition& partition, size_t cgu,
                 const LoweringOptions& options, IrTypes& types, Sink& sink)
    : program(program), partition(partition), cgu(partition.cgus.at(cgu)), options(options),
      types(types), sink(sink), memory_names(partition.memory_names) {
    if (options.address_sanitizer) {
        // H1.5 (D81): the `asan` pass instruments only functions with `sanitize_address`.
        module.every_function.kinds.push_back(Attribute::SanitizeAddress);
    }
    if (options.thread_sanitizer) {
        // R8.2: the `tsan` pass instruments only functions with `sanitize_thread`.
        module.every_function.kinds.push_back(Attribute::SanitizeThread);
    }
    // H5.2: a non-default CPU / feature set marks every function (clang's shape), so the
    // per-function slot H7.4 reuses exists; the default configuration adds nothing.
    if (auto features = llvm_target_features(program.build); !features.empty()) {
        module.every_function.strings.emplace_back("target-cpu", llvm_target_cpu(program.build));
        module.every_function.strings.emplace_back("target-features", std::move(features));
    }
    // A call into another CGU declares the callee from its signature (fast-builds-p1c 12a).
    module.resolve = [this](const std::string& name) {
        return ResolveCallee(name, false, 0);
    };
    // The runtime (runtime/panic.c); emission prints these declarations.
    auto ptr = types.ptr(), i32 = types.i32(), none = types.void_type();
    module.declare({"crux_panic", none, {ptr, ptr, i32, i32}, {}, {}});
    module.declare({"crux_allocate", ptr, {types.i64(), types.i64(), ptr, ptr, i32, i32}, {}, {}});
    module.declare({"crux_deallocate", none, {ptr, types.i64(), types.i64(), ptr}, {}, {}});
    module.declare({"crux_note_drop", none, {ptr}, {}, {}});
    // Publish the borrowed callback last. If construction fails earlier,
    // the caller's type table must not retain a pointer to this object.
    types.on_named = [this](IrType named) { define_named(named); };
}
Backend::~Backend() {
    types.on_named = nullptr;
}
IrCounts Lower(const Program& program, const Partition& partition, size_t cgu,
               const LoweringOptions& options, IrTypes& types, Sink& sink) {
    Backend backend(program, partition, cgu, options, types, sink);
    backend.EmitDefinitions();
    auto counts = backend.counts();
    counts.cross_unit_callees = backend.TakeCrossUnitCallees();
    return counts;
}
} // namespace crux::lowering
