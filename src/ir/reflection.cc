#include "ir/reflection.h"

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string>

#include "ir/builder.h"
#include "ir/checked_shape.h"
#include "ir/record_layout.h"
#include "ir/type_shape.h"
#include "model/Annotation.hpp"
#include "model/Declarations.hpp"
#include "model/Display.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/TypeName.hpp"
#include "target.hpp"

namespace Agni {

std::string ReflectTypeName(const Type& t) {
  const std::string shown = display_type(t);
  std::string out;
  out.reserve(shown.size());
  for (size_t i = 0; i < shown.size(); ++i) {
    if (shown[i] == '.' && i > 0 && i + 1 < shown.size() &&
        (std::isalnum(static_cast<unsigned char>(shown[i - 1])) ||
         shown[i - 1] == '_') &&
        (std::isalnum(static_cast<unsigned char>(shown[i + 1])) ||
         shown[i + 1] == '_')) {
      out += "::";
    } else {
      out += shown[i];
    }
  }
  return out;
}

// L-7 slice 1 (D1052, D1053): std::reflect's closed FieldKind code of `t`
// (FieldKind order in stdlib/std/reflect.agni); isize / usize are the
// fixed-width kind of the target pointer width.
uint32_t ReflectKind(const Program& program, const Type& t) {
  if (t.form == Type::Array) {
    return 13;
  }
  if (t.pointer() || t.c_fn_pointer() || t.reference()) {
    return 14;
  }
  if (t.form != Type::Named) {
    return 15;
  }
  const bool wide = !program.target || program.target->pointer_bits == 64;
  static const std::map<std::string, uint32_t, std::less<>> scalars = {
      {"bool", 0}, {"i8", 1},  {"i16", 2},  {"i32", 3},
      {"i64", 4},  {"u8", 5},  {"u16", 6},  {"u32", 7},
      {"u64", 8},  {"f32", 9}, {"f64", 10}, {"c_char", 1},
  };
  if (const auto found = scalars.find(t.name); found != scalars.end()) {
    return found->second;
  }
  if (t.name == "isize") {
    return wide ? 4 : 3;
  }
  if (t.name == "usize") {
    return wide ? 8 : 7;
  }
  if (program.structures->contains(t.name)) {
    return 11;
  }
  if (program.enumerations->contains(t.name)) {
    return 12;
  }
  return 15;
}
// L-7 slice 1 (D1053): the runtime descriptor of `reflect struct` `t` as static
// text walked by std::reflect: `name NUL size NUL align NUL`, then per `pub`
// field `name NUL offset NUL size NUL kind NUL optional NUL link NUL` (decimal
// numbers, FieldKind codes; optional = 1 for an `X?` field; link = its
// `@link::name` or empty). Private fields are absent (spec 13). Else nullopt
// with the E0102 reason in `why`.
std::optional<std::string> ReflectDescriptor(const Program& program,
                                             const Type& t, std::string& why) {
  const auto found = t.form == Type::Named ? program.structures->find(t.name)
                                           : program.structures->end();
  if (found == program.structures->end() || !found->second->reflect) {
    why = display_diagnostic_type(program, t) +
          " is not a reflect struct; declare `reflect struct`";
    return std::nullopt;
  }
  const Structure& structure = *found->second;
  if (structure.c_union || layout::HasBitfields(structure)) {
    why = "reflect struct " + display_diagnostic_type(program, t) +
          " has no byte offset per field (a `c union` or bitfields); v1 "
          "reflects plain fields";
    return std::nullopt;
  }
  lowering::IrTypes types;
  std::set<std::string> open;
  const auto laid = CheckedIrShape(types, program, t, open);
  if (!laid) {
    why = "reflect struct " + display_diagnostic_type(program, t) +
          " has no layout here";
    return std::nullopt;
  }
  const uint64_t total_size = types.alloc_size(*laid);
  const uint64_t total_align = types.alignment(*laid);
  if (types.has_error()) {
    why = std::string(types.error());
    return std::nullopt;
  }
  std::string text = structure.name;
  text += '\0';
  text += std::to_string(total_size) + '\0';
  text += std::to_string(total_align) + '\0';
  for (size_t i = 0; i < structure.fields.size(); ++i) {
    const Field& field = structure.fields[i];
    if (!field.public_symbol) {
      continue;
    }
    std::set<std::string> field_open;
    const auto shape = CheckedIrShape(types, program, field.type, field_open);
    text += field.name + '\0';
    const auto field_offset = lowering::FieldOffset(types, *laid, {i});
    if (!field_offset) {
      why = std::string(types.error());
      return std::nullopt;
    }
    const uint64_t field_size = shape ? types.alloc_size(*shape) : 0;
    if (types.has_error()) {
      why = std::string(types.error());
      return std::nullopt;
    }
    text += std::to_string(*field_offset) + '\0';
    text += std::to_string(field_size) + '\0';
    text += std::to_string(ReflectKind(program, field.type)) + '\0';
    // L-7 slice 2: `1` when the field is an optional `X?`, then its
    // `@link::name` text (empty without one), for std::dylib's symbol tables.
    text += field.type.form == Type::Optional ? "1" : "0";
    text += '\0';
    for (const auto& a : field.annotations) {
      if (a.space == "link" && a.name == "name" && a.text) {
        // L-7 s2 review: the text sits between NULs, so a NUL (or any
        // non-C-identifier) would shift std::reflect's walk; a link name is a C
        // symbol anyway.
        const std::string& sym = *a.text;
        const bool identifier =
            !sym.empty() && !std::isdigit(static_cast<unsigned char>(sym[0])) &&
            std::ranges::all_of(sym, [](char c) {
              const auto u = static_cast<unsigned char>(c);
              return u < 0x80 && (std::isalnum(u) || c == '_');
            });
        if (!identifier) {
          why =
              "field `" + field.name + "` of reflect struct " +
              display_diagnostic_type(program, t) +
              " has `@link::name` text that is not a plain ASCII C identifier";
          return std::nullopt;
        }
        text += sym;
      }
    }
    text += '\0';
  }
  return text;
}

}  // namespace Agni
