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
        if (member.m_Type.m_Form != Type::Form::Optional || member.m_Type.NullNiche() ||
            !member.m_Type.ContainsLinear())
        {
            continue;
        }
        // The panic names the drop fn's site in its own unit.
        size_t index = m_Program.m_Units.size();
        for (size_t u = 0; u < m_Program.m_Units.size(); ++u)
        {
            if (m_Program.m_Units[u].get() == owner->m_GenericUnit ||
                (!owner->m_GenericUnit && m_Program.m_Units[u]->m_Module.m_Name == owner->m_ModuleName))
            {
                index = u;
                break;
            }
        }
        if (index == m_Program.m_Units.size())
        {
            continue; // no unit to name (never for a checked program)
        }
        const auto& unit = *m_Program.m_Units[index];
        auto& file = m_DropSources[index];
        if (!file)
        {
            const auto k_Path = RemapSourcePath(unit.m_RuntimePath.empty() ? unit.m_Source->m_Path : unit.m_RuntimePath,
                                                m_Options.m_Remap);
            const std::string k_SourceSymbol = (m_Cgu.m_StdInstances || unit.m_ShippedStd)
                                                   ? "@.source.drop." + unit.m_Module.m_Name
                                                   : "@.source.drop." + std::to_string(index);
            file = m_Module.Global(k_SourceSymbol, "private unnamed_addr constant",
                                   m_Types.Array(k_Path.size() + 1, m_Types.I8()), Init::Bytes(k_Path));
        }
        const std::string k_Message =
            "P0009: linear field '" + owner->m_Name + "." + member.m_Name + "' still set after its drop fn";
        const auto k_Text =
            m_Module.Global("@.panic.linear." + std::to_string(m_LinearChecks++), "private unnamed_addr constant",
                            m_Types.Array(k_Message.size() + 1, m_Types.I8()), Init::Bytes(k_Message));
        const auto [k_Line, k_Column] = unit.m_Source->Position(destructor->m_Span.m_Start);
        const auto k_Active = m_Fn.Load(m_Fn.Field(m_Fn.Field(object, field), 0));
        m_Fn.Guard(k_Active, k_Text, file, k_Line, k_Column);
    }
}

void Backend::EmitDrop(const Type& type)
{
    const auto& name = m_DropNames.at(type.m_Name);
    m_Fn.Define(m_Cgu.m_WholeProgram ? "internal" : "linkonce_odr hidden", m_Module.LookupCallee(name),
                {{{}, "%object"}}, {});
    if (Debug())
    {
        m_Sink.DebugArtificial(name);
    }
    const auto k_Object = m_Fn.ParamAddr("%object", Ir(type));
    // agni_note_drop(label) under --trace-resources.
    const auto k_Note = [&]
    {
        const auto k_LabelText = TypeLabel(type).Value(m_Types);
        m_Fn.Call(m_Module.LookupCallee("agni_note_drop"), {k_LabelText});
    };
    if (type.OwnedClosure())
    {
        ReleaseOwnedClosure(m_Fn.Load(k_Object));
    }
    else if (type.m_Form == Type::Form::Owner && type.m_Element && type.m_Element->m_Form == Type::Form::Interface)
    {
        std::size_t slots = 0;
        for (const auto& u : m_Program.m_Units)
        {
            for (const auto& iface : u->m_Module.m_Interfaces)
            {
                if (u->m_Module.m_Name + '.' + iface.m_Name == type.m_Element->m_Name)
                {
                    slots =
                        iface.m_EffectiveSlots.empty() ? iface.m_Requirements.size() : iface.m_EffectiveSlots.size();
                    break;
                }
            }
        }
        ReleaseOwnedClosure(m_Fn.Load(k_Object), true, slots, &type);
    }
    else if ((type.m_Form == Type::Form::Array && type.m_Length == 0) || type.NullNiche())
    {
        // Nothing to drop (H4.2c: a niche `T*?` is a plain word).
    }
    else if (type.m_Form == Type::Form::Array)
    {
        // DF.1a: elements drop in reverse index order (spec section 10 arrays), one loop
        // whatever N is.
        const auto k_I64 = m_Types.I64();
        const auto k_Last = m_Fn.Integer(k_I64, std::to_string(type.m_Length - 1));
        m_Fn.CounterLoop(m_Fn.Integer(k_I64, std::to_string(type.m_Length)),
                         [&](const Value& step)
                         {
                             const auto k_Index = m_Fn.Binary(BinOp::Sub, k_Last, step);
                             DropAt(*type.m_Element, m_Fn.Element(k_Object, k_Index, true));
                         });
    }
    else if (type.m_Form == Type::Form::Owner)
    {
        const auto k_Payload = m_Fn.Load(k_Object);
        DropAt(*type.m_Element, Addr::Assume(m_Types, k_Payload, Ir(*type.m_Element)));
        const auto k_LabelText = BoxLabel(*type.m_Element).Value(m_Types);
        // R5.1a: the block's size + align pick the matching free (_aligned_free above 16).
        const auto k_Held = Ir(*type.m_Element);
        m_Fn.Call(m_Module.LookupCallee("agni_deallocate"),
                  {k_Payload, m_Fn.SizeOf(k_Held),
                   m_Fn.Integer(m_Types.I64(), std::to_string(m_Types.Alignment(k_Held))), k_LabelText});
    }
    else if (type.m_Form == Type::Form::Optional)
    {
        const auto k_Tag = m_Fn.Field(k_Object, 0);
        const auto k_Active = m_Fn.Load(k_Tag);
        const auto k_Yes = Label();
        const auto k_End = Label();
        m_Fn.Br(k_Active, k_Yes, k_End);
        Begin(k_Yes);
        const auto k_Payload = m_Fn.Field(k_Object, 1);
        DropAt(*type.m_Element, k_Payload);
        Jump(k_End);
        Begin(k_End);
    }
    else if (type.m_Traits && type.m_Traits->m_Enumeration)
    {
        if (m_Options.m_TraceResources && type.m_Form != Type::Form::Result)
        {
            k_Note();
        }
        const auto& enumeration = *m_Program.m_Enumerations->at(type.m_Name);
        // c5 slice 7 (D486): an enum's destructor runs before its payload drops.
        if (enumeration.m_Destructor)
        {
            m_Fn.Call(m_Module.LookupCallee(enumeration.m_Destructor->m_LinkName), {Arg(k_Object, m_Types)});
        }
        else if (enumeration.m_InstanceOf && enumeration.m_InstanceOf->m_Destructor)
        {
            const auto k_Link =
                InstanceLinkName(enumeration.m_InstanceOf->m_Destructor->m_LinkName, enumeration.m_InstanceArgs);
            m_Fn.Call(m_Module.LookupCallee(k_Link), {Arg(k_Object, m_Types)});
        }
        const auto k_TagPointer = m_Fn.Field(k_Object, 0);
        const auto k_Tag = m_Fn.Load(k_TagPointer);
        const auto k_End = Label();
        const auto k_Invalid = Label();
        std::vector<std::pair<Value, std::string>> variants;
        variants.reserve(enumeration.m_Variants.size());
        for (size_t v = 0; v < enumeration.m_Variants.size(); ++v)
        {
            variants.emplace_back(m_Fn.Integer(m_Types.I32(), std::to_string(v)), Label());
        }
        m_Fn.Switch(k_Tag, k_Invalid, variants);
        Begin(k_Invalid);
        m_Fn.Unreachable();
        for (size_t v = 0; v < enumeration.m_Variants.size(); ++v)
        {
            Begin(variants[v].second);
            const auto& fields = enumeration.m_Variants[v].m_Fields;
            for (size_t f = fields.size(); f > 0; --f)
            {
                if (fields[f - 1].m_Type.NeedsCleanup())
                {
                    const auto k_Pointer = m_Fn.Field(k_Object, v + 1, f - 1);
                    DropAt(fields[f - 1].m_Type, k_Pointer);
                }
            }
            Jump(k_End);
        }
        Begin(k_End);
    }
    else
    {
        const auto& structure = *m_Program.m_Structures->at(type.m_Name);
        if (m_Options.m_TraceResources && !structure.m_Tuple)
        {
            k_Note();
        }
        if (structure.m_Destructor)
        {
            const auto& link = structure.m_Destructor->m_LinkName;
            m_Fn.Call(m_Module.LookupCallee(link), {Arg(k_Object, m_Types)});
        }
        else if (structure.m_InstanceOf && structure.m_InstanceOf->m_Destructor)
        {
            // c5 slice 5: a generic struct's destructor, instantiated with the instance's args
            // (place_instances puts that instance in every CGU).
            const auto k_Link =
                InstanceLinkName(structure.m_InstanceOf->m_Destructor->m_LinkName, structure.m_InstanceArgs);
            m_Fn.Call(m_Module.LookupCallee(k_Link), {Arg(k_Object, m_Types)});
        }
        CheckLinearFields(structure, k_Object);
        if (structure.m_AsyncFn)
        {
            // R9 step 6 (D1061): cancellation = drop at any state: each frame slot drops only
            // while its flag says it holds a live value (zeroed frame = nothing live).
            DropAsyncFrame(structure, k_Object);
        }
        for (size_t field = structure.m_Fields.size(); field > 0 && !structure.m_AsyncFn; --field)
        {
            const auto& member = structure.m_Fields[field - 1];
            if (member.m_Type.NeedsCleanup())
            {
                const auto k_Pointer = m_Fn.Field(k_Object, field - 1);
                DropAt(member.m_Type, k_Pointer);
            }
        }
    }
    m_Fn.Ret();
    CloseFunction();
}
} // namespace Agni::Lowering
