#include "ffi/bind_c/Generator.hpp"
#include "ffi/bind_c/BindC.hpp"

#include <algorithm>
#include <cctype>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace Agni::bind_c {

const char* Generator::WellKnown(const std::string& name) {
  static const std::map<std::string, const char*, std::less<>> kTable = {
      {"size_t", "c_size"},  {"ptrdiff_t", "c_ptrdiff"},
      {"intptr_t", "isize"}, {"uintptr_t", "usize"},
      {"int8_t", "i8"},      {"int16_t", "i16"},
      {"int32_t", "i32"},    {"int64_t", "i64"},
      {"uint8_t", "u8"},     {"uint16_t", "u16"},
      {"uint32_t", "u32"},   {"uint64_t", "u64"},
  };
  const auto it = kTable.find(name);
  return it == kTable.end() ? nullptr : it->second;
}

const char* Generator::Scalar(int kind) {
  switch (kind) {
    case kCxTypeBool:
      return "c_bool";
    case kCxTypeCharS:
    case kCxTypeCharU:
      return "c_char";
    case kCxTypeSChar:
      return "c_schar";
    case kCxTypeUChar:
      return "c_uchar";
    case kCxTypeShort:
      return "c_short";
    case kCxTypeUShort:
      return "c_ushort";
    case kCxTypeInt:
      return "c_int";
    case kCxTypeUInt:
      return "c_uint";
    case kCxTypeLong:
      return "c_long";
    case kCxTypeULong:
      return "c_ulong";
    case kCxTypeLongLong:
      return "c_longlong";
    case kCxTypeULongLong:
      return "c_ulonglong";
    case kCxTypeInt128:
      return "i128";
    case kCxTypeUInt128:
      return "u128";
    case kCxTypeFloat:
      return "f32";
    case kCxTypeDouble:
      return "f64";
    default:
      return nullptr;
  }
}

// The Agni `TxN` alias of a C vector type, or nullopt: lanes an integer or
// float, the whole 64, 128, 256 or 512 bits, and C size = alignment = lanes x
// lane size (Agni Simd layout).
std::optional<std::string> Generator::VectorAlias(CXType type) {
  const CXType lane =
      clang_.clang_getCanonicalType(clang_.clang_getElementType(type));
  const long long count = clang_.clang_getNumElements(type);
  const long long lane_size = clang_.clang_Type_getSizeOf(lane);
  char kind = 0;
  switch (lane.kind) {
    case kCxTypeFloat:
    case kCxTypeDouble:
      kind = 'f';
      break;
    case kCxTypeCharS:
    case kCxTypeSChar:
    case kCxTypeShort:
    case kCxTypeInt:
    case kCxTypeLong:
    case kCxTypeLongLong:
      kind = 'i';
      break;
    case kCxTypeCharU:
    case kCxTypeUChar:
    case kCxTypeUShort:
    case kCxTypeUInt:
    case kCxTypeULong:
    case kCxTypeULongLong:
      kind = 'u';
      break;
    default:
      return std::nullopt;
  }
  const long long bytes = count * lane_size;
  if (count < 1 || lane_size < 1 ||
      (bytes != 8 && bytes != 16 && bytes != 32 && bytes != 64) ||
      clang_.clang_Type_getSizeOf(type) != bytes ||
      clang_.clang_Type_getAlignOf(type) != bytes) {
    return std::nullopt;
  }
  return std::string(1, kind) + std::to_string(lane_size * 8) + "x" +
         std::to_string(count);
}

// A parameter: as a value, except that an array parameter is a pointer to its
// element (C11 6.7.6.3p7; Vulkan `const float blendConstants[4]`), nullable
// like any pointer.
std::optional<std::string> Generator::MapParam(CXType type, std::string& reason) {
  const CXType canonical = clang_.clang_getCanonicalType(type);
  if (canonical.kind != kCxTypeConstantArray &&
      canonical.kind != kCxTypeIncompleteArray) {
    return MapType(type, Use::kValue, reason);
  }
  const CXType element = clang_.clang_getArrayElementType(canonical);
  const auto mapped = MapType(element, Use::kPointee, reason);
  if (!mapped) {
    return std::nullopt;
  }
  // Clang keeps an element's qualifiers on the array type itself (`T* const
  // p[]`).
  if (!clang_.clang_isConstQualifiedType(element) &&
      !clang_.clang_isConstQualifiedType(canonical) &&
      !clang_.clang_isConstQualifiedType(type)) {
    return *mapped + "*?";
  }
  // `T* const p[]` = `const (T*)*` (see map_type's pointer case, D-C374).
  return mapped->ends_with('*') ? "(const (" + *mapped + ")*)?"
                                : "(const " + *mapped + "*)?";
}

// Agni spelling of `type`, or nullopt with `reason` set. A pointer in a
// function signature is nullable (`T*?`, D-C251): C may pass or return NULL
// and an Agni `T*` is never null. COM HRESULT has a fixed ABI. A Windows
// header can spell it as long, but c_long changes width when the generated
// module is checked on LP64.
bool Generator::FixedHresult(const std::string& name, CXType type) const {
  if (!com_ || name != "HRESULT") {
    return false;
  }
  const auto canonical = clang_.clang_getCanonicalType(type);
  return (canonical.kind == kCxTypeInt || canonical.kind == kCxTypeLong) &&
         clang_.clang_Type_getSizeOf(canonical) == 4;
}

std::optional<std::string> Generator::MapType(CXType type, Use use,
                                   std::string& reason) {
  if (use == Use::kField && Nullability(type) == "nonnull") {
    use = Use::kAlias;  // D890: a `T* _Nonnull` field keeps the header's
                        // promise: `T*`
  }
  type = Unwrap(type);
  if (const char* name = Scalar(type.kind)) {
    return std::string(name);
  }
  if (type.kind == kCxTypeWChar && clang_.clang_Type_getSizeOf(type) == 2) {
    // H9.3 (Bstr): a 2-byte wchar_t (Windows: WCHAR / OLECHAR / BSTR) is a
    // UTF-16 unit. A 4-byte one (glibc) stays unbound.
    return std::string("u16");
  }
  switch (type.kind) {
    case kCxTypeTypedef: {
      const CXCursor declaration = clang_.clang_getTypeDeclaration(type);
      const std::string name = Spelling(declaration);
      // A pointer typedef used in a signature or a field is nullable too
      // (D-C251, D889): `HANDLE?`. C fn pointer typedefs too (`callback?`); a
      // `distinct` handle is no pointer.
      bool nullable =
          (use == Use::kValue || use == Use::kField) &&
          clang_.clang_getCanonicalType(type).kind == kCxTypePointer;
      if (const char* known = WellKnown(name)) {
        return std::string(known) + (nullable ? "?" : "");
      }
      if (const auto it = typedefs_.find(CursorLocation(declaration));
          it != typedefs_.end()) {
        if (it->second.empty()) {
          reason = "uses typedef " + name + ", which is not bound";
          return std::nullopt;
        }
        if (use != Use::kPointee && opaque_names_.contains(it->second)) {
          reason = "uses incomplete type " + name + " by value";
          return std::nullopt;
        }
        nullable = nullable && !distincts_.contains(it->second);
        return it->second + (nullable ? "?" : "");
      }
      // A typedef in an external header has no local alias to reference.
      if (FixedHresult(name, type)) {
        return std::string("i32");
      }
      return MapType(clang_.clang_getCanonicalType(type), use, reason);
    }
    case kCxTypeRecord: {
      const CXCursor declaration = clang_.clang_getTypeDeclaration(type);
      const CXCursor definition =
          clang_.clang_getCursorDefinition(declaration);
      if (Invalid(definition)) {
        // Incomplete `struct T`: an opaque type, usable only behind a
        // pointer.
        if (use != Use::kPointee) {
          reason = "uses incomplete type " + ClangType(type) + " by value";
          return std::nullopt;
        }
        const std::string tag = Spelling(declaration);
        if (const auto it = opaques_.find(tag); it != opaques_.end()) {
          return it->second;
        }
        if (!AsciiCIdentifier(tag) ||
            !Claim(AgniName(tag), "opaque struct", tag)) {
          reason = "uses " + ClangType(type) + ", which is not bound";
          return std::nullopt;
        }
        opaques_[tag] = AgniName(tag);
        opaque_names_.insert(AgniName(tag));
        items_.push_back("pub c opaque " + AgniName(tag) + ";\n");
        Note("opaque", AgniName(tag), tag, Origin(declaration));
        return AgniName(tag);
      }
      if ((definition.kind == kCxCursorStructDecl ||
           definition.kind == kCxCursorUnionDecl) &&
          !clang_.clang_Cursor_isAnonymous(definition)) {
        // A record used before its own top-level visit (pointer field,
        // typedef first).
        const std::string name = Spelling(definition);
        Record(definition, name, name);
      }
      if (const auto it = records_.find(CursorLocation(definition));
          it != records_.end()) {
        if (!it->second.empty()) {
          return it->second;
        }
      }
      reason = "uses " + ClangType(type) + ", which is not bound";
      return std::nullopt;
    }
    case kCxTypePointer: {
      const CXType pointee = clang_.clang_getPointeeType(type);
      const CXType canonical = clang_.clang_getCanonicalType(pointee);
      if (canonical.kind == kCxTypeFunctionProto ||
          canonical.kind == kCxTypeFunctionNoProto) {
        auto signature = FnPointer(pointee, reason);
        if (!signature) {
          return std::nullopt;
        }
        if (use == Use::kAlias) {
          return signature;
        }
        return "(" + *signature + ")" + (use == Use::kPointee ? "" : "?");
      }
      std::string inner;
      if (canonical.kind == kCxTypeVoid) {
        inner = "void";
      } else {
        const auto mapped = MapType(pointee, Use::kPointee, reason);
        if (mapped) {
          inner = *mapped;
        } else if (com_slot_ && canonical.kind == kCxTypeRecord) {
          // H9.3b: a COM method taking a pointer to a record bind-c cannot
          // express yet (D3D12_CLEAR_VALUE: anonymous union) keeps the method
          // callable with an untyped pointer (null, or memory the caller lays
          // out).
          inner = "void";
          reason.clear();
        } else {
          return std::nullopt;
        }
      }
      std::string pointer;
      if (clang_.clang_isConstQualifiedType(pointee)) {
        // RF1.m (Rhift F-027, D-C374): `T* const*` (ExecuteCommandLists) is a
        // const pointer to `T*`: `const (T*)*`. Unparenthesized `const T**`
        // would read as C `const T**`, which a `T**` must never coerce to
        // (unsound).
        pointer = inner.ends_with('*') ? "const (" + inner + ")*"
                                       : "const " + inner + "*";
      } else {
        pointer = inner + "*";
      }
      if (use == Use::kAlias) {
        return pointer;
      }
      if (use == Use::kPointee) {
        return pointer.starts_with("const ") ? "(" + pointer + ")" : pointer;
      }
      return pointer.starts_with("const ") ? "(" + pointer + ")?"
                                           : pointer + "?";
    }
    case kCxTypeConstantArray: {
      if (use == Use::kValue) {
        reason = "array by value outside a struct field";
        return std::nullopt;
      }
      // Elements of a field array are nullable like the field (`(T*?)[4]`);
      // elsewhere bare.
      const auto element =
          MapType(clang_.clang_getArrayElementType(type),
                  use == Use::kField ? Use::kField : Use::kAlias, reason);
      if (!element) {
        return std::nullopt;
      }
      const std::string size =
          "[" + std::to_string(clang_.clang_getArraySize(type)) + "]";
      return element->ends_with('?') ? "(" + *element + ")" + size
                                     : *element + size;
    }
    case kCxTypeEnum: {
      const CXCursor definition = clang_.clang_getCursorDefinition(
          clang_.clang_getTypeDeclaration(type));
      if (!Invalid(definition) &&
          !clang_.clang_Cursor_isAnonymous(definition)) {
        EnumDecl(definition, Spelling(definition));
      }
      if (const auto it = enums_.find(CursorLocation(definition));
          it != enums_.end()) {
        if (!it->second.empty()) {
          return it->second;
        }
      }
      reason = "uses " + ClangType(type) + ", which is not bound";
      return std::nullopt;
    }
    case kCxTypeVector:
    case kCxTypeExtVector:
      // RF2.b2: a clang / gcc vector whose lanes fill 64-512 bits = the Agni
      // `TxN` alias with the same size and alignment (the `crux_f32x4`
      // typedef of a generated header).
      if (auto lanes = VectorAlias(type)) {
        return lanes;
      }
      reason = "C vector " + ClangType(type) + " has no same-layout " +
               std::string(BrandTitle()) + " Simd alias";
      return std::nullopt;
    default:
      reason = "C type " + ClangType(type) + " has no " +
               std::string(BrandTitle()) + " binding yet";
      return std::nullopt;
  }
}

// A null cursor (no definition: incomplete type).
// CXCursor_FirstInvalid..LastInvalid.
bool Generator::Invalid(CXCursor cursor) {
  return cursor.kind >= 70 && cursor.kind <= 73;
}

// H6.1: the Agni ABI name of a function type's convention (`C`, `win64`,
// `sysv64`, `vectorcall`), or null when Agni has none. The target's own
// convention, and x64
// `__stdcall` / `__fastcall` (which x86-64 compilers treat as C), are `C`;
// `ms_abi` off Windows is `win64`, `sysv_abi` on Windows `sysv64`. Asks the
// canonical type: unwrap() takes an attributed type's *modified* type, which
// is the function before `__attribute__((ms_abi))` applied, so its convention
// is the default.
const char* Generator::CConvention(CXType function) const {
  const int convention = clang_.clang_getFunctionTypeCallingConv(
      clang_.clang_getCanonicalType(function));
  if (convention == kCxCallingConvC ||
      convention == kCxCallingConvX86StdCall ||
      convention == kCxCallingConvX86FastCall ||
      convention ==
          (windows_ ? kCxCallingConvWin64 : kCxCallingConvX8664SysV)) {
    return "C";
  }
  if (convention == kCxCallingConvWin64) {
    return "win64";
  }
  if (convention == kCxCallingConvX8664SysV) {
    return "sysv64";
  }
  if (convention == kCxCallingConvX86VectorCall && windows_) {
    return "vectorcall";
  }
  return nullptr;
}

// `extern C fn(A, B): R` for a C function type (R6a.7); parts map like a
// signature, so pointers inside are nullable (R6a.7 slice 2). `parts`
// (H9.3d): each parameter's Agni type in order (`this`, then a member-form
// result pointer) and, last, the result type (empty = none), for thunk
// definitions.
std::optional<std::string> Generator::FnPointer(
    CXType function, std::string& reason,
    std::vector<std::string>* parts) {
  const CXType written =
      function;  // keeps a `sysv_abi` / `ms_abi` attribute for c_convention
  function = Unwrap(function);
  if (clang_.clang_getCanonicalType(function).kind != kCxTypeFunctionProto) {
    reason = "function pointer without a prototype";
    return std::nullopt;
  }
  if (clang_.clang_isFunctionTypeVariadic(function)) {
    reason = "variadic function pointers are not supported by bind-c";
    return std::nullopt;
  }
  const char* abi = CConvention(written);
  if (!abi) {
    reason = std::string("function pointer convention has no ") +
             std::string(BrandTitle()) + " ABI name";
    return std::nullopt;
  }
  std::string result = std::string("extern ") + abi + " fn(";
  const int count = clang_.clang_getNumArgTypes(function);
  // H9.3b: a COM vtable slot (`com_this_` set) takes a non-null `this: X*`,
  // and an aggregate result is the member form (D-C71): MSVC methods return
  // records through a hidden pointer after `this` and hand it back, unlike a
  // C function's register return.
  const std::string this_type = com_this_.empty() ? "" : com_this_ + "*";
  // Nested function types (a callback parameter) are plain C again.
  struct Restore {
    std::string& slot;
    std::string value;
    ~Restore() { slot = std::move(value); }
  } restore{com_this_, std::exchange(com_this_, std::string())};
  const CXType result_type = clang_.clang_getResultType(function);
  std::string member_result;
  if (!this_type.empty() &&
      clang_.clang_getCanonicalType(result_type).kind == kCxTypeRecord) {
    const auto record = MapType(result_type, Use::kPointee, reason);
    if (!record) {
      return std::nullopt;
    }
    member_result = *record + "*";
  }
  for (int i = 0; i < count; ++i) {
    auto mapped = MapParam(
        clang_.clang_getArgType(function, static_cast<unsigned>(i)), reason);
    if (!mapped) {
      return std::nullopt;
    }
    if (i == 0 && !this_type.empty()) {
      if (*mapped != this_type + "?") {
        reason = "COM method whose first parameter is not " + this_type;
        return std::nullopt;
      }
      mapped = this_type;
    }
    result += (i ? ", " : "") + *mapped;
    if (parts) {
      parts->push_back(*mapped);
    }
    if (i == 0 && !member_result.empty()) {
      result += ", " + member_result;
      if (parts) {
        parts->push_back(member_result);
      }
    }
  }
  result += ')';
  if (!member_result.empty()) {
    if (parts) {
      parts->push_back(member_result);
    }
    return result + ": " + member_result;
  }
  if (clang_.clang_getCanonicalType(result_type).kind != kCxTypeVoid) {
    const auto mapped = MapType(result_type, Use::kValue, reason);
    if (!mapped) {
      return std::nullopt;
    }
    result += ": " + *mapped;
    if (parts) {
      parts->push_back(*mapped);
    }
  } else if (parts) {
    parts->emplace_back();
  }
  return result;
}


std::string Generator::ClangType(CXType type) const {
  std::string spelled = Text(clang_, clang_.clang_getTypeSpelling(type));
  // An anonymous record spells as `struct (unnamed at <absolute host
  // path>:L:C)`: never print that (machine-dependent output, leaks local
  // paths into committed bindings).
  if (spelled.find("(unnamed") != std::string::npos ||
      spelled.find("(anonymous") != std::string::npos) {
    return "an anonymous struct or union";
  }
  // Only an ASCII-safe spelling reaches the output.
  for (char c : spelled) {
    if (static_cast<unsigned char>(c) < 0x20 ||
        static_cast<unsigned char>(c) > 0x7e) {
      return "a C type";
    }
  }
  return spelled;
}

}  // namespace Agni::bind_c
