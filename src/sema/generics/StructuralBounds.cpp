#include "sema/generics/StructuralBounds.hpp"

#include <algorithm>
#include <string>

#include "diagnostics/Recovery.hpp"
#include "language/Capabilities.hpp"
#include "model/GenericParam.hpp"
#include "model/Type.hpp"
#include "sema/generics/Parameters.hpp"
#include "source/SourceFile.hpp"

namespace Agni
{

auto ReadsNominalCopy(const Type& type) -> bool
{
    const auto* part = &type;
    while (true)
    {
        switch (StorageRule(part->m_Form))
        {
        case StorageRule::Nominal:
            return part->m_Traits != nullptr;
        case StorageRule::Element:
            part = part->m_Element.get();
            break;
        case StorageRule::Both:
            if (ReadsNominalCopy(*part->m_Element))
            {
                return true;
            }
            part = part->m_Error.get();
            break;
        case StorageRule::Parameter:
        case StorageRule::Copy:
        case StorageRule::Exclusive:
        case StorageRule::Owner:
            return false;
        }
    }
}

auto ReadsNominalPlain(const Type& type) -> bool
{
    const auto* part = &type;
    while (part)
    {
        if (part->m_Form == Type::Form::Named)
        {
            return part->m_Traits != nullptr;
        }
        if (part->m_Form == Type::Form::Array)
        {
            part = part->m_Element.get();
            continue;
        }
        return false;
    }
    return false;
}

auto ReadsNominalMarker(const Type& type) -> bool
{
    switch (CapLeafRule(type.m_Form))
    {
    case CapLeafRule::Nominal:
        return type.m_Traits != nullptr;
    case CapLeafRule::Optional:
    case CapLeafRule::Array:
    case CapLeafRule::Owner:
    case CapLeafRule::SharedRef:
    case CapLeafRule::MutRef:
        return type.m_Element && ReadsNominalMarker(*type.m_Element);
    case CapLeafRule::Result:
        return (type.m_Element && ReadsNominalMarker(*type.m_Element)) ||
               (type.m_Error && ReadsNominalMarker(*type.m_Error));
    case CapLeafRule::Tuple:
        return type.m_Params && std::ranges::any_of(*type.m_Params,
                                                    [](const Type& p)
                                                    {
                                                        return ReadsNominalMarker(p);
                                                    });
    case CapLeafRule::Parameter:
    case CapLeafRule::RawPointer:
    case CapLeafRule::Interface:
    case CapLeafRule::FnPointer:
        return false;
    }
    return false;
}

auto ReadsNominalReloadSafe(const Type& type) -> bool
{
    switch (CapLeafRule(type.m_Form))
    {
    case CapLeafRule::Nominal:
        return type.m_Traits != nullptr;
    case CapLeafRule::Optional:
    case CapLeafRule::Array:
    case CapLeafRule::Owner:
        return type.m_Element && ReadsNominalReloadSafe(*type.m_Element);
    case CapLeafRule::Result:
        return (type.m_Element && ReadsNominalReloadSafe(*type.m_Element)) ||
               (type.m_Error && ReadsNominalReloadSafe(*type.m_Error));
    case CapLeafRule::Tuple:
        return type.m_Params && std::ranges::any_of(*type.m_Params,
                                                    [](const Type& p)
                                                    {
                                                        return ReadsNominalReloadSafe(p);
                                                    });
    case CapLeafRule::SharedRef:
    case CapLeafRule::MutRef:
    case CapLeafRule::Parameter:
    case CapLeafRule::RawPointer:
    case CapLeafRule::Interface:
    case CapLeafRule::FnPointer:
        return false;
    }
    return false;
}

namespace
{
auto AlwaysNoDrop(const Type& t) -> bool
{
    switch (StorageRule(t.m_Form))
    {
    case StorageRule::Exclusive:
        return true;
    case StorageRule::Copy:
        if (t.m_Form == Type::Form::Tuple)
        {
            return t.m_Params && std::ranges::all_of(*t.m_Params, AlwaysNoDrop);
        }
        return true;
    case StorageRule::Owner:
        return false;
    case StorageRule::Element:
        return t.m_Element && AlwaysNoDrop(*t.m_Element);
    case StorageRule::Both:
        return t.m_Element && AlwaysNoDrop(*t.m_Element) && t.m_Error && AlwaysNoDrop(*t.m_Error);
    case StorageRule::Parameter:
        return t.m_Traits && t.m_Traits->m_Copyable;
    case StorageRule::Nominal:
        return !t.NeedsCleanup() && (t.Copyable() || !TypeMentionsParameter(t));
    }
    return false;
}
} // namespace

auto SatisfiesNoDrop(const Type& t, const GenericParam* declared) -> bool
{
    if (declared)
    {
        return declared->m_NoDropBound || declared->m_PlainBound || declared->m_CopyBound;
    }
    if (t.NeedsCleanup())
    {
        return false;
    }
    return AlwaysNoDrop(t);
}
auto SatisfiesOwned(const Type& t, const GenericParam* declared) -> bool
{
    if (declared)
    {
        return declared->m_OwnedBound || declared->m_PlainBound ||
               (!declared->m_Ref && (!declared->m_FnSignature || declared->m_TransferBound));
    }
    return !t.ContainsBorrow() && !t.RefStruct();
}
auto TryStructuralBound(Source& source, GenericParam& p, const std::string& path, bool shadowed) -> bool
{
    if ((path != "NoDrop" && path != "Owned") || shadowed)
    {
        return false;
    }
    bool& flag = path == "NoDrop" ? p.m_NoDropBound : p.m_OwnedBound;
    if (flag)
    {
        RecordThreadStop(source, "E0101", "duplicate bound '" + path + "'", p.m_Span);
        return true;
    }
    flag = true;
    if (p.m_OwnedBound && p.m_Ref)
    {
        RecordThreadStop(source, "E0102",
                         "type parameter '" + p.m_Name +
                             "' cannot have both `<ref>` and `: Owned` (Owned "
                             "rejects borrowed types)",
                         p.m_Span);
        return true;
    }
    return true;
}

} // namespace Agni
