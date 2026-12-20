#include "sema/passes/annotation_declarations.h"

#include <cstddef>
#include <cstdint>
#include <set>
#include <string>

#include "model/Annotation.hpp"
#include "model/Declarations.hpp"
#include "model/Display.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "sema/passes/declaration_recovery.h"
#include "sema/passes/units.h"
#include "source/SourceFile.hpp"

namespace Agni {

namespace {
bool Representable(const Program& program, const Type& t,
                   std::set<std::string>& seen, std::string& reason) {
  if (t.form == Type::Named) {
    if (t.name == "bool" || t.integer() || t.floating() || t.character() ||
        t.string_view()) {
      return true;
    }
    if (const auto en = program.enumerations->find(t.name);
        en != program.enumerations->end()) {
      for (const auto& variant : en->second->variants) {
        if (!variant.inactive && !variant.fields.empty()) {
          reason = display_type(t) + " (payload-carrying enum)";
          return false;
        }
      }
      return true;
    }
    if (const auto st = program.structures->find(t.name);
        st != program.structures->end()) {
      const Structure& nested = *st->second;
      if (nested.c_union || nested.distinct || nested.c_enum ||
          nested.c_opaque || nested.linear || nested.tuple ||
          !nested.type.copyable()) {
        reason = display_type(t);
        return false;
      }
      if (!seen.insert(nested.type.name.str()).second) {
        return true;
      }
      for (const auto& f : nested.fields) {
        if (!f.type.copyable() ||
            !Representable(program, f.type, seen, reason)) {
          if (reason.empty()) {
            reason = display_type(f.type);
          }
          seen.erase(nested.type.name.str());
          return false;
        }
      }
      seen.erase(nested.type.name.str());
      return true;
    }
    reason = display_type(t);
    return false;
  }
  if (t.form == Type::Array) {
    if (t.length == Type::unsized || !t.element) {
      reason = display_type(t);
      return false;
    }
    return Representable(program, *t.element, seen, reason);
  }
  reason = display_type(t);
  return false;
}
uint8_t AnnotationTargets(const BuiltinAnnotation& annotation) {
  uint8_t targets = 0;
  const auto add_target = [&](const std::string& t) {
    if (t == "struct") {
      targets |= 1U << 0;
    } else if (t == "enum") {
      targets |= 1U << 1;
    } else if (t == "field") {
      targets |= 1U << 2;
    } else if (t == "variant") {
      targets |= 1U << 3;
    } else if (t == "fn") {
      targets |= 1U << 4;
    }
  };
  if (annotation.text) {
    add_target(*annotation.text);
  }
  for (const auto& more : annotation.more_texts) {
    add_target(more);
  }

  return targets;
}
}  // namespace

void CheckAnnotationDeclarations(Program& program, const PhaseUnits& units,
                                 DeclarationRecovery& recovery) {
  for (size_t index : units.DeclarationOrder()) {
    auto& unit = program.units[index];
    for (auto& structure : unit->module.structures) {
      const BuiltinAnnotation* meta_ann = nullptr;
      for (const auto& a : structure.annotations) {
        if (a.space == "meta" && a.name == "annotation") {
          meta_ann = &a;
          break;
        }
      }
      if (!meta_ann || structure.poisoned) {
        continue;
      }

      structure.meta_annotation_targets = AnnotationTargets(*meta_ann);
      recovery.Check(*unit->source, structure, [&]() -> SemaBailKind {
        if (!structure.generics.empty()) {
          return FailNonThrowing(
              *unit->source, "E0901",
              "generic `@meta::annotation` structs are not supported",
              structure.span);
        }
        if (structure.c_union || structure.distinct || structure.c_enum ||
            structure.c_opaque || structure.linear) {
          return FailNonThrowing(
              *unit->source, "E0807",
              "@meta::annotation cannot mark '" + structure.name + "'",
              structure.span);
        }
        if (!structure.type.copyable()) {
          return FailNonThrowing(
              *unit->source, "E0807",
              "@meta::annotation struct '" + structure.name + "' must be Copy",
              structure.span);
        }
        for (const auto& field : structure.fields) {
          std::set<std::string> seen{structure.type.name.str()};
          std::string bad;
          if (!field.type.copyable() ||
              !Representable(program, field.type, seen, bad)) {
            if (bad.empty()) {
              bad = display_type(field.type);
            }
            return FailNonThrowing(
                *unit->source, "E0807",
                "@meta::annotation struct '" + structure.name + "' field '" +
                    field.name + "' has non-const-representable type `" + bad +
                    "`",
                field.span);
          }
        }
        return SemaBailKind::None;
      });
    }
  }
}

}  // namespace Agni
