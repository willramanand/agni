#include "lowering/backend.hpp"
#include <cstddef>
#include <string>
#include <utility>
#include <vector>
#include "ir/builder.h"
#include "ir/sink.h"
#include "lowering/SourcePaths.hpp"
#include "lowering/api/options.h"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/LinkName.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "partition/partition.h"
#include "source/SourceFile.hpp"

namespace Agni::lowering
{
// RF2.d.6 F-044 (D1092): a struct with a `drop fn` is not linear through an optional field
// holding a linear value (`cmd: Cmd?`); after its drop fn runs, a field still set stops the
// program with P0009 (a linear value must never be dropped silently).
void Backend::CheckLinearFields(const Structure& structure, const Addr& object)
{
    const Function* destructor = structure.destructor;
    const Structure* owner = &structure;
    if (!destructor && structure.instance_of)
    {
        destructor = structure.instance_of->destructor;
        owner = structure.instance_of;
    }
    if (!destructor)
    {
        return;
    }
    for (size_t field = 0; field < structure.fields.size(); ++field)
    {
        const auto& member = structure.fields[field];
        if (member.type.form != Type::Optional || member.type.null_niche() || !member.type.contains_linear())
        {
            continue;
        }
        // The panic names the drop fn's site in its own unit.
        size_t index = program.units.size();
        for (size_t u = 0; u < program.units.size(); ++u)
        {
            if (program.units[u].get() == owner->generic_unit ||
                (!owner->generic_unit && program.units[u]->module.name == owner->module_name))
            {
                index = u;
                break;
            }
        }
        if (index == program.units.size())
        {
            continue; // no unit to name (never for a checked program)
        }
        const auto& unit = *program.units[index];
        auto& file = drop_sources[index];
        if (!file)
        {
            const auto k_Path =
                RemapSourcePath(unit.runtime_path.empty() ? unit.source->m_Path : unit.runtime_path, options.remap);
            const std::string k_SourceSymbol = (cgu.std_instances || unit.shipped_std)
                                                   ? "@.source.drop." + unit.module.name
                                                   : "@.source.drop." + std::to_string(index);
            file = module.global(k_SourceSymbol, "private unnamed_addr constant",
                                 types.array(k_Path.size() + 1, types.i8()), Init::bytes(k_Path));
        }
        const std::string k_Message =
            "P0009: linear field '" + owner->name + "." + member.name + "' still set after its drop fn";
        const auto k_Text =
            module.global("@.panic.linear." + std::to_string(linear_checks++), "private unnamed_addr constant",
                          types.array(k_Message.size() + 1, types.i8()), Init::bytes(k_Message));
        const auto [line, column] = unit.source->Position(destructor->span.m_Start);
        const auto k_Active = fn.load(fn.field(fn.field(object, field), 0));
        fn.guard(k_Active, k_Text, file, line, column);
    }
}

void Backend::EmitDrop(const Type& type)
{
    const auto& name = drop_names.at(type.name);
    fn.define(cgu.whole_program ? "internal" : "linkonce_odr hidden", module.callee(name), {{{}, "%object"}}, {});
    if (debug())
    {
        sink.debug_artificial(name);
    }
    const auto k_Object = fn.parameter("%object", ir(type));
    // crux_note_drop(label) under --trace-resources.
    auto note = [&]
    {
        auto labelText = type_label(type).value(types);
        fn.call(module.callee("crux_note_drop"), {labelText});
    };
    if (type.owned_closure())
    {
        release_owned_closure(fn.load(k_Object));
    }
    else if (type.form == Type::Owner && type.element && type.element->form == Type::Interface)
    {
        std::size_t slots = 0;
        for (const auto& u : program.units)
        {
            for (const auto& iface : u->module.interfaces)
            {
                if (u->module.name + '.' + iface.name == type.element->name)
                {
                    slots = iface.requirements.size();
                    break;
                }
            }
        }
        release_owned_closure(fn.load(k_Object), true, slots, &type);
    }
    else if ((type.form == Type::Array && type.length == 0) || type.null_niche())
    {
        // Nothing to drop (H4.2c: a niche `T*?` is a plain word).
    }
    else if (type.form == Type::Array)
    {
        // DF.1a: elements drop in reverse index order (spec section 10 arrays), one loop
        // whatever N is.
        const auto k_I64 = types.i64();
        const auto k_Last = fn.integer(k_I64, std::to_string(type.length - 1));
        fn.counter_loop(fn.integer(k_I64, std::to_string(type.length)),
                        [&](const Value& step)
                        {
                            const auto k_Index = fn.binary(BinOp::Sub, k_Last, step);
                            drop_at(*type.element, fn.element(k_Object, k_Index, true));
                        });
    }
    else if (type.form == Type::Owner)
    {
        auto payload = fn.load(k_Object);
        drop_at(*type.element, Addr::assume(types, payload, ir(*type.element)));
        auto labelText = box_label(*type.element).value(types);
        // R5.1a: the block's size + align pick the matching free (_aligned_free above 16).
        const auto k_Held = ir(*type.element);
        fn.call(
            module.callee("crux_deallocate"),
            {payload, fn.size_of(k_Held), fn.integer(types.i64(), std::to_string(types.alignment(k_Held))), labelText});
    }
    else if (type.form == Type::Optional)
    {
        auto tag = fn.field(k_Object, 0);
        auto active = fn.load(tag);
        auto yes = label(), end = label();
        fn.br(active, yes, end);
        begin(yes);
        auto payload = fn.field(k_Object, 1);
        drop_at(*type.element, payload);
        jump(end);
        begin(end);
    }
    else if (type.traits && type.traits->enumeration)
    {
        if (options.trace_resources && type.form != Type::Result)
        {
            note();
        }
        const auto& enumeration = *program.enumerations->at(type.name);
        // c5 slice 7 (D486): an enum's destructor runs before its payload drops.
        if (enumeration.destructor)
        {
            fn.call(module.callee(enumeration.destructor->link_name), {Arg(k_Object, types)});
        }
        else if (enumeration.instance_of && enumeration.instance_of->destructor)
        {
            const auto k_Link =
                instance_link_name(enumeration.instance_of->destructor->link_name, enumeration.instance_args);
            fn.call(module.callee(k_Link), {Arg(k_Object, types)});
        }
        auto tagPointer = fn.field(k_Object, 0);
        auto tag = fn.load(tagPointer);
        auto end = label(), invalid = label();
        std::vector<std::pair<Value, std::string>> variants;
        variants.reserve(enumeration.variants.size());
        for (size_t v = 0; v < enumeration.variants.size(); ++v)
        {
            variants.emplace_back(fn.integer(types.i32(), std::to_string(v)), label());
        }
        fn.switch_(tag, invalid, variants);
        begin(invalid);
        fn.unreachable();
        for (size_t v = 0; v < enumeration.variants.size(); ++v)
        {
            begin(variants[v].second);
            const auto& fields = enumeration.variants[v].fields;
            for (size_t f = fields.size(); f > 0; --f)
            {
                if (fields[f - 1].type.needs_cleanup())
                {
                    auto pointer = fn.field(k_Object, v + 1, f - 1);
                    drop_at(fields[f - 1].type, pointer);
                }
            }
            jump(end);
        }
        begin(end);
    }
    else
    {
        const auto& structure = *program.structures->at(type.name);
        if (options.trace_resources && !structure.tuple)
        {
            note();
        }
        if (structure.destructor)
        {
            const auto& link = structure.destructor->link_name;
            fn.call(module.callee(link), {Arg(k_Object, types)});
        }
        else if (structure.instance_of && structure.instance_of->destructor)
        {
            // c5 slice 5: a generic struct's destructor, instantiated with the instance's args
            // (place_instances puts that instance in every CGU).
            const auto k_Link =
                instance_link_name(structure.instance_of->destructor->link_name, structure.instance_args);
            fn.call(module.callee(k_Link), {Arg(k_Object, types)});
        }
        CheckLinearFields(structure, k_Object);
        if (structure.async_fn)
        {
            // R9 step 6 (D1061): cancellation = drop at any state: each frame slot drops only
            // while its flag says it holds a live value (zeroed frame = nothing live).
            drop_async_frame(structure, k_Object);
        }
        for (size_t field = structure.fields.size(); field > 0 && !structure.async_fn; --field)
        {
            const auto& member = structure.fields[field - 1];
            if (member.type.needs_cleanup())
            {
                auto pointer = fn.field(k_Object, field - 1);
                drop_at(member.type, pointer);
            }
        }
    }
    fn.ret();
    close_function();
}
} // namespace Agni::lowering
