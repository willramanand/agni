#include "ir/TypeShape.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "ir/Builder.hpp"
#include "ir/RecordLayout.hpp"
#include "model/Declarations.hpp"
#include "model/Program.hpp"
#include "model/StorageLayout.hpp"
#include "model/Type.hpp"

namespace Agni::Lowering {

std::optional<IrType> IrShape(IrTypes& types, const Type& t,
                              const NamedShape& named, bool sized_only) {
  auto part = [&](const Type& inner) {
    return IrShape(types, inner, named, sized_only);
  };
  if (t.m_Form == Type::Form::Result) {
    std::vector<IrType> value;
    if (t.m_Element->m_Name != "void") {
      auto ok = part(*t.m_Element);
      if (!ok) {
        return std::nullopt;
      }
      value.push_back(*ok);
    }
    auto error = part(*t.m_Error);
    if (!error) {
      return std::nullopt;
    }
    return types.literal({types.i32(), types.literal(value, false),
                          types.literal({*error}, false)},
                         true);
  }
  if (t.Slice()) {
    return types.slice_type();
  }
  if (t.InterfaceReference() || (t.m_Form == Type::Form::Owner && t.m_Element &&
                                  t.m_Element->m_Form == Type::Form::Interface)) {
    return types.fat_ptr_type();  // R4d d1: {data, vtable}
  }
  // H4.2c (D889): `T*?` is one pointer word, None = null (Type::null_niche).
  if (t.Reference() || t.m_Form == Type::Form::Owner || t.Pointer() || t.FnPointer() ||
      t.NullNiche()) {
    return types.ptr();
  }
  if (t.m_Form == Type::Form::Array || t.m_Form == Type::Form::Optional) {
    if (t.m_Form == Type::Form::Array && sized_only && t.m_Length == Type::k_Unsized) {
      return std::nullopt;
    }
    auto element = part(*t.m_Element);
    if (!element) {
      return std::nullopt;
    }
    return t.m_Form == Type::Form::Array ? types.array(t.m_Length, *element)
                                 : types.literal({types.i1(), *element}, true);
  }
  if (t.m_Form != Type::Form::Named) {
    return std::nullopt;
  }
  // f32 / f64 report bits() too, so the floats go first; bits() runs once.
  if (t.m_Name == "f32") {
    return types.f32();
  }
  if (t.m_Name == "f64") {
    return types.f64();
  }
  if (t.m_Name == "f16") {
    return types.f16();
  }
  if (t.m_Name == "bf16") {
    return types.bf16();
  }
  if (const int bits = t.Bits()) {
    return types.integer(static_cast<unsigned>(bits));
  }
  if (t.Simd()) {
    return types.vector(t.m_Length, *part(*t.m_Element));  // H7.3: `<N x T>`
  }
  return named(t);
}
namespace {
// H3.1b3 (D701): `c union` body (ir/type_shape.h NamedBody). The integer head
// carries the alignment (i8 .. i128 align 1 .. 16 on every target.cpp
// datalayout) and covers every byte with the tail, so a by-value copy (leaves)
// moves all bytes whichever member was written.
std::optional<IrType> UnionBody(IrTypes& types, const Structure& structure,
                                const NamedShape& field,
                                std::vector<IrType>* union_members) {
  std::vector<IrType> members;
  std::vector<StorageLayout> sizes;
  members.reserve(structure.m_Fields.size());
  sizes.reserve(structure.m_Fields.size());
  for (const auto& member : structure.m_Fields) {
    auto value = field(member.m_Type);
    if (!value) {
      return std::nullopt;
    }
    const uint64_t member_size = types.alloc_size(*value);
    const uint64_t member_align = types.alignment(*value);
    if (types.has_error()) {
      return std::nullopt;
    }
    members.push_back(*value);
    sizes.push_back(Layout::FieldAligned(
        {member_size, member_align},
        Layout::RecordAlignment(member.m_Annotations)));
  }
  const auto whole = Layout::Aligned(
      Layout::UnionOf(sizes), Layout::RecordAlignment(structure.m_Annotations));
  std::vector<IrType> fields;
  if (whole.m_Size > 0) {
    const uint64_t head = std::min<uint64_t>(whole.m_Align, 16);
    fields.push_back(types.integer(static_cast<unsigned>(head * 8)));
    if (whole.m_Size > head) {
      fields.push_back(types.array(whole.m_Size - head, types.i8()));
    }
  }
  if (whole.m_Align > (fields.empty() ? 1 : 16)) {
    fields.push_back(types.align_marker(whole.m_Align));
  }
  if (union_members) {
    *union_members = std::move(members);
  }
  return types.literal(fields, false);
}
}  // namespace
std::optional<IrType> NamedBody(IrTypes& types, const Program& program,
                                std::string_view name, const NamedShape& field,
                                std::vector<IrType>* union_members) {
  const std::string key(name);
  auto fields_of = [&](const auto& list, std::vector<IrType>& out) {
    out.reserve(out.size() + list.size());
    for (const auto& member : list) {
      auto value = field(member.m_Type);
      if (!value) {
        return false;
      }
      out.push_back(*value);
    }
    return true;
  };
  if (program.m_Enumerations) {
    if (auto found = program.m_Enumerations->find(key);
        found != program.m_Enumerations->end()) {
      if (found->second->m_ReprType) {
        return field(*found->second->m_ReprType);
      }
      std::vector<IrType> fields{types.i32()};
      for (const auto& variant : found->second->m_Variants) {
        std::vector<IrType> payload;
        if (!fields_of(variant.m_Fields, payload)) {
          return std::nullopt;
        }
        fields.push_back(types.literal(payload, false));
      }
      return types.literal(fields, true);
    }
  }
  if (program.m_Structures) {
    if (auto found = program.m_Structures->find(key);
        found != program.m_Structures->end()) {
      if (found->second->m_CUnion) {
        return UnionBody(types, *found->second, field, union_members);
      }
      if (found->second->m_Distinct) {
        return field(found->second->m_Fields[0].m_Type);  // H3.1c: T's own shape
      }
      if (Layout::HasBitfields(*found->second)) {
        // H3.3a slice 1: a bitfield record is its engine bytes `[size x i8]` +
        // an alignment marker (field access lands in slice 2, E0901 until
        // then).
        std::vector<StorageLayout> own;
        own.reserve(found->second->m_Fields.size());
        for (const auto& member : found->second->m_Fields) {
          auto value = field(member.m_Type);
          if (!value) {
            return std::nullopt;
          }
          const uint64_t member_size = types.alloc_size(*value);
          const uint64_t member_align = types.alignment(*value);
          if (types.has_error()) {
            return std::nullopt;
          }
          own.push_back(Layout::FieldLayout(
              {member_size, member_align},
              *found->second, member, *program.m_Target));
        }
        const auto whole = Layout::Aligned(
            Layout::CStructPlaces(*found->second, own, *program.m_Target).whole,
            Layout::RecordAlignment(found->second->m_Annotations));
        // Integer head + byte tail like union_body, so by-value copies have
        // leaves.
        std::vector<IrType> bytes;
        const uint64_t head = std::min<uint64_t>(whole.m_Align, 16);
        bytes.push_back(types.integer(static_cast<unsigned>(head * 8)));
        if (whole.m_Size > head) {
          bytes.push_back(types.array(whole.m_Size - head, types.i8()));
        }
        if (whole.m_Align > 16) {
          bytes.push_back(types.align_marker(whole.m_Align));
        }
        return types.literal(bytes, false);
      }
      std::vector<IrType> fields;
      fields.reserve(found->second->m_Fields.size());
      const auto cap = Layout::PackedCap(found->second->m_Annotations);
      for (const auto& member : found->second->m_Fields) {
        auto value = field(member.m_Type);
        if (!value) {
          return std::nullopt;
        }
        // H3.1b2: a field `@layout::align(N)` above its natural alignment puts
        // a zero-byte marker right before it, so LLVM places it at the next
        // multiple of N; IrTypes::physical maps field numbers past the markers
        // (D698).
        const auto natural = types.alignment(*value);
        if (types.has_error()) {
          return std::nullopt;
        }
        // H3.2b: the engine's per-target rule (src/ir/record_layout.h
        // FieldAlignment, L13).
        const auto want = Layout::FieldAlignment(natural, *found->second,
                                                 member, *program.m_Target);
        if (cap != 0 && natural > cap) {
          // H3.2a (D708): a field above the pack cap becomes a `[S x i8]`
          // stand-in at the engine's alignment (a marker before it when > 1);
          // LLVM's own layout then equals the engine's and field access uses
          // the field's shape (IrTypes::set_packed).
          if (want > 1) {
            fields.push_back(types.align_marker(want));
          }
          const uint64_t member_size = types.alloc_size(*value);
          if (types.has_error()) {
            return std::nullopt;
          }
          fields.push_back(types.array(member_size, types.i8()));
          continue;
        }
        if (want > natural) {
          fields.push_back(types.align_marker(want));
        }
        fields.push_back(*value);
      }
      // H3.1b: an alignment above the natural one ends the body with a
      // zero-byte marker (src/ir/record_layout.h); at or below it (L2) the body
      // is today's, no IR change.
      const auto raise = Layout::RecordAlignment(found->second->m_Annotations);
      const auto current_align = types.alignment(types.literal(fields, false));
      if (types.has_error()) {
        return std::nullopt;
      }
      if (raise > current_align) {
        fields.push_back(types.align_marker(raise));
      }
      return types.literal(fields, false);
    }
  }
  return std::nullopt;
}
std::optional<uint64_t> FieldOffset(IrTypes& types, IrType shape,
                                    const std::vector<size_t>& indices) {
  uint64_t offset = 0;
  for (const size_t logical : indices) {
    if (!shape) {
      types.fail_null_type();
      return std::nullopt;
    }
    const auto* body = types.fields(shape);
    const size_t index = body ? types.physical(shape, logical) : logical;
    if (!body || index >= body->size()) {
      types.fail("internal error: IR type mismatch: no field " +
                 std::to_string(index) + " in " + shape.text());
      return std::nullopt;
    }
    uint64_t at = 0;
    for (size_t i = 0; i <= index; ++i) {
      const uint64_t align = types.alignment((*body)[i]);
      if (types.has_error() || align == 0) {
        return std::nullopt;
      }
      at = (at + align - 1) / align * align;
      if (i < index) {
        const uint64_t size = types.alloc_size((*body)[i]);
        if (types.has_error()) {
          return std::nullopt;
        }
        at += size;
      }
    }
    offset += at;
    shape = (*body)[index];
  }
  return offset;
}

}  // namespace Agni::Lowering
