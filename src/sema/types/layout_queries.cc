#include "sema/types/layout_queries.h"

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
#include "sema/body/worker_context.h"
#include "sema/imported_symbols.h"
#include "sema/member_lookup.h"
#include "sema/visibility.h"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"

namespace Agni {

// H3.1b3: whether `t` names a `c union` (member access unsafe, E0612).
bool CUnionType(const Program& program, const Type& t) {
  if (t.form != Type::Named || !program.structures) {
    return false;
  }
  const auto found = program.structures->find(t.name.str());
  return found != program.structures->end() && found->second->c_union;
}
// H3.2a: the record `t` names when it is `@layout::packed[(N)]`, else null.
const Structure* PackedRecord(const Program& program, const Type& t) {
  if (t.form != Type::Named || !program.structures) {
    return nullptr;
  }
  const auto found = program.structures->find(t.name.str());
  return found != program.structures->end() && !found->second->c_union &&
                 layout::PackedCap(found->second->annotations) != 0
             ? found->second
             : nullptr;
}
// Builtin type arguments must be types. A constant in a type slot is a type
// mismatch even when the count is right. Check value arity here only for calls
// that validate both lists at the same point.
const char* BuiltinArgumentError(const Expr& call, size_t types,
                                 std::optional<size_t> values) {
  const auto count = call.type_args ? call.type_args->size() : 0;
  if (count != types || (values && call.args.size() != *values)) {
    return "E0127";
  }
  if (call.type_args) {
    for (const auto& argument : *call.type_args) {
      if (argument.value) {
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
  const auto& m = unit.module;
  auto has = [&](const auto& items) {
    return std::ranges::any_of(
        items, [&](const auto& item) { return item.name == name; });
  };
  return has(m.functions) || has(m.constants) || has(m.globals) ||
         has(m.structures) || has(m.enumerations) || has(m.aliases) ||
         has(m.interfaces);
}

// D671: `size_of` / `align_of` / `offset_of` named by a call
// (explicit/qualified or auto-loaded
// `$size_of` when not shadowed), else empty.
std::optional<std::string> LayoutQueryName(Program& program, Unit& unit,
                                           const Expr& e) {
  if (e.kind != Expr::Call) {
    return std::nullopt;
  }
  auto selected = FindModuleMember(program, unit, e.text);
  if (!selected &&
      (e.text == "size_of" || e.text == "align_of" || e.text == "offset_of") &&
      !ModuleShadowsName(unit, e.text)) {
    selected = FindModuleMember(program, unit, "$" + e.text);
  }
  if (!selected) {
    return std::nullopt;
  }
  const auto& name = selected->second;
  if ((name != "size_of" && name != "align_of" && name != "offset_of") ||
      program.builtin_family(*selected->first, name) != BuiltinFamily::Memory) {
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
  if (call.args.size() != 1) {
    RecordThreadStop(source, "E0834",
                     "memory::offset_of<T>(.field.path) takes one field path",
                     call.span);
    return 0;
  }
  std::vector<std::pair<std::string, Span>> path;
  const Expr* step = call.args[0].get();
  while (step->kind == Expr::Member) {
    path.emplace_back(step->text, step->span);
    step = step->args[0].get();
  }
  if (step->kind != Expr::Variant || !step->text.starts_with('.') ||
      !step->args.empty() || step->parenthesized) {
    RecordThreadStop(source, "E0834",
                     "offset_of needs a field path `.field.path`",
                     call.args[0]->span);
    return 0;
  }
  path.emplace_back(step->text.substr(1), step->span);
  std::reverse(path.begin(), path.end());
  Type at = root;
  std::vector<size_t> indices;
  std::vector<Type> parents;  // the record type each path step indexes
  for (const auto& [name, span] : path) {
    const auto found = at.form == Type::Named
                           ? program.structures->find(at.name)
                           : program.structures->end();
    if (found == program.structures->end()) {
      RecordThreadStop(source, "E0834",
                       "offset_of path steps into `" +
                           display_diagnostic_type(program, at) +
                           "`, which is not a struct; the path never goes "
                           "through references, "
                           "pointers, views, enums or arrays",
                       span);
      return 0;
    }
    const auto& structure = *found->second;
    const auto& fields = structure.fields;
    const auto field =
        std::find_if(fields.begin(), fields.end(),
                     [&](const Field& f) { return f.name == name; });
    if (field == fields.end()) {
      RecordThreadStop(source, "E0834",
                       "offset_of path: unknown field '" + name + "' on " +
                           display_diagnostic_type(program, at),
                       span);
      return 0;
    }
    if (structure.module_name != unit.module.name &&
        (!structure.public_symbol || !field->public_symbol ||
         PackageHidden(program, unit, *field, structure.module_name))) {
      RecordThreadStop(
          source, "E0111",
          "field '" + name + "' is private to module " + structure.module_name,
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
    at = field->type;
  }
  lowering::IrTypes types;
  std::set<std::string> open;
  const auto laid = CheckedIrShape(types, program, root, open);
  if (!laid) {
    RecordThreadStop(source, "E0834",
                     "offset_of needs a laid-out struct; `" +
                         display_diagnostic_type(program, root) +
                         "` is not one here (a generic parameter answers per "
                         "instance only for "
                         "size_of / align_of)",
                     call.span);
    return 0;
  }
  // H3.3a: a bitfield record's bytes are opaque to FieldOffset; the engine
  // places its fields.
  const auto bitfield_record = [&](const Type& t) -> const Structure* {
    const auto found = program.structures->find(t.name);
    return found != program.structures->end() && !found->second->c_union &&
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
      own.reserve(record->fields.size());
      for (const auto& member : record->fields) {
        std::set<std::string> member_open;
        const auto shape =
            CheckedIrShape(types, program, member.type, member_open);
        own.push_back(layout::FieldLayout(
            {types.alloc_size(*shape), types.alignment(*shape)}, *record,
            member, *program.target));
      }
      offset += layout::CStructPlaces(*record, own, *program.target)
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
