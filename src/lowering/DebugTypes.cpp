// H1.2 (history.md#debug-sanitizers step 2): Agni types -> DebugType descriptions, and the variable
// records for parameters + locals. Only reached at debug = full.
#include "ir/RecordLayout.hpp"
#include "ir/DataLayout.hpp"
#include "lowering/api/Options.hpp"
#include "lowering/Backend.hpp"
#include "model/Declarations.hpp"
#include "model/Display.hpp"
#include "model/StorageLayout.hpp"
#include "model/Type.hpp"
#include "source/PackageSpelling.hpp"

#include <algorithm>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace Agni::Lowering
{
namespace
{
auto AlignUp(uint64_t value, uint64_t align) -> uint64_t
{
    return align <= 1 ? value : (value + align - 1) / align * align;
}
} // namespace

auto Backend::DebugType(const Type& type) -> std::shared_ptr<const struct DebugType>
{
    if (!type.m_Spelling.Empty() && type.m_Form == Type::Form::Named)
    {
        // An alias: a typedef named as written, over the aliased type.
        Type target = type;
        target.m_Spelling.Clear();
        const auto k_Key = "alias " + type.m_Spelling + " = " + DisplayType(target);
        if (const auto k_Found = m_DebugTypes.find(k_Key); k_Found != m_DebugTypes.end())
        {
            return k_Found->second;
        }
        auto made = std::make_shared<Lowering::DebugType>();
        made->m_Kind = DebugType::Kind::Typedef;
        made->m_Key = k_Key;
        made->m_Name = DisplayName(type.m_Spelling);
        made->m_Target = DebugType(target);
        made->m_SizeBits = made->m_Target->m_SizeBits;
        made->m_AlignBits = made->m_Target->m_AlignBits;
        m_DebugTypes.emplace(k_Key, made);
        return made;
    }
    const auto k_Key = DisplayType(type);
    if (const auto k_Found = m_DebugTypes.find(k_Key); k_Found != m_DebugTypes.end())
    {
        return k_Found->second;
    }
    const auto k_Layout = ComputeStorageLayout(m_Program, type);
    auto made = std::make_shared<Lowering::DebugType>();
    made->m_Key = k_Key;
    made->m_Name = k_Key;
    made->m_SizeBits = k_Layout.m_Size * 8;
    made->m_AlignBits = static_cast<uint32_t>(k_Layout.m_Align * 8);
    // The target of `&T` / `own T`: a struct / enum still being described is a Forward to it
    // (recursive types; the sink forward-declares it and replaces the declaration once done).
    const auto k_Pointee = [&](const Type& element) -> std::shared_ptr<const struct DebugType>
    {
        if (element.m_Form == Type::Form::Named)
        {
            // An alias of an open struct / enum is the open type too (`type Link = Node`).
            Type stripped = element;
            stripped.m_Spelling.Clear();
            if (const auto k_Open = m_DebugTypesOpen.find(DisplayType(stripped)); k_Open != m_DebugTypesOpen.end())
            {
                auto forward = std::make_shared<Lowering::DebugType>();
                forward->m_Kind = DebugType::Kind::Forward;
                forward->m_Key = k_Open->first;
                forward->m_Name = k_Open->second->m_Name;
                forward->m_SizeBits = k_Open->second->m_SizeBits;
                forward->m_AlignBits = k_Open->second->m_AlignBits;
                forward->m_Definition = k_Open->second;
                return forward;
            }
        }
        return DebugType(element);
    };
    // The tag of an enum / optional / result: an enumeration of `bits` named `name`.
    const auto k_Tag = [&](const std::string& tagKey, const std::string& name, uint64_t bits,
                           std::vector<std::pair<std::string, int64_t>> enumerators)
    {
        if (const auto k_Found = m_DebugTypes.find(tagKey); k_Found != m_DebugTypes.end())
        {
            return k_Found->second;
        }
        const auto k_MadeTag = std::make_shared<Lowering::DebugType>();
        k_MadeTag->m_Kind = DebugType::Kind::Enumeration;
        k_MadeTag->m_Key = tagKey;
        k_MadeTag->m_Name = name;
        k_MadeTag->m_SizeBits = bits;
        k_MadeTag->m_AlignBits = static_cast<uint32_t>(bits);
        k_MadeTag->m_Enumerators = std::move(enumerators);
        std::shared_ptr<const struct DebugType> shared = k_MadeTag;
        m_DebugTypes.emplace(tagKey, shared);
        return shared;
    };
    // Members laid out naturally after `offset` bytes (struct fields, variant payloads).
    const auto k_Record = [&](Lowering::DebugType& into, const std::vector<Agni::Field>& fields, const Structure* owner)
    {
        uint64_t offset = 0;
        uint64_t align = 1;
        // H3.3a: a bitfield record's members at the engine's places (bit offsets).
        if (owner && Layout::HasBitfields(*owner))
        {
            std::vector<StorageLayout> own;
            own.reserve(fields.size());
            for (const auto& field : fields)
            {
                own.push_back(Layout::FieldLayout(ComputeStorageLayout(m_Program, field.m_Type), *owner, field,
                                                  *m_Program.m_Target));
            }
            const auto k_Places = Layout::CStructPlaces(*owner, own, *m_Program.m_Target);
            for (size_t i = 0; i < fields.size(); ++i)
            {
                const auto& at = k_Places.m_Fields[i];
                const uint64_t k_Bit = at.m_ByteOffset * 8 + at.m_BitOffset;
                auto memberType = DebugType(fields[i].m_Type);
                uint64_t storage = 0;
                if (at.m_BitWidth != 0)
                {
                    // Itanium + MSVC never straddle an aligned unit of the declared type.
                    const uint64_t k_Unit = std::max<uint64_t>(memberType->m_SizeBits, 8);
                    storage = k_Bit / k_Unit * k_Unit;
                }
                into.m_Members.push_back({fields[i].m_Name, k_Bit, std::move(memberType), at.m_BitWidth, storage});
            }
            const auto k_Whole = Layout::Aligned(k_Places.m_Whole, Layout::RecordAlignment(owner->m_Annotations));
            into.m_SizeBits = k_Whole.m_Size * 8;
            into.m_AlignBits = static_cast<uint32_t>(k_Whole.m_Align * 8);
            return;
        }
        for (size_t i = 0; i < fields.size(); ++i)
        {
            const auto k_Natural = ComputeStorageLayout(m_Program, fields[i].m_Type);
            const auto k_FieldLayout =
                owner ? Layout::FieldLayout(k_Natural, *owner, fields[i], *m_Program.m_Target)
                      : Layout::FieldAligned(k_Natural, Layout::RecordAlignment(fields[i].m_Annotations));
            offset = AlignUp(offset, k_FieldLayout.m_Align);
            align = std::max<uint64_t>(align, k_FieldLayout.m_Align);
            auto name = fields[i].m_Name.empty() ? "_" + std::to_string(i) : fields[i].m_Name;
            into.m_Members.push_back({std::move(name), offset * 8, DebugType(fields[i].m_Type)});
            offset += k_FieldLayout.m_Size;
        }
        into.m_SizeBits = AlignUp(offset, align) * 8;
        into.m_AlignBits = static_cast<uint32_t>(align * 8);
    };
    if (type.Slice())
    {
        // H1.2c: a view `Slice<T>` / `SliceMut<T>` is `{ptr: *T, len: usize}` as stored; a
        // debugger reads the elements through `ptr` (`view.ptr[0]`).
        made->m_Kind = DebugType::Kind::Struct;
        const Type k_Element = *type.m_Element->m_Element;
        const auto k_Pointer = std::make_shared<Lowering::DebugType>();
        k_Pointer->m_Kind = DebugType::Kind::Pointer;
        k_Pointer->m_Key = "agni.view.ptr " + DisplayType(k_Element);
        k_Pointer->m_Name = "*" + DisplayType(k_Element);
        k_Pointer->m_Target = DebugType(k_Element);
        k_Pointer->m_SizeBits = 64;
        k_Pointer->m_AlignBits = 64;
        made->m_Members.push_back({"ptr", 0, k_Pointer});
        made->m_Members.push_back({"len", 64, DebugType(Type("usize"))});
    }
    else if (type.InterfaceReference() ||
             (type.m_Form == Type::Form::Owner && type.m_Element && type.m_Element->m_Form == Type::Form::Interface))
    {
        // R4d d1: `&I` = `{data: *u8, vtable: *u8}` (the referent's type is erased).
        made->m_Kind = DebugType::Kind::Struct;
        for (const char* part : {"data", "vtable"})
        {
            const auto k_Pointer = std::make_shared<Lowering::DebugType>();
            k_Pointer->m_Kind = DebugType::Kind::Pointer;
            k_Pointer->m_Key = "agni.dyn.ptr";
            k_Pointer->m_Name = "*u8";
            k_Pointer->m_Target = DebugType(Type("u8"));
            k_Pointer->m_SizeBits = 64;
            k_Pointer->m_AlignBits = 64;
            made->m_Members.push_back({part, made->m_Members.empty() ? 0u : 64u, k_Pointer});
        }
    }
    else if (type.m_Form == Type::Form::Array && type.m_Length != Type::k_Unsized)
    {
        // H1.2c: `T[N]` = N elements of T (DW_TAG_array_type / LF_ARRAY with one subrange).
        made->m_Kind = DebugType::Kind::Array;
        made->m_Target = DebugType(*type.m_Element);
        made->m_Count = type.m_Length;
    }
    else if (type.Reference())
    {
        made->m_Kind = DebugType::Kind::Reference;
        made->m_MutableReference = type.m_Form == Type::Form::MutableReference;
        made->m_Target = k_Pointee(*type.m_Element);
        made->m_SizeBits = 64;
        made->m_AlignBits = 64;
    }
    else if (type.FnPointer())
    {
        // R4d d2: a code pointer, shown as `void*` (no subroutine debug type yet).
        made->m_Kind = DebugType::Kind::Pointer;
        made->m_Target = k_Pointee(Type{"void"});
        made->m_SizeBits = 64;
        made->m_AlignBits = 64;
    }
    else if (type.m_Form == Type::Form::Owner || type.Pointer())
    {
        made->m_Kind = DebugType::Kind::Pointer;
        made->m_Target = k_Pointee(*type.m_Element);
        made->m_SizeBits = 64;
        made->m_AlignBits = 64;
    }
    else if (type.NullNiche())
    {
        // H4.2c (D889): one pointer word, None = null; shown as the pointer (0x0 = none).
        made->m_Kind = DebugType::Kind::Pointer;
        made->m_Target = type.m_Element->Pointer() ? k_Pointee(*type.m_Element->m_Element) : k_Pointee(Type{"void"});
        made->m_SizeBits = 64;
        made->m_AlignBits = 64;
    }
    else if (type.m_Form == Type::Form::Optional)
    {
        // D296: `{tag: none | some (u8), value: T}` as stored (i1 tag, natural layout).
        made->m_Kind = DebugType::Kind::Struct;
        // D501: named `Optional<T>` (not `T?`) so one natvis wildcard entry and the lldb / gdb
        // name regexes match every optional, like `Result<T, E>` / `Slice<T>`.
        // A nested optional names the inner one the same way: `Optional<Optional<i32>>`.
        const Type* innermost = type.m_Element.get();
        size_t depth = 1;
        while (innermost->m_Form == Type::Form::Optional)
        {
            ++depth;
            innermost = innermost->m_Element.get();
        }
        made->m_Name.clear();
        for (size_t i = 0; i < depth; ++i)
        {
            made->m_Name += "Optional<";
        }
        made->m_Name += DisplayType(*innermost) + std::string(depth, '>');
        made->m_Members.push_back({"tag", 0, k_Tag("agni.optional.tag", "OptionalTag", 8, {{"none", 0}, {"some", 1}})});
        const auto k_Element = ComputeStorageLayout(m_Program, *type.m_Element);
        made->m_Members.push_back({"value", AlignUp(1, k_Element.m_Align) * 8, DebugType(*type.m_Element)});
    }
    else if (type.m_Form == Type::Form::Result)
    {
        // Overlapped tagged union: `{tag: ok | err (u32), ok: T, err: E}` both at payloadOffset.
        made->m_Kind = DebugType::Kind::Struct;
        made->m_Members.push_back({"tag", 0, k_Tag("agni.result.tag", "ResultTag", 32, {{"ok", 0}, {"err", 1}})});
        const auto k_Element = ComputeStorageLayout(m_Program, *type.m_Element);
        const auto k_Error = ComputeStorageLayout(m_Program, *type.m_Error);
        const uint64_t k_PayloadAlign = std::max<uint64_t>({1, k_Element.m_Align, k_Error.m_Align});
        const uint64_t k_PayloadOffset = AlignUp(4, k_PayloadAlign);
        if (type.m_Element->m_Name != "void")
        {
            made->m_Members.push_back({"ok", k_PayloadOffset * 8, DebugType(*type.m_Element)});
        }
        made->m_Members.push_back({"err", k_PayloadOffset * 8, DebugType(*type.m_Error)});
    }
    else if (type.m_Form == Type::Form::Named && type.Floating())
    {
        made->m_Kind = DebugType::Kind::Float;
    }
    else if (type.m_Form == Type::Form::Named && type.m_Name == "bool")
    {
        made->m_Kind = DebugType::Kind::Boolean;
    }
    else if (type.m_Form == Type::Form::Named && type.m_Name == "char")
    {
        made->m_Kind = DebugType::Kind::Character;
    }
    else if (type.m_Form == Type::Form::Named && type.Integer())
    {
        made->m_Kind = type.SignedInt() ? DebugType::Kind::Signed : DebugType::Kind::Unsigned;
    }
    else if (type.m_Form == Type::Form::Named && m_Program.m_Enumerations &&
             m_Program.m_Enumerations->count(type.m_Name.Str()) != 0)
    {
        const auto& enumeration = *m_Program.m_Enumerations->at(type.m_Name.Str());
        std::vector<std::pair<std::string, int64_t>> enumerators;
        bool payload = false;
        for (size_t i = 0; i < enumeration.m_Variants.size(); ++i)
        {
            const int64_t k_Disc = enumeration.m_Variants[i].m_HasDiscriminant
                                       ? static_cast<int64_t>(enumeration.m_Variants[i].m_DiscriminantValue)
                                       : static_cast<int64_t>(i);
            enumerators.emplace_back(enumeration.m_Variants[i].m_Name, k_Disc);
            payload = payload || !enumeration.m_Variants[i].m_Fields.empty();
        }
        if (!payload)
        {
            // A C-like enum or integer-backed fieldless enum.
            made->m_Kind = DebugType::Kind::Enumeration;
            made->m_EnumSigned = enumeration.m_ReprType && enumeration.m_ReprType->SignedInt();
            made->m_Enumerators = std::move(enumerators);
        }
        else
        {
            // Overlapped tagged union: all variant payloads share payloadOffset = AlignUp(4, maxAlign).
            made->m_Kind = DebugType::Kind::Struct;
            m_DebugTypesOpen.emplace(k_Key, made.get());
            made->m_Members.push_back(
                {"tag", 0, k_Tag(k_Key + "::tag", made->m_Name + "::tag", 32, std::move(enumerators))});
            std::vector<std::pair<std::string, std::shared_ptr<Lowering::DebugType>>> variantBodies;
            uint64_t maxPayloadAlign = 1;
            for (const auto& variant : enumeration.m_Variants)
            {
                if (variant.m_Fields.empty())
                {
                    continue;
                }
                const auto k_Body = std::make_shared<Lowering::DebugType>();
                k_Body->m_Kind = DebugType::Kind::Struct;
                k_Body->m_Key = k_Key + "::" + variant.m_Name;
                k_Body->m_Name = k_Body->m_Key;
                k_Record(*k_Body, variant.m_Fields, nullptr);
                maxPayloadAlign = std::max<uint64_t>(maxPayloadAlign, std::max<uint32_t>(1, k_Body->m_AlignBits / 8));
                variantBodies.emplace_back(variant.m_Name, k_Body);
            }
            const uint64_t k_PayloadOffset = AlignUp(4, maxPayloadAlign);
            for (auto& [varName, body] : variantBodies)
            {
                made->m_Members.push_back({std::move(varName), k_PayloadOffset * 8, std::move(body)});
            }
            m_DebugTypesOpen.erase(k_Key);
        }
    }
    else if (type.m_Form == Type::Form::Named && m_Program.m_Structures &&
             m_Program.m_Structures->count(type.m_Name.Str()) != 0)
    {
        made->m_Kind = DebugType::Kind::Struct;
        const auto& structure = *m_Program.m_Structures->at(type.m_Name.Str());
        m_DebugTypesOpen.emplace(k_Key, made.get());
        k_Record(*made, structure.m_Fields, &structure);
        if (structure.m_CUnion)
        {
            for (auto& member : made->m_Members)
            {
                member.m_OffsetBits = 0; // H3.1b3: overlapping members (DWARF union kind: debt)
            }
        }
        made->m_SizeBits = k_Layout.m_Size * 8;
        made->m_AlignBits = static_cast<uint32_t>(k_Layout.m_Align * 8);
        m_DebugTypesOpen.erase(k_Key);
    }
    // Everything else stays Opaque (an unsized `T[]` referent only reached through a view).
    // Overwrite: a recursive use may have cached an entry first; the outer one is complete.
    m_DebugTypes[k_Key] = made;
    return made;
}

void Backend::DebugVariable(const std::string& name, size_t at, const Type& type, Ref storage, unsigned argument)
{
    if (m_Options.m_Debug != LoweringOptions::Debug::Full || m_Fn.Ended() || !storage)
    {
        return;
    }
    Ref targetStorage = storage;
    std::optional<uint64_t> derefOffset;
    if (m_AsyncFrame && m_AsyncFrame->m_SelfSlot)
    {
        if (const auto k_It = m_AsyncFrame->m_SlotFieldIndices.find(storage.m_P);
            k_It != m_AsyncFrame->m_SlotFieldIndices.end())
        {
            const auto k_OpDebug = DebugType(m_AsyncFrame->m_OpType);
            if (k_OpDebug && k_It->second < k_OpDebug->m_Members.size())
            {
                targetStorage = m_AsyncFrame->m_SelfSlot;
                derefOffset = k_OpDebug->m_Members[k_It->second].m_OffsetBits / 8;
            }
        }
    }
    const auto [k_Line, k_Column] = m_Source->Position(at);
    m_Sink.DebugVariable(name, k_Line, k_Column, *DebugType(type), targetStorage, argument, derefOffset);
    if (m_AsyncFrame)
    {
        // R9 step 4: a resume enters past the declaration; await_binding declares it again.
        m_AsyncFrame->m_Declared.push_back({name, at, type, targetStorage, derefOffset});
    }
}
} // namespace Agni::Lowering
