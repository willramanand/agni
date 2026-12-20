#include "sema/types/LayoutQueries.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "ir/builder.h"
#include "ir/checked_shape.h"
#include "ir/record_layout.h"
#include "ir/type_shape.h"
#include "language/BuiltinRoles.hpp"
#include "model/Ast.hpp"
#include "diagnostics/Recovery.hpp"
#include "model/Declarations.hpp"
#include "model/Display.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/StorageLayout.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "sema/body/WorkerContext.hpp"
#include "sema/ImportedSymbols.hpp"
#include "sema/MemberLookup.hpp"
#include "sema/Visibility.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"

namespace Agni {

// H3.1b3: whether `t` names a `c union` (member access unsafe, E0612).
bool CUnionType(const Program& program, const Type& t) {
  if (t.m_Form != Type::Form::Named || !program.m_Structures) {
    return false;
  }
  const auto found = program.m_Structures->find(t.m_Name.Str());
  return found != program.m_Structures->end() && found->second->m_CUnion;
}
// H3.2a: the record `t` names when it is `@layout::packed[(N)]`, else null.
const Structure* PackedRecord(const Program& program, const Type& t) {
  if (t.m_Form != Type::Form::Named || !program.m_Structures) {
    return nullptr;
  }
  const auto found = program.m_Structures->find(t.m_Name.Str());
  return found != program.m_Structures->end() && !found->second->m_CUnion &&
                 layout::PackedCap(found->second->m_Annotations) != 0
             ? found->second
             : nullptr;
}
// Builtin type arguments must be types. A constant in a type slot is a type
// mismatch even when the count is right. Check value arity here only for calls
// that validate both lists at the same point.
const char* BuiltinArgumentError(const Expr& call, size_t types,
                                 std::optional<size_t> values) {
  const auto count = call.m_TypeArgs ? call.m_TypeArgs->size() : 0;
  if (count != types || (values && call.m_Args.size() != *values)) {
    return "E0127";
  }
  if (call.m_TypeArgs) {
    for (const auto& argument : *call.m_TypeArgs) {
      if (argument.m_Value) {
        return "E0102";
      }
    }
  }
  return nullptr;
}

bool ModuleShadowsName(const Unit& unit, std::string_view name) {
  if (FindImportedSymbol(unit, std::string(name))) {
    return true;
  }
  const auto& m = unit.m_Module;
  auto has = [&](const auto& items) {
    return std::ranges::any_of(
        items, [&](const auto& item) { return item.m_Name == name; });
  };
  return has(m.m_Functions) || has(m.m_Constants) || has(m.m_Globals) ||
         has(m.m_Structures) || has(m.m_Enumerations) || has(m.m_Aliases) ||
         has(m.m_Interfaces);
}

// D671: `size_of` / `align_of` / `offset_of` named by a call
// (explicit/qualified or auto-loaded
// `$size_of` when not shadowed), else empty.
std::optional<std::string> LayoutQueryName(Program& program, Unit& unit,
                                           const Expr& e) {
  if (e.m_Kind != Expr::Kind::Call) {
    return std::nullopt;
  }
  auto selected = FindModuleMember(program, unit, e.m_Text);
  if (!selected &&
      (e.m_Text == "size_of" || e.m_Text == "align_of" || e.m_Text == "offset_of") &&
      !ModuleShadowsName(unit, e.m_Text)) {
    selected = FindModuleMember(program, unit, "$" + e.m_Text);
  }
  if (!selected) {
    return std::nullopt;
  }
  const auto& name = selected->second;
  if ((name != "size_of" && name != "align_of" && name != "offset_of") ||
      program.BuiltinFamily(*selected->first, name) != BuiltinFamily::Memory) {
    return std::nullopt;
  }
  return name;
}
// `memory::offset_of<T>(.field.path)` (spec section 13, D669): the byte offset
// of a nested struct field from the shared layout walker (FieldOffset). The
// path is field names only, through by-value structs (generic instances too): a
// step into a reference, pointer, view, enum, array or scalar, an unknown field
// or a non-path operand is E0834; a private field is E0111 like `x.f`; a type
// not laid out here (a generic `T`) is E0834.
uint64_t OffsetPath(const Program& program, const Unit& unit, const Type& root,
                    const Expr& call) {
  Source* source_ptr = ActiveUnitSource(unit);
  if (!source_ptr) {
    return 0;
  }
  auto& source = *source_ptr;
  if (call.m_Args.size() != 1) {
    RecordThreadStop(source, "E0834",
                     "memory::offset_of<T>(.field.path) takes one field path",
                     call.m_Span);
    return 0;
  }
  std::vector<std::pair<std::string, Span>> path;
  const Expr* step = call.m_Args[0].Get();
  while (step->m_Kind == Expr::Kind::Member) {
    path.emplace_back(step->m_Text, step->m_Span);
    step = step->m_Args[0].Get();
  }
  if (step->m_Kind != Expr::Kind::Variant || !step->m_Text.starts_with('.') ||
      !step->m_Args.empty() || step->m_Parenthesized) {
    RecordThreadStop(source, "E0834",
                     "offset_of needs a field path `.field.path`",
                     call.m_Args[0]->m_Span);
    return 0;
  }
  path.emplace_back(step->m_Text.substr(1), step->m_Span);
  std::reverse(path.begin(), path.end());
  Type at = root;
  std::vector<size_t> indices;
  std::vector<Type> parents;  // the record type each path step indexes
  for (const auto& [name, span] : path) {
    const auto found = at.m_Form == Type::Form::Named
                           ? program.m_Structures->find(at.m_Name)
                           : program.m_Structures->end();
    if (found == program.m_Structures->end()) {
      RecordThreadStop(source, "E0834",
                       "offset_of path steps into `" +
                           DisplayDiagnosticType(program, at) +
                           "`, which is not a struct; the path never goes "
                           "through references, "
                           "pointers, views, enums or arrays",
                       span);
      return 0;
    }
    const auto& structure = *found->second;
    const auto& fields = structure.m_Fields;
    const auto field =
        std::find_if(fields.begin(), fields.end(),
                     [&](const Field& f) { return f.m_Name == name; });
    if (field == fields.end()) {
      RecordThreadStop(source, "E0834",
                       "offset_of path: unknown field '" + name + "' on " +
                           DisplayDiagnosticType(program, at),
                       span);
      return 0;
    }
    if (structure.m_ModuleName != unit.m_Module.m_Name &&
        (!structure.m_PublicSymbol || !field->m_PublicSymbol ||
         PackageHidden(program, unit, *field, structure.m_ModuleName))) {
      RecordThreadStop(
          source, "E0111",
          "field '" + name + "' is private to module " + structure.m_ModuleName,
          span);
      return 0;
    }
    if (layout::BitWidth(*field) != 0) {
      RecordThreadStop(source, "E0834",
                       "offset_of path names bitfield '" + name +
                           "', which has no byte offset of its own",
                       span);
      return 0;
    }
    indices.push_back(static_cast<size_t>(field - fields.begin()));
    parents.push_back(at);
    at = field->m_Type;
  }
  lowering::IrTypes types;
  std::set<std::string> open;
  const auto laid = CheckedIrShape(types, program, root, open);
  if (!laid) {
    RecordThreadStop(source, "E0834",
                     "offset_of needs a laid-out struct; `" +
                         DisplayDiagnosticType(program, root) +
                         "` is not one here (a generic parameter answers per "
                         "instance only for "
                         "size_of / align_of)",
                     call.m_Span);
    return 0;
  }
  // H3.3a: a bitfield record's bytes are opaque to FieldOffset; the engine
  // places its fields.
  const auto bitfield_record = [&](const Type& t) -> const Structure* {
    const auto found = program.m_Structures->find(t.m_Name);
    return found != program.m_Structures->end() && !found->second->m_CUnion &&
                   layout::HasBitfields(*found->second)
               ? found->second
               : nullptr;
  };
  if (std::none_of(parents.begin(), parents.end(), [&](const Type& t) {
        return CUnionType(program, t) || bitfield_record(t);
      })) {
    const auto field_offset = lowering::FieldOffset(types, *laid, indices);
    if (!field_offset) {
      std::fprintf(stderr, "internal error: %.*s\n",
                   static_cast<int>(types.error().size()),
                   types.error().data());
      std::fflush(stderr);
      std::abort();
    }
    return *field_offset;
  }
  // H3.1b3: a `c union` member sits at offset 0; the other steps add their
  // struct offset.
  uint64_t offset = 0;
  for (size_t i = 0; i < parents.size(); ++i) {
    if (CUnionType(program, parents[i])) {
      continue;
    }
    if (const auto* record = bitfield_record(parents[i])) {
      std::vector<StorageLayout> own;
      own.reserve(record->m_Fields.size());
      for (const auto& member : record->m_Fields) {
        std::set<std::string> member_open;
        const auto shape =
            CheckedIrShape(types, program, member.m_Type, member_open);
        own.push_back(layout::FieldLayout(
            {types.alloc_size(*shape), types.alignment(*shape)}, *record,
            member, *program.m_Target));
      }
      offset += layout::CStructPlaces(*record, own, *program.m_Target)
                    .fields[indices[i]]
                    .byte_offset;
      continue;
    }
    std::set<std::string> step_open;
    const auto parent = CheckedIrShape(types, program, parents[i], step_open);
    const auto step_offset = lowering::FieldOffset(types, *parent, {indices[i]});
    if (!step_offset) {
      std::fprintf(stderr, "internal error: %.*s\n",
                   static_cast<int>(types.error().size()),
                   types.error().data());
      std::fflush(stderr);
      std::abort();
    }
    offset += *step_offset;
  }
  return offset;
}
bool MemoryLayoutQuery(std::string_view name) {
  return name == "size_of" || name == "align_of" || name == "offset_of";
}

}  // namespace Agni
