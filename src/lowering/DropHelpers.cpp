#include "lowering/Backend.hpp"
#include <cstddef>
#include <string>
#include <utility>
#include <vector>
#include "ir/Builder.hpp"
#include "ir/Sink.hpp"
#include "lowering/SourcePaths.hpp"
#include "lowering/api/Options.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/LinkName.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "partition/Partition.hpp"
#include "source/SourceFile.hpp"

namespace Agni::Lowering
{
// RF2.d.6 F-044 (D1092): a struct with a `drop fn` is not linear through an optional field
// holding a linear value (`cmd: Cmd?`); after its drop fn runs, a field still set stops the
// program with P0009 (a linear value must never be dropped silently).
void Backend::CheckLinearFields(const Structure& structure, const Addr& object)
{
    const Function* destructor = structure.m_Destructor;
    const Structure* owner = &structure;
    if (!destructor && structure.m_InstanceOf)
    {
        destructor = structure.m_InstanceOf->m_Destructor;
        owner = structure.m_InstanceOf;
    }
    if (!destructor)
    {
        return;
    }
    for (size_t field = 0; field < structure.m_Fields.size(); ++field)
    {
        const auto& member = structure.m_Fields[field];
        if (member.m_Type.m_Form != Type::Form::Optional || member.m_Type.NullNiche() || !member.m_Type.ContainsLinear())
        {
            continue;
        }
        // The panic names the drop fn's site in its own unit.
        size_t index = program.m_Units.size();
        for (size_t u = 0; u < program.m_Units.size(); ++u)
        {
            if (program.m_Units[u].get() == owner->m_GenericUnit ||
                (!owner->m_GenericUnit && program.m_Units[u]->m_Module.m_Name == owner->m_ModuleName))
            {
                index = u;
                break;
            }
        }
        if (index == program.m_Units.size())
        {
            continue; // no unit to name (never for a checked program)
        }
        const auto& unit = *program.m_Units[index];
        auto& file = drop_sources[index];
        if (!file)
        {
            const auto k_Path =
                RemapSourcePath(unit.m_RuntimePath.empty() ? unit.m_Source->m_Path : unit.m_RuntimePath, options.remap);
            const std::string k_SourceSymbol = (cgu.std_instances || unit.m_ShippedStd)
                                                   ? "@.source.drop." + unit.m_Module.m_Name
                                                   : "@.source.drop." + std::to_string(index);
            file = module.global(k_SourceSymbol, "private unnamed_addr constant",
                                 types.array(k_Path.size() + 1, types.i8()), Init::bytes(k_Path));
        }
        const std::string k_Message =
            "P0009: linear field '" + owner->m_Name + "." + member.m_Name + "' still set after its drop fn";
        const auto k_Text =
            module.global("@.panic.linear." + std::to_string(linear_checks++), "private unnamed_addr constant",
                          types.array(k_Message.size() + 1, types.i8()), Init::bytes(k_Message));
        const auto [line, column] = unit.m_Source->Position(destructor->m_Span.m_Start);
        const auto k_Active = fn.load(fn.field(fn.field(object, field), 0));
        fn.guard(k_Active, k_Text, file, line, column);
    }
}

void Backend::EmitDrop(const Type& type)
{
    const auto& name = drop_names.at(type.m_Name);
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
    if (type.OwnedClosure())
    {
        release_owned_closure(fn.load(k_Object));
    }
    else if (type.m_Form == Type::Form::Owner && type.m_Element && type.m_Element->m_Form == Type::Form::Interface)
    {
        std::size_t slots = 0;
        for (const auto& u : program.m_Units)
        {
            for (const auto& iface : u->m_Module.m_Interfaces)
            {
                if (u->m_Module.m_Name + '.' + iface.m_Name == type.m_Element->m_Name)
                {
                    slots = iface.m_Requirements.size();
                    break;
                }
            }
        }
        release_owned_closure(fn.load(k_Object), true, slots, &type);
    }
    else if ((type.m_Form == Type::Form::Array && type.m_Length == 0) || type.NullNiche())
    {
        // Nothing to drop (H4.2c: a niche `T*?` is a plain word).
    }
    else if (type.m_Form == Type::Form::Array)
    {
        // DF.1a: elements drop in reverse index order (spec section 10 arrays), one loop
        // whatever N is.
        const auto k_I64 = types.i64();
        const auto k_Last = fn.integer(k_I64, std::to_string(type.m_Length - 1));
        fn.counter_loop(fn.integer(k_I64, std::to_string(type.m_Length)),
                        [&](const Value& step)
                        {
                            const auto k_Index = fn.binary(BinOp::Sub, k_Last, step);
                            drop_at(*type.m_Element, fn.element(k_Object, k_Index, true));
                        });
    }
    else if (type.m_Form == Type::Form::Owner)
    {
        auto payload = fn.load(k_Object);
        drop_at(*type.m_Element, Addr::assume(types, payload, ir(*type.m_Element)));
        auto labelText = box_label(*type.m_Element).value(types);
        // R5.1a: the block's size + align pick the matching free (_aligned_free above 16).
        const auto k_Held = ir(*type.m_Element);
        fn.call(
            module.callee("crux_deallocate"),
            {payload, fn.size_of(k_Held), fn.integer(types.i64(), std::to_string(types.alignment(k_Held))), labelText});
    }
    else if (type.m_Form == Type::Form::Optional)
    {
        auto tag = fn.field(k_Object, 0);
        auto active = fn.load(tag);
        auto yes = label(), end = label();
        fn.br(active, yes, end);
        begin(yes);
        auto payload = fn.field(k_Object, 1);
        drop_at(*type.m_Element, payload);
        jump(end);
        begin(end);
    }
    else if (type.m_Traits && type.m_Traits->m_Enumeration)
    {
        if (options.trace_resources && type.m_Form != Type::Form::Result)
        {
            note();
        }
        const auto& enumeration = *program.m_Enumerations->at(type.m_Name);
        // c5 slice 7 (D486): an enum's destructor runs before its payload drops.
        if (enumeration.m_Destructor)
        {
            fn.call(module.callee(enumeration.m_Destructor->m_LinkName), {Arg(k_Object, types)});
        }
        else if (enumeration.m_InstanceOf && enumeration.m_InstanceOf->m_Destructor)
        {
            const auto k_Link =
                InstanceLinkName(enumeration.m_InstanceOf->m_Destructor->m_LinkName, enumeration.m_InstanceArgs);
            fn.call(module.callee(k_Link), {Arg(k_Object, types)});
        }
        auto tagPointer = fn.field(k_Object, 0);
        auto tag = fn.load(tagPointer);
        auto end = label(), invalid = label();
        std::vector<std::pair<Value, std::string>> variants;
        variants.reserve(enumeration.m_Variants.size());
        for (size_t v = 0; v < enumeration.m_Variants.size(); ++v)
        {
            variants.emplace_back(fn.integer(types.i32(), std::to_string(v)), label());
        }
        fn.switch_(tag, invalid, variants);
        begin(invalid);
        fn.unreachable();
        for (size_t v = 0; v < enumeration.m_Variants.size(); ++v)
        {
            begin(variants[v].second);
            const auto& fields = enumeration.m_Variants[v].m_Fields;
            for (size_t f = fields.size(); f > 0; --f)
            {
                if (fields[f - 1].m_Type.NeedsCleanup())
                {
                    auto pointer = fn.field(k_Object, v + 1, f - 1);
                    drop_at(fields[f - 1].m_Type, pointer);
                }
            }
            jump(end);
        }
        begin(end);
    }
    else
    {
        const auto& structure = *program.m_Structures->at(type.m_Name);
        if (options.trace_resources && !structure.m_Tuple)
        {
            note();
        }
        if (structure.m_Destructor)
        {
            const auto& link = structure.m_Destructor->m_LinkName;
            fn.call(module.callee(link), {Arg(k_Object, types)});
        }
        else if (structure.m_InstanceOf && structure.m_InstanceOf->m_Destructor)
        {
            // c5 slice 5: a generic struct's destructor, instantiated with the instance's args
            // (place_instances puts that instance in every CGU).
            const auto k_Link =
                InstanceLinkName(structure.m_InstanceOf->m_Destructor->m_LinkName, structure.m_InstanceArgs);
            fn.call(module.callee(k_Link), {Arg(k_Object, types)});
        }
        CheckLinearFields(structure, k_Object);
        if (structure.m_AsyncFn)
        {
            // R9 step 6 (D1061): cancellation = drop at any state: each frame slot drops only
            // while its flag says it holds a live value (zeroed frame = nothing live).
            drop_async_frame(structure, k_Object);
        }
        for (size_t field = structure.m_Fields.size(); field > 0 && !structure.m_AsyncFn; --field)
        {
            const auto& member = structure.m_Fields[field - 1];
            if (member.m_Type.NeedsCleanup())
            {
                auto pointer = fn.field(k_Object, field - 1);
                drop_at(member.m_Type, pointer);
            }
        }
    }
    fn.ret();
    close_function();
}
} // namespace Agni::Lowering
