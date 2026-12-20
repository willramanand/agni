#include "sema/generics/PlainBounds.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "ir/builder.h"
#include "ir/checked_shape.h"
#include "ir/data_layout.h"
#include "ir/record_layout.h"
#include "ir/type_shape.h"
#include "language/Capabilities.hpp"
#include "model/Declarations.hpp"
#include "model/Display.hpp"
#include "model/GenericParam.hpp"
#include "model/Program.hpp"
#include "model/StorageLayout.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "sema/AssociatedTypes.hpp"
#include "sema/generics/ParameterLookup.hpp"
#include "sema/types/Facts.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"

namespace Agni {

std::string LocateDeclSpan(const Program& program, const std::string& module,
                           Span span) {
  if (span.m_Start >= span.m_End) {
    return {};
  }
  for (const auto& unit : program.m_Units) {
    if (unit && unit->m_Module.m_Name == module &&
        span.m_End <= unit->m_Source->m_Text.size()) {
      const Location loc = unit->m_Source->Locate(span);
      return loc.m_File + ":" + std::to_string(loc.m_Start.first) + ":" +
             std::to_string(loc.m_Start.second);
    }
  }
  return {};
}

// H2.3b (spec section 15 Raw memory rule 7, D672): whether every bit pattern of
// `t` is a valid value. Plain = integers, floats, sized arrays of Plain,
// structs (incl. instances) of all-Plain fields with no padding bytes and no
// destructor; a type parameter is Plain when bounded `T: Plain`. Not Plain:
// bool, char, enums, pointers, references, owners, optionals, results, views,
// void. Inferred from the layout the interface already carries (D673). Explain
// why `t` is not Plain for E0832 (D-C99, editors show it on hover); valid
// subtrees short-circuit in O(1) via TypeCapabilities().
bool PlainRule(const Program& program, const Type& t,
               std::set<std::string>& open, std::string* why) {
  if (TypeCapabilities(program, t).m_Plain) {
    return true;
  }
  // Reason text is built only when asked.
  const auto fail = [&](auto&& reason) {
    if (why) {
      *why = reason();
    }
    return false;
  };
  const auto shown = [&] {
    return "`" + DisplayDiagnosticType(program, t) + "`";
  };
  switch (t.m_Form) {
    case Type::Form::Parameter:
      if (const auto* q =
              projection_parts(t) ? ScopeTypeParameter(program, t) : nullptr;
          q && q->m_PlainBound) {
        return true;
      }
      return fail([&] {
        return shown() + " has no `" + DisplayDiagnosticType(program, t) +
               ": Plain` bound";
      });
    case Type::Form::Array: {
      if (t.m_Length == Type::k_Unsized) {
        return fail([&] { return "an unsized array view"; });
      }
      std::string inner;
      if (PlainRule(program, *t.m_Element, open, why ? &inner : nullptr)) {
        return true;
      }
      return fail([&] { return "its element " + inner; });
    }
    case Type::Form::Pointer:
    case Type::Form::ConstPointer:
      return fail([&] {
        return shown() + " is a pointer (not every address is valid)";
      });
    case Type::Form::SharedReference:
    case Type::Form::MutableReference:
      return fail([&] { return shown() + " is a reference"; });
    case Type::Form::Interface:
      // R4d d1: only ever behind a reference, never a value of its own.
      return fail([&] { return shown() + " is an interface"; });
    case Type::Form::FnPointer:
      // R4d d2: not every address is a function (as for raw pointers).
      return fail([&] { return shown() + " is a function pointer"; });
    case Type::Form::Owner:
      return fail([&] { return shown() + " is an owner"; });
    case Type::Form::Optional:
      return fail([&] {
        return shown() + " is an optional (its tag has invalid bit patterns)";
      });
    case Type::Form::Result:
      return fail([&] { return shown() + " is a result"; });
    case Type::Form::Tuple:
      return fail([&] { return shown() + " is unresolved"; });
    case Type::Form::Named:
      break;
  }
  if (t.Integer() || t.Floating()) {
    return true;
  }
  if (t.Simd()) {
    // H7.3 (D-H7.2): Plain iff no tail padding (`Simd<f32, 3>` is 16 bytes, 12
    // of data).
    if (SimdLayout(t).m_Size * 8 ==
        t.m_Length * static_cast<uint64_t>(t.m_Element->Bits())) {
      return true;
    }
    return fail([&] {
      return shown() + " has tail padding (" + std::to_string(t.m_Length) +
             " lanes in " + std::to_string(SimdLayout(t).m_Size) + " bytes)";
    });
  }
  const std::string name = t.m_Name.Str();
  if (name == "bool") {
    return fail([&] { return "`bool` has only 2 valid bit patterns"; });
  }
  if (name == "char") {
    return fail([&] {
      return "`char` bit patterns above 0x10FFFF or in the surrogate range are "
             "invalid";
    });
  }
  if (name == "void") {
    return fail([&] { return "`void` has no bytes"; });
  }
  // D680: a never-dropped `Uninit<T>` holds poison until assume_init: never
  // Plain, so safe bitcast / bytes_of cannot read it.
  if (t.m_Traits && t.m_Traits->m_NeverDrops) {
    return fail([&] {
      return shown() + " may hold uninitialized bytes until assume_init";
    });
  }
  if (t.m_Traits && t.m_Traits->m_Parametric) {
    return fail([&] {
      return shown() +
             " depends on a type parameter (only concrete instances can be "
             "Plain)";
    });
  }
  if (!program.m_Structures ||
      program.m_Structures->find(name) == program.m_Structures->end()) {
    return fail([&] {
      return shown() +
             " is not a struct of Plain fields (enums, views and interfaces "
             "have "
             "invalid bit patterns)";
    });
  }
  const auto& structure = *program.m_Structures->find(name)->second;
  const auto* root = structure.m_InstanceOf ? structure.m_InstanceOf : &structure;
  if (root->m_NotCopy) {
    return fail([&] {
      const std::string at =
          LocateDeclSpan(program, root->m_ModuleName, root->m_NotCopySpan);
      return shown() + " opted out of Copy" +
             (at.empty() ? std::string() : " at " + at);
    });
  }
  if (program.m_StrictCapabilityPromises && root->m_PublicSymbol &&
      !root->m_Tuple && !root->m_PromisedPlain) {
    return fail(
        [&] { return shown() + " is a public type without `impl Plain`"; });
  }
  if (structure.m_Destructor) {
    return fail([&] { return shown() + " has a destructor"; });
  }
  if (structure.m_CUnion) {
    // H3.1b3: bytes past the written member are undefined (no padding-free
    // proof).
    return fail([&] { return shown() + " is a c union (members overlap)"; });
  }
  if (!open.insert(name).second) {
    return fail([&] { return shown() + " contains itself by value"; });
  }
  lowering::IrTypes types;
  uint64_t packed = 0;
  std::vector<uint64_t> sizes;
  for (const auto& field : structure.m_Fields) {
    const auto named = [&] {
      return "field `" + field.m_Name + ": " +
             DisplayDiagnosticType(program, field.m_Type) + "`";
    };
    std::set<std::string> layout_open;
    const auto laid = CheckedIrShape(types, program, field.m_Type, layout_open);
    std::string inner;
    if (!PlainRule(program, field.m_Type, open, why ? &inner : nullptr)) {
      open.erase(name);
      return fail([&] {
        return named() +
               (inner.empty() ? std::string(" is not Plain") : ": " + inner);
      });
    }
    if (!laid) {
      open.erase(name);
      return fail([&] { return named() + " has no layout here"; });
    }
    sizes.push_back(types.alloc_size(*laid));
    packed += sizes.back();
  }
  open.erase(name);
  std::set<std::string> layout_open;
  const auto whole = CheckedIrShape(types, program, t, layout_open);
  if (!whole) {
    return fail([&] { return shown() + " has no layout here"; });
  }
  // Padding: all-Plain fields have none inside, so any gap shows as a larger
  // struct size.
  const uint64_t size = types.alloc_size(*whole);
  if (layout::HasBitfields(structure)) {
    // H3.3a: a bitfield record is Plain when its fields cover every bit.
    uint64_t bits = 0;
    for (size_t i = 0; i < structure.m_Fields.size(); ++i) {
      const auto width = layout::BitWidth(structure.m_Fields[i]);
      bits += width != 0 ? width : sizes[i] * 8;
    }
    if (bits == size * 8) {
      return true;
    }
    return fail([&] {
      return std::to_string(size * 8 - bits) +
             " padding bits (bitfield record)";
    });
  }
  if (size == packed) {
    return true;
  }
  if (!why) {
    return false;
  }
  // Walk the fields in offset order; the first gap is the reported one.
  std::vector<std::pair<uint64_t, size_t>> placed;
  placed.reserve(structure.m_Fields.size());
  for (size_t i = 0; i < structure.m_Fields.size(); ++i) {
    const auto field_offset = lowering::FieldOffset(types, *whole, {i});
    if (!field_offset) {
      std::fprintf(stderr, "internal error: %.*s\n",
                   static_cast<int>(types.error().size()),
                   types.error().data());
      std::fflush(stderr);
      std::abort();
    }
    placed.emplace_back(*field_offset, i);
  }
  std::sort(placed.begin(), placed.end());
  uint64_t end = 0;
  for (const auto& [offset, index] : placed) {
    if (offset > end) {
      return fail([&] {
        return "padding at offset " + std::to_string(end) + " (" +
               std::to_string(offset - end) + " bytes before field `" +
               structure.m_Fields[index].m_Name + "`)";
      });
    }
    end = std::max(end, offset + sizes[index]);
  }
  return fail([&] {
    return "padding at offset " + std::to_string(end) + " (" +
           std::to_string(size - end) + " trailing bytes)";
  });
}
bool PlainType(const Program& program, const Type& t) {
  return TypeCapabilities(program, t).m_Plain;
}
// c-raw-mem-ed3 (D-C99): why `t` is not Plain, for the E0832 message; empty
// when it is Plain.
std::string PlainFailure(const Program& program, const Type& t) {
  if (TypeCapabilities(program, t).m_Plain) {
    return {};
  }
  std::set<std::string> open;
  std::string why;
  PlainRule(program, t, open, &why);
  return why;
}
// The E0832 tail: ": <reason>" or nothing.
std::string PlainFailureTail(const Program& program, const Type& t) {
  const std::string reason = PlainFailure(program, t);
  return reason.empty() ? std::string() : ": " + reason;
}
// RF1.g (Rhift F-010, D-C370): `memory::c_zeroed<T>()` needs only "all-zero
// bytes are a valid T", not Plain: padding is allowed (nothing reads it), so
// are nullable pointers / fn pointers (zero = null), `c enum`s (open: any repr
// value), bool / char (zero = false / U+0000) and c unions of such members.
// Non-null pointers, references, owners, native enums, views and destructors
// are not. Returns the first failing reason, empty when zero-valid.
std::string ZeroValidFailure(const Program& program, const Type& t,
                             std::set<std::string>& open) {
  if (TypeCapabilities(program, t).m_ZeroValid) {
    return {};
  }
  const auto shown = [&] {
    return "`" + DisplayDiagnosticType(program, t) + "`";
  };
  switch (t.m_Form) {
    case Type::Form::Array:
      if (t.m_Length == Type::k_Unsized) {
        return "an unsized array view";
      }
      if (auto inner = ZeroValidFailure(program, *t.m_Element, open);
          !inner.empty()) {
        return "its element " + inner;
      }
      return {};
    case Type::Form::Optional:
      if (t.NullNiche()) {
        return {};  // `T*?` / `(extern C fn ..)?`: zero = None
      }
      return shown() + " is an optional (its tag has invalid bit patterns)";
    case Type::Form::Pointer:
    case Type::Form::ConstPointer:
    case Type::Form::FnPointer:
      return shown() + " is non-null (zero is not a valid value; use `" +
             DisplayDiagnosticType(program, t) + "?`)";
    case Type::Form::Named:
      break;
    default:
      return shown() + " has no all-zero value";
  }
  if (t.Integer() || t.Floating() || t.Simd()) {
    return {};
  }
  const std::string name = t.m_Name.Str();
  if (name == "bool" || name == "char") {
    return {};
  }
  if (t.m_Traits && (t.m_Traits->m_NeverDrops || t.m_Traits->m_Parametric)) {
    return shown() +
           " depends on a type parameter or holds uninitialized bytes";
  }
  if (!program.m_Structures ||
      program.m_Structures->find(name) == program.m_Structures->end()) {
    return shown() +
           " has no all-zero value (enums, views and interfaces have invalid "
           "bit "
           "patterns)";
  }
  const auto& structure = *program.m_Structures->find(name)->second;
  if (structure.m_CEnum) {
    return {};
  }
  if (structure.m_Destructor) {
    return shown() + " has a destructor";
  }
  if (!open.insert(name).second) {
    return shown() + " contains itself by value";
  }
  for (const auto& field : structure.m_Fields) {
    if (auto inner = ZeroValidFailure(program, field.m_Type, open);
        !inner.empty()) {
      open.erase(name);
      return "field `" + field.m_Name + ": " +
             DisplayDiagnosticType(program, field.m_Type) + "`: " + inner;
    }
  }
  open.erase(name);
  return {};
}

}  // namespace Agni
