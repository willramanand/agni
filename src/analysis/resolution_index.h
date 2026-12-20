#ifndef AGNI_SRC_ANALYSIS_RESOLUTION_INDEX_H_
#define AGNI_SRC_ANALYSIS_RESOLUTION_INDEX_H_

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "source/Span.hpp"

namespace Agni {

struct SymbolReference {
  enum Kind {
    Local,
    Function,
    Method,
    Structure,
    Field,
    Enumeration,
    Variant,
    Constant,
    Module,
    Alias
  } kind = Local;
  std::string file;        // source path containing the identifier
  Span span;               // identifier bytes at the use or declaration
  std::string target;      // defining source path
  Span declaration;        // defining identifier bytes
  std::string detail;      // rendered declaration for hover
  std::string deref_note;  // implicit Deref/DerefMut chain for hover
  bool public_symbol =
      false;  // declared `pub` (semantic tokens' `public` modifier)
};
// Completion probe (D207): the editor re-analyzes its text with
// `probe_identifier` at the cursor; the first lookup of that name that fails in
// the root unit records what the checker knew there. Recording never changes
// checking.
inline constexpr std::string_view probe_identifier = "__crux_probe";
struct CompletionProbe {
  enum Kind {
    None,
    Scope,   // a plain name: locals, then the root unit's items, imports,
             // keywords
    Member,  // `value.probe` or `value.probe()`: fields + receiver methods of
             // `type`
    TypeMember,  // `Struct.probe`: methods of the structure `type`
    Module,      // `m::probe`: items of `module` (pub only when foreign)
    Variant,     // `Enum.probe`, `.probe` with an expected enum, match arms:
                 // `type`
    InitializerField,  // `S { probe: ... }`: fields of the structure `type` not
                       // yet `given`
    Type,  // a type position; `module` set when module-qualified (`m::probe`)
  } kind = None;
  std::string
      type;  // structures / enumerations key ("module.Name") or the shown type
  std::string module;  // Module / Type: the module whose items complete
  bool array =
      false;  // Member on an array or slice: the builtin len() / slice()
  struct Local {
    std::string name, detail;  // detail: `let x: T` / `var x: T`
  };
  std::vector<Local> locals;  // Scope: innermost first, shadowed names dropped
  std::vector<std::string> given;  // InitializerField: fields already written
};
struct ResolutionIndex {
  std::vector<SymbolReference> references;
  bool probing = false;  // set by the editor before checking a probe text
  CompletionProbe probe;
  // Body-scoped probe recheck (history.md#editor-r3d R3d.1, D259 / D270): set
  // -> the root unit checks only the function body containing this byte offset;
  // its other bodies are skipped (a probe reads none of their results).
  // `probe_bodies_skipped` counts them.
  std::optional<size_t> probe_focus;
  size_t probe_bodies_skipped = 0;
};

}  // namespace Agni

#endif  // AGNI_SRC_ANALYSIS_RESOLUTION_INDEX_H_
