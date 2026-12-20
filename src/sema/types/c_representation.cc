#include "sema/types/c_representation.h"

#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "model/Declarations.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "target.hpp"

namespace Agni {

namespace {
// H3.1b2 (spec section 15 C interop, D699): a `c struct` field type:
// fixed-width numbers, raw pointers, sized arrays of those, other `c struct`s.
// Native bool / char / enums, views, owners, references, results and native
// structs need a C-facing wrapper (E0609). R6a.7 slice 2: `T*?` / `(extern C fn
// ..)?` in a C signature crosses as one C pointer (None = null;
// lowering/c_abi.cpp c_pass `nullable`). H4.2c (D889): stored as that one word
// everywhere (Type::null_niche), so it is a c struct field too.
bool IsCCompatible(const Program& program, const Type& t,
                   std::set<std::string>& open_distinct) {
  switch (t.form) {
    case Type::Pointer:
    case Type::ConstPointer:
      return true;
    case Type::Optional:
      return t.null_niche();
    case Type::FnPointer:
      // R6a.7: `extern C fn(..)` is a code pointer with the C convention
      // (WNDCLASS-style callback fields); a native `fn(..)` has the Agni
      // convention.
      return t.c_fn_pointer();
    case Type::Array:
      return t.length != Type::unsized &&
             IsCCompatible(program, *t.element, open_distinct);
    case Type::Named: {
      if (t.numeric() || t.simd()) {
        return true;  // H7.3: Simd = clang `vector_size` / `__m128` field
                      // layout
      }
      if (!program.structures) {
        return false;
      }
      const auto found = program.structures->find(t.name.str());
      if (found != program.structures->end() && found->second->c_enum) {
        // RF1.f (F-009): a `c enum` always has an integer repr (a non-integer
        // one is its own E0609), so it is C layout even while another module's
        // repr is still unresolved (modules resolve in order; `c_int` of a
        // later module is not yet numeric here).
        return true;
      }
      if (found != program.structures->end() && found->second->distinct) {
        // H3.1c (spec section 15 C ABI rule 5): a distinct has its
        // representation's ABI. A distinct cycle (`distinct A: A`) is the
        // recursive by-value E0102's to report, so a link already open here is
        // accepted rather than followed again.
        if (!open_distinct.insert(t.name.str()).second) {
          return true;
        }
        const bool ok = IsCCompatible(program, found->second->fields[0].type,
                                      open_distinct);
        open_distinct.erase(t.name.str());
        return ok;
      }
      // H9.3d (D-C398): a generic c struct instance (`com::Object<V, T>`) may
      // hold any `T`; it is reached through pointers only, never by value in C.
      return found != program.structures->end() && found->second->c_layout &&
             !t.args;
    }
    default:
      return false;
  }
}
}  // namespace
bool IsCCompatible(const Program& program, const Type& t) {
  std::set<std::string> open_distinct;
  return IsCCompatible(program, t, open_distinct);
}
// R6a.6: the `c struct` / `c union` declaration `t` names (a C ABI record by
// value), else null.
const Structure* CRecord(const Program& program, const Type& t) {
  if (t.form != Type::Named || t.args || !program.structures) {
    return nullptr;
  }
  const auto found = program.structures->find(t.name.str());
  return found != program.structures->end() && found->second->c_layout &&
                 !found->second->distinct
             ? found->second
             : nullptr;
}
// H7.2: an `f16` / `bf16` (or, with `simd`, a `Simd`) anywhere inside a c
// struct / c union / fixed array: the x86_64 rules in lowering/c_abi.cpp
// classify no 16-bit float part (and SysV no vector part) yet, so such a record
// cannot pass by value there. Returns what it holds.
const char* CRecordHolds(const Program& program, const Type& root, bool simd) {
  std::vector<const Type*> pending{&root};
  std::set<std::string> seen;
  while (!pending.empty()) {
    const Type& t = *pending.back();
    pending.pop_back();
    if (t.form == Type::Named && t.half()) {
      return "an f16 / bf16";
    }
    if (simd && t.simd()) {
      return "a Simd";
    }
    if (t.form == Type::Array && t.element) {
      pending.push_back(t.element.get());
    } else if (const auto* record = CRecord(program, t);
               record && seen.insert(t.name.str()).second) {
      for (const auto& field : record->fields) {
        pending.push_back(&field.type);
      }
    }
  }
  return nullptr;
}
// H3.1c: the `distinct D: T` declaration `t` names, else null.
const Structure* DistinctStructure(const Program& program, const Type& t) {
  if (t.form != Type::Named || !program.structures || t.bits()) {
    return nullptr;  // a scalar name is reserved (E0101): no program-wide
                     // lookup (P2 a2)
  }
  const auto found = program.structures->find(t.name.str());
  return found != program.structures->end() && found->second->distinct
             ? found->second
             : nullptr;
}
// R6a.7 slice 3: a `c enum` crosses the C boundary as its integer
// representation; R6a.9b: so does any `distinct D: T` over an integer (bind-c
// handles, `distinct VkBuffer: u64`).
bool IsCDistinctValue(const Program& program, const Type& t) {
  const auto* d = DistinctStructure(program, t);
  if (!d) {
    return false;
  }
  const auto& repr = d->fields[0].type;
  if (repr.form != Type::Named) {
    return false;
  }
  // R6a.9d: a `pub type F = extern C fn(E)` alias resolves before E's repr
  // field does, so the repr may still be spelled `c_int` (any C scalar name but
  // c_bool is an integer).
  if (!repr.args && program.target) {
    if (const char* fixed = c_scalar_type(*program.target, repr.name.str())) {
      return std::string_view(fixed) != "bool";
    }
  }
  return repr.integer() && repr.bits() <= 64;
}

}  // namespace Agni
