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

namespace Agni::Lowering {
namespace {
uint64_t align_up(uint64_t value, uint64_t align) {
    return align <= 1 ? value : (value + align - 1) / align * align;
}
} // namespace

std::shared_ptr<const DebugType> Backend::debug_type(const Type& type) {
    if (!type.m_Spelling.Empty() && type.m_Form == Type::Form::Named) {
        // An alias: a typedef named as written, over the aliased type.
        Type target = type;
        target.m_Spelling.Clear();
        auto key = "alias " + type.m_Spelling + " = " + DisplayType(target);
        if (auto found = debug_types.find(key); found != debug_types.end()) {
            return found->second;
        }
        auto made = std::make_shared<DebugType>();
        made->kind = DebugType::Typedef;
        made->key = key;
        made->name = DisplayName(type.m_Spelling);
        made->target = debug_type(target);
        made->size_bits = made->target->size_bits;
        made->align_bits = made->target->align_bits;
        debug_types.emplace(key, made);
        return made;
    }
    auto key = DisplayType(type);
    if (auto found = debug_types.find(key); found != debug_types.end()) {
        return found->second;
    }
    const auto layout = storage_layout(program, type);
    auto made = std::make_shared<DebugType>();
    made->key = key;
    made->name = key;
    made->size_bits = layout.m_Size * 8;
    made->align_bits = static_cast<uint32_t>(layout.m_Align * 8);
    // The target of `&T` / `own T`: a struct / enum still being described is a Forward to it
    // (recursive types; the sink forward-declares it and replaces the declaration once done).
    const auto pointee = [&](const Type& element) -> std::shared_ptr<const DebugType> {
        if (element.m_Form == Type::Form::Named) {
            // An alias of an open struct / enum is the open type too (`type Link = Node`).
            Type stripped = element;
            stripped.m_Spelling.Clear();
            if (auto open = debug_types_open.find(DisplayType(stripped));
                open != debug_types_open.end()) {
                auto forward = std::make_shared<DebugType>();
                forward->kind = DebugType::Forward;
                forward->key = open->first;
                forward->name = open->second->name;
                forward->size_bits = open->second->size_bits;
                forward->align_bits = open->second->align_bits;
                forward->definition = open->second;
                return forward;
            }
        }
        return debug_type(element);
    };
    // The tag of an enum / optional / result: an enumeration of `bits` named `name`.
    const auto tag = [&](const std::string& tag_key, const std::string& name, uint64_t bits,
                         std::vector<std::pair<std::string, int64_t>> enumerators) {
        if (auto found = debug_types.find(tag_key); found != debug_types.end()) {
            return found->second;
        }
        auto made_tag = std::make_shared<DebugType>();
        made_tag->kind = DebugType::Enumeration;
        made_tag->key = tag_key;
        made_tag->name = name;
        made_tag->size_bits = bits;
        made_tag->align_bits = static_cast<uint32_t>(bits);
        made_tag->enumerators = std::move(enumerators);
        std::shared_ptr<const DebugType> shared = made_tag;
        debug_types.emplace(tag_key, shared);
        return shared;
    };
    // Members laid out naturally after `offset` bytes (struct fields, variant payloads).
    const auto record = [&](DebugType& into, const std::vector<Field>& fields,
                            const Structure* owner) {
        uint64_t offset = 0, align = 1;
        // H3.3a: a bitfield record's members at the engine's places (bit offsets).
        if (owner && Layout::HasBitfields(*owner)) {
            std::vector<StorageLayout> own;
            own.reserve(fields.size());
            for (const auto& field : fields) {
                own.push_back(Layout::FieldLayout(storage_layout(program, field.m_Type), *owner,
                                                   field, *program.m_Target));
            }
            const auto places = Layout::CStructPlaces(*owner, own, *program.m_Target);
            for (size_t i = 0; i < fields.size(); ++i) {
                const auto& at = places.fields[i];
                const uint64_t bit = at.byte_offset * 8 + at.bit_offset;
                auto member_type = debug_type(fields[i].m_Type);
                uint64_t storage = 0;
                if (at.bit_width != 0) {
                    // Itanium + MSVC never straddle an aligned unit of the declared type.
                    const uint64_t unit = std::max<uint64_t>(member_type->size_bits, 8);
                    storage = bit / unit * unit;
                }
                into.members.push_back(
                    {fields[i].m_Name, bit, std::move(member_type), at.bit_width, storage});
            }
            const auto whole =
                Layout::Aligned(places.whole, Layout::RecordAlignment(owner->m_Annotations));
            into.size_bits = whole.m_Size * 8;
            into.align_bits = static_cast<uint32_t>(whole.m_Align * 8);
            return;
        }
        for (size_t i = 0; i < fields.size(); ++i) {
            const auto natural = storage_layout(program, fields[i].m_Type);
            const auto field_layout =
                owner ? Layout::FieldLayout(natural, *owner, fields[i], *program.m_Target)
                      : Layout::FieldAligned(natural,
                                              Layout::RecordAlignment(fields[i].m_Annotations));
            offset = align_up(offset, field_layout.m_Align);
            align = std::max<uint64_t>(align, field_layout.m_Align);
            auto name = fields[i].m_Name.empty() ? "_" + std::to_string(i) : fields[i].m_Name;
            into.members.push_back({std::move(name), offset * 8, debug_type(fields[i].m_Type)});
            offset += field_layout.m_Size;
        }
        into.size_bits = align_up(offset, align) * 8;
        into.align_bits = static_cast<uint32_t>(align * 8);
    };
    if (type.Slice()) {
        // H1.2c: a view `Slice<T>` / `SliceMut<T>` is `{ptr: *T, len: usize}` as stored; a
        // debugger reads the elements through `ptr` (`view.ptr[0]`).
        made->kind = DebugType::Struct;
        const Type element = *type.m_Element->m_Element;
        auto pointer = std::make_shared<DebugType>();
        pointer->kind = DebugType::Pointer;
        pointer->key = "crux.view.ptr " + DisplayType(element);
        pointer->name = "*" + DisplayType(element);
        pointer->target = debug_type(element);
        pointer->size_bits = 64;
        pointer->align_bits = 64;
        made->members.push_back({"ptr", 0, pointer});
        made->members.push_back({"len", 64, debug_type(Type("usize"))});
    } else if (type.InterfaceReference() || (type.m_Form == Type::Form::Owner && type.m_Element &&
                                              type.m_Element->m_Form == Type::Form::Interface)) {
        // R4d d1: `&I` = `{data: *u8, vtable: *u8}` (the referent's type is erased).
        made->kind = DebugType::Struct;
        for (const char* part : {"data", "vtable"}) {
            auto pointer = std::make_shared<DebugType>();
            pointer->kind = DebugType::Pointer;
            pointer->key = "crux.dyn.ptr";
            pointer->name = "*u8";
            pointer->target = debug_type(Type("u8"));
            pointer->size_bits = 64;
            pointer->align_bits = 64;
            made->members.push_back({part, made->members.empty() ? 0u : 64u, pointer});
        }
    } else if (type.m_Form == Type::Form::Array && type.m_Length != Type::k_Unsized) {
        // H1.2c: `T[N]` = N elements of T (DW_TAG_array_type / LF_ARRAY with one subrange).
        made->kind = DebugType::Array;
        made->target = debug_type(*type.m_Element);
        made->count = type.m_Length;
    } else if (type.Reference()) {
        made->kind = DebugType::Reference;
        made->mutable_reference = type.m_Form == Type::Form::MutableReference;
        made->target = pointee(*type.m_Element);
        made->size_bits = 64;
        made->align_bits = 64;
    } else if (type.FnPointer()) {
        // R4d d2: a code pointer, shown as `void*` (no subroutine debug type yet).
        made->kind = DebugType::Pointer;
        made->target = pointee(Type{"void"});
        made->size_bits = 64;
        made->align_bits = 64;
    } else if (type.m_Form == Type::Form::Owner || type.Pointer()) {
        made->kind = DebugType::Pointer;
        made->target = pointee(*type.m_Element);
        made->size_bits = 64;
        made->align_bits = 64;
    } else if (type.NullNiche()) {
        // H4.2c (D889): one pointer word, None = null; shown as the pointer (0x0 = none).
        made->kind = DebugType::Pointer;
        made->target =
            type.m_Element->Pointer() ? pointee(*type.m_Element->m_Element) : pointee(Type{"void"});
        made->size_bits = 64;
        made->align_bits = 64;
    } else if (type.m_Form == Type::Form::Optional) {
        // D296: `{tag: none | some (u8), value: T}` as stored (i1 tag, natural layout).
        made->kind = DebugType::Struct;
        // D501: named `Optional<T>` (not `T?`) so one natvis wildcard entry and the lldb / gdb
        // name regexes match every optional, like `Result<T, E>` / `Slice<T>`.
        // A nested optional names the inner one the same way: `Optional<Optional<i32>>`.
        const Type* innermost = type.m_Element.get();
        size_t depth = 1;
        while (innermost->m_Form == Type::Form::Optional) {
            ++depth;
            innermost = innermost->m_Element.get();
        }
        made->name.clear();
        for (size_t i = 0; i < depth; ++i) {
            made->name += "Optional<";
        }
        made->name += DisplayType(*innermost) + std::string(depth, '>');
        made->members.push_back(
            {"tag", 0, tag("crux.optional.tag", "OptionalTag", 8, {{"none", 0}, {"some", 1}})});
        const auto element = storage_layout(program, *type.m_Element);
        made->members.push_back(
            {"value", align_up(1, element.m_Align) * 8, debug_type(*type.m_Element)});
    } else if (type.m_Form == Type::Form::Result) {
        // D296: `{tag: ok | err (u32), ok: T, err: E}`; both payloads have their own storage.
        made->kind = DebugType::Struct;
        made->members.push_back(
            {"tag", 0, tag("crux.result.tag", "ResultTag", 32, {{"ok", 0}, {"err", 1}})});
        uint64_t offset = 4;
        const auto element = storage_layout(program, *type.m_Element);
        offset = align_up(offset, element.m_Align);
        if (type.m_Element->m_Name != "void") {
            made->members.push_back({"ok", offset * 8, debug_type(*type.m_Element)});
        }
        offset += element.m_Size;
        const auto error = storage_layout(program, *type.m_Error);
        offset = align_up(offset, error.m_Align);
        made->members.push_back({"err", offset * 8, debug_type(*type.m_Error)});
    } else if (type.m_Form == Type::Form::Named && type.Floating()) {
        made->kind = DebugType::Float;
    } else if (type.m_Form == Type::Form::Named && type.m_Name == "bool") {
        made->kind = DebugType::Boolean;
    } else if (type.m_Form == Type::Form::Named && type.m_Name == "char") {
        made->kind = DebugType::Character;
    } else if (type.m_Form == Type::Form::Named && type.Integer()) {
        made->kind = type.SignedInt() ? DebugType::Signed : DebugType::Unsigned;
    } else if (type.m_Form == Type::Form::Named && program.m_Enumerations &&
               program.m_Enumerations->count(type.m_Name.Str()) != 0) {
        const auto& enumeration = *program.m_Enumerations->at(type.m_Name.Str());
        std::vector<std::pair<std::string, int64_t>> enumerators;
        bool payload = false;
        for (size_t i = 0; i < enumeration.m_Variants.size(); ++i) {
            const int64_t disc =
                enumeration.m_Variants[i].m_HasDiscriminant
                    ? static_cast<int64_t>(enumeration.m_Variants[i].m_DiscriminantValue)
                    : static_cast<int64_t>(i);
            enumerators.emplace_back(enumeration.m_Variants[i].m_Name, disc);
            payload = payload || !enumeration.m_Variants[i].m_Fields.empty();
        }
        if (!payload) {
            // A C-like enum or integer-backed fieldless enum.
            made->kind = DebugType::Enumeration;
            made->enum_signed = enumeration.m_ReprType && enumeration.m_ReprType->SignedInt();
            made->enumerators = std::move(enumerators);
        } else {
            // D296: `{tag, <Variant>: {fields}...}` with each payload at its own offset (the
            // storage does not overlap payloads, so D74's union would misplace them).
            made->kind = DebugType::Struct;
            debug_types_open.emplace(key, made.get());
            made->members.push_back(
                {"tag", 0, tag(key + "::tag", made->name + "::tag", 32, std::move(enumerators))});
            uint64_t offset = 4;
            for (const auto& variant : enumeration.m_Variants) {
                auto body = std::make_shared<DebugType>();
                body->kind = DebugType::Struct;
                body->key = key + "::" + variant.m_Name;
                body->name = body->key;
                record(*body, variant.m_Fields, nullptr);
                offset = align_up(offset, body->align_bits / 8);
                if (!variant.m_Fields.empty()) {
                    made->members.push_back({variant.m_Name, offset * 8, body});
                }
                offset += body->size_bits / 8;
            }
            debug_types_open.erase(key);
        }
    } else if (type.m_Form == Type::Form::Named && program.m_Structures &&
               program.m_Structures->count(type.m_Name.Str()) != 0) {
        made->kind = DebugType::Struct;
        const auto& structure = *program.m_Structures->at(type.m_Name.Str());
        debug_types_open.emplace(key, made.get());
        record(*made, structure.m_Fields, &structure);
        if (structure.m_CUnion) {
            for (auto& member : made->members) {
                member.offset_bits = 0; // H3.1b3: overlapping members (DWARF union kind: debt)
            }
        }
        made->size_bits = layout.m_Size * 8;
        made->align_bits = static_cast<uint32_t>(layout.m_Align * 8);
        debug_types_open.erase(key);
    }
    // Everything else stays Opaque (an unsized `T[]` referent only reached through a view).
    // Overwrite: a recursive use may have cached an entry first; the outer one is complete.
    debug_types[key] = made;
    return made;
}

void Backend::debug_variable(const std::string& name, size_t at, const Type& type, Ref storage,
                             unsigned argument) {
    if (options.debug != LoweringOptions::Debug::Full || fn.ended() || !storage) {
        return;
    }
    const auto [line, column] = source->Position(at);
    sink.debug_variable(name, line, column, *debug_type(type), storage, argument);
    if (async_frame) {
        // R9 step 4: a resume enters past the declaration; await_binding declares it again.
        async_frame->declared.push_back({name, at, type, storage});
    }
}
} // namespace Agni::Lowering
