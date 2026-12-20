#include "ffi/c_header.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "abi/CallingConvention.hpp"
#include "ir/data_layout.h"
#include "ir/record_layout.h"
#include "model/Function.hpp"
#include "model/Program.hpp"
#include "model/StorageLayout.hpp"
#include "model/Unit.hpp"
#include "source/PackageSpelling.hpp"
#include "support/Fingerprint.hpp"
#include "support/ToolName.hpp"

namespace Agni {
namespace {

// Words a C11 or C++17 compiler reserves: an Agni name spelled like one gets a
// trailing `_`.
bool CReserved(std::string_view word) {
  static constexpr std::string_view kWords[] = {"_Alignas",
                                                "_Alignof",
                                                "_Atomic",
                                                "_Bool",
                                                "_Complex",
                                                "_Generic",
                                                "_Imaginary",
                                                "_Noreturn",
                                                "_Static_assert",
                                                "_Thread_local",
                                                "alignas",
                                                "alignof",
                                                "and",
                                                "asm",
                                                "auto",
                                                "bool",
                                                "break",
                                                "case",
                                                "catch",
                                                "char",
                                                "class",
                                                "const",
                                                "constexpr",
                                                "continue",
                                                "decltype",
                                                "default",
                                                "delete",
                                                "do",
                                                "double",
                                                "else",
                                                "enum",
                                                "explicit",
                                                "export",
                                                "extern",
                                                "false",
                                                "float",
                                                "for",
                                                "friend",
                                                "goto",
                                                "if",
                                                "inline",
                                                "int",
                                                "long",
                                                "mutable",
                                                "namespace",
                                                "new",
                                                "noexcept",
                                                "not",
                                                "nullptr",
                                                "operator",
                                                "or",
                                                "private",
                                                "protected",
                                                "public",
                                                "register",
                                                "restrict",
                                                "return",
                                                "short",
                                                "signed",
                                                "sizeof",
                                                "static",
                                                "static_assert",
                                                "struct",
                                                "switch",
                                                "template",
                                                "this",
                                                "throw",
                                                "true",
                                                "try",
                                                "typedef",
                                                "typeid",
                                                "typename",
                                                "union",
                                                "unsigned",
                                                "using",
                                                "virtual",
                                                "void",
                                                "volatile",
                                                "while",
                                                "xor"};
  return std::find(std::begin(kWords), std::end(kWords), word) !=
         std::end(kWords);
}

std::string CWord(const std::string& word) {
  return CReserved(word) ? word + "_" : word;
}

// `Name` of a nominal type's internal `pkg.module.Name<args>`: the last path
// part of the base, then the args with every non-identifier byte as `_`.
std::string CTypeName(const std::string& internal) {
  const auto open = internal.find('<');
  const std::string base = internal.substr(0, open);
  const auto dot = base.rfind('.');
  std::string out = dot == std::string::npos ? base : base.substr(dot + 1);
  if (open != std::string::npos) {
    for (char c : internal.substr(open)) {
      const bool ident = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                         (c >= '0' && c <= '9') || c == '_';
      out += ident ? c : '_';
    }
    while (out.size() > 1 && out.back() == '_') {
      out.pop_back();
    }
  }
  return CWord(out);
}

// The include guard / macro prefix of `cmath.h`: `CMATH`.
std::string MacroPrefix(const std::string& file_name) {
  std::string stem = file_name.substr(0, file_name.rfind('.'));
  std::string out;
  for (char c : stem) {
    if (c >= 'a' && c <= 'z') {
      out += static_cast<char>(c - 'a' + 'A');
    } else if ((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')) {
      out += c;
    } else {
      out += '_';
    }
  }
  if (out.empty() || (out[0] >= '0' && out[0] <= '9')) {
    out = "CRUX_" + out;
  }
  return out;
}

// A `c enum` constant as written (`-1`, `0x10`, `1_000`, `7u8`): sign +
// magnitude.
std::optional<std::pair<bool, uint64_t>> EnumValue(const std::string& text) {
  std::string_view rest = text;
  const bool negative = rest.starts_with('-');
  if (negative) {
    rest.remove_prefix(1);
  }
  unsigned base = 10;
  if (rest.size() > 2 && rest[0] == '0' &&
      (rest[1] == 'x' || rest[1] == 'b' || rest[1] == 'o')) {
    base = rest[1] == 'x' ? 16 : rest[1] == 'b' ? 2 : 8;
    rest.remove_prefix(2);
  }
  uint64_t value = 0;
  bool digits = false;
  for (char c : rest) {
    if (c == '_') {
      continue;
    }
    unsigned digit = 0;
    if (c >= '0' && c <= '9') {
      digit = static_cast<unsigned>(c - '0');
    } else if (base == 16 && c >= 'a' && c <= 'f') {
      digit = static_cast<unsigned>(c - 'a' + 10);
    } else if (base == 16 && c >= 'A' && c <= 'F') {
      digit = static_cast<unsigned>(c - 'A' + 10);
    } else {
      break;  // a type suffix (`u8`, `i32`)
    }
    if (digit >= base || value > (UINT64_MAX - digit) / base) {
      return std::nullopt;
    }
    value = value * base + digit;
    digits = true;
  }
  if (!digits) {
    return std::nullopt;
  }
  return std::pair{negative, value};
}

class Writer {
 public:
  Writer(const Program& program, const CHeaderOptions& options)
      : program_(program),
        prefix_(MacroPrefix(options.file_name)),
        shared_(options.shared) {}

  CHeader Run() {
    std::vector<std::pair<const Unit*, const Function*>> exports;
    for (const auto& unit : program_.units) {
      for (const auto& f : unit->module.functions) {
        if (library_export(program_, *unit, f)) {
          exports.emplace_back(unit.get(), &f);
        }
      }
    }
    std::string prototypes;
    for (const auto& [unit, f] : exports) {
      at_unit_ = unit;
      at_span_ = f->span;
      prototypes += Prototype(*unit, *f);
      if (failed_) {
        return {};
      }
    }
    return Assemble(prototypes);
  }

 private:
  const Program& program_;
  std::string prefix_;
  bool shared_;
  const Unit* at_unit_ = nullptr;
  Span at_span_;
  bool failed_ = false;
  // C name -> the internal name that owns it (one C name, one type).
  std::map<std::string, std::string> owners_;
  std::set<std::string> forward_done_, defined_, simd_done_;
  std::string forwards_, definitions_, simd_types_;

  void Refuse(const std::string& why) {
    if (failed_) {
      return;
    }
    failed_ = true;
    at_unit_->source->RecordError(
        "E0614", "the C header cannot spell this export: " + why, at_span_);
  }

  const Structure* Nominal(const Type& t) const {
    if (t.form != Type::Named || !program_.structures) {
      return nullptr;
    }
    const auto found = program_.structures->find(t.name.str());
    return found == program_.structures->end() ? nullptr : found->second;
  }

  std::string Claim(const std::string& internal) {
    const auto name = CTypeName(internal);
    const auto [it, inserted] = owners_.emplace(name, internal);
    if (!inserted && it->second != internal) {
      Refuse("types `" + DisplayName(it->second) + "` and `" +
             DisplayName(internal) + "` would both be `" + name +
             "` in C; rename one");
      return {};
    }
    return name;
  }

  static std::string Scalar(const Type& t) {
    const std::string name = t.name.str();
    static const std::map<std::string, std::string> kTable = {
        {"i8", "int8_t"},
        {"i16", "int16_t"},
        {"i32", "int32_t"},
        {"i64", "int64_t"},
        {"u8", "uint8_t"},
        {"u16", "uint16_t"},
        {"u32", "uint32_t"},
        {"u64", "uint64_t"},
        {"usize", "size_t"},
        {"isize", "ptrdiff_t"},
        {"f32", "float"},
        {"f64", "double"},
        {"f16", "_Float16"},
        {"bf16", "__bf16"},
        {"bool", "bool"},
        {"i128", "__int128"},
        {"u128", "unsigned __int128"},
        {"void", "void"}};
    const auto found = kTable.find(name);
    return found == kTable.end() ? std::string{} : found->second;
  }

  // `crux_f32x4`: one typedef per Simd shape, guarded so two generated headers
  // can meet.
  std::string Simd(const Type& t) {
    const auto lane = Scalar(*t.element);
    if (lane.empty() || t.element->name == "bool") {
      Refuse("`" + DisplayName(t.name.str()) + "` has no C lane type");
      return {};
    }
    const std::string name =
        "crux_" + t.element->name.str() + "x" + std::to_string(t.length);
    if (simd_done_.insert(name).second) {
      const auto shape = simd_layout(t);
      const std::string guard =
          "CRUX_SIMD_" + t.element->name.str() + "X" + std::to_string(t.length);
      std::string upper;
      for (char c : guard) {
        upper += (c >= 'a' && c <= 'z') ? static_cast<char>(c - 'a' + 'A') : c;
      }
      simd_types_ += "#ifndef " + upper + "\n#define " + upper +
                     "\n#if defined(__clang__)\n" + "typedef " + lane + " " +
                     name + " __attribute__((ext_vector_type(" +
                     std::to_string(t.length) + ")));\n#else\ntypedef struct " +
                     name + " {\n" + "    " + prefix_ + "_ALIGNAS(" +
                     std::to_string(shape.align) + ") " + lane + " v[" +
                     std::to_string(t.length) + "];\n} " + name +
                     ";\n#endif\n#endif\n" + AssertSize(name, shape) + "\n";
    }
    return name;
  }

  std::string AssertSize(const std::string& name, StorageLayout shape) const {
    return prefix_ + "_STATIC_ASSERT(sizeof(" + name +
           ") == " + std::to_string(shape.size) + ", \"" + name +
           " size\");\n" + prefix_ + "_STATIC_ASSERT(" + prefix_ + "_ALIGNOF(" +
           name + ") == " + std::to_string(shape.align) + ", \"" + name +
           " alignment\");\n";
  }

  void Forward(const std::string& keyword, const std::string& name) {
    if (forward_done_.insert(name).second) {
      forwards_ += "typedef " + keyword + " " + name + " " + name + ";\n";
    }
  }

  // The C spelling of `t` as a base type (declarators add `*` / `[N]` /
  // `(..)`), defining what a value of it needs; `pointee`: reached through a
  // pointer, so a native record is a handle.
  std::string Base(const Type& t, bool pointee) {
    if (t.simd()) {
      return Simd(t);
    }
    if (const auto s = Scalar(t); !s.empty()) {
      return s;
    }
    const auto* record = Nominal(t);
    if (!record) {
      if (pointee && t.form == Type::Named && program_.enumerations &&
          program_.enumerations->contains(t.name.str())) {
        const auto name = Claim(t.name.str());
        Forward("struct", name);
        return name;
      }
      Refuse("type `" + DisplayName(t.name.str()) + "` has no C spelling");
      return {};
    }
    const auto name = Claim(t.name.str());
    if (failed_) {
      return {};
    }
    if (record->c_opaque) {
      Forward("struct", name);
      return name;
    }
    if (record->distinct) {
      DefineDistinct(*record, name);
      return name;
    }
    if (record->c_layout) {
      const auto laid = program_.nominal_layouts->find(t.name.str());
      if (laid == program_.nominal_layouts->end() || laid->second.size == 0) {
        // C has no empty struct: an empty or unsized record is a handle.
        Forward(record->c_union ? "union" : "struct", name);
        return name;
      }
      Forward(record->c_union ? "union" : "struct", name);
      DefineRecord(*record, name);
      return name;
    }
    if (pointee) {
      Forward("struct", name);  // a native record: opaque to C
      return name;
    }
    Refuse("native type `" + DisplayName(t.name.str()) + "` crosses by value");
    return {};
  }

  // `decl(t, "x")` = `int32_t x`, `const float *x`, `int32_t (*x)(int32_t)`,
  // `uint8_t x[4]`.
  std::string Declare(const Type& t, const std::string& inner,
                      bool pointee = false, bool constant = false) {
    if (failed_) {
      return {};
    }
    const std::string qualifier = constant ? "const " : "";
    switch (t.form) {
      case Type::Pointer:
      case Type::ConstPointer: {
        std::string next =
            "*" + (constant ? std::string(" const ") : std::string()) + inner;
        const auto& element = *t.element;
        if (element.form == Type::Array || element.fn_pointer()) {
          next = "(" + next + ")";
        }
        return Declare(element, next, true, t.form == Type::ConstPointer);
      }
      case Type::Optional:
        if (!t.null_niche()) {
          Refuse("optional `" + DisplayName(t.name.str()) + "` has no C form");
          return {};
        }
        return Declare(*t.element, inner, pointee, constant);
      case Type::Array:
        if (t.length == Type::unsized) {
          Refuse("an unsized array has no C form");
          return {};
        }
        return Declare(*t.element, inner + "[" + std::to_string(t.length) + "]",
                       false, constant);
      case Type::FnPointer: {
        if (!t.c_fn_pointer() || t.fn_abi() != Agni::Abi::C) {
          Refuse("only `extern C fn` pointers cross into C");
          return {};
        }
        std::string params;
        for (const auto& p : *t.params) {
          params += (params.empty() ? "" : ", ") + Declare(p, "");
          if (failed_) {
            return {};
          }
        }
        if (t.c_variadic()) {
          params += params.empty() ? "..." : ", ...";
        }
        if (params.empty()) {
          params = "void";
        }
        return Declare(*t.element, "(*" +
                                       (constant ? std::string("const ") : "") +
                                       inner + ")(" + params + ")");
      }
      case Type::Named: {
        const auto b = Base(t, pointee);
        if (failed_) {
          return {};
        }
        return qualifier + b + (inner.empty() ? "" : " " + inner);
      }
      default:
        Refuse("type `" + DisplayName(t.name.str()) + "` has no C form");
        return {};
    }
  }

  void DefineDistinct(const Structure& record, const std::string& name) {
    if (!defined_.insert(name).second) {
      return;
    }
    std::string text =
        "typedef " + Declare(record.fields[0].type, name) + ";\n";
    if (record.c_enum) {
      std::string constants, defines;
      for (const auto& member : record.c_enum_members) {
        const auto value = EnumValue(member.value);
        if (!value) {
          Refuse("c enum constant `" + member.name +
                 "` is not an integer literal");
          return;
        }
        const auto [negative, magnitude] = *value;
        const std::string constant = name + "_" + member.name;
        if (magnitude <= (negative ? 2147483648ULL : 2147483647ULL)) {
          constants += "    " + constant + " = " + (negative ? "-" : "") +
                       std::to_string(magnitude) + ",\n";
        } else {
          defines.append("#define ")
              .append(constant)
              .append(" ((")
              .append(name);
          defines.append(negative ? ")-" : ")")
              .append(std::to_string(magnitude));
          defines.append(negative ? "LL)\n" : "ULL)\n");
        }
      }
      if (!constants.empty()) {
        text += "enum {\n" + constants + "};\n";
      }
      text += defines;
    }
    definitions_ += text + "\n";
  }

  void DefineRecord(const Structure& record, const std::string& name) {
    if (!defined_.insert(name).second) {
      return;
    }
    if (layout::HasBitfields(record)) {
      Refuse("c struct `" + name +
             "` has bitfields (no portable C spelling yet)");
      return;
    }
    if (layout::PackedCap(record.annotations) != 0) {
      Refuse("c struct `" + name + "` is packed (no portable C spelling yet)");
      return;
    }
    const auto laid = record_layout(program_, record);
    const auto raise = layout::RecordAlignment(record.annotations);
    std::string body, asserts;
    for (size_t i = 0; i < record.fields.size(); ++i) {
      const auto& field = record.fields[i];
      const auto natural = storage_layout(program_, field.type);
      auto align = laid.fields[i].storage.align;
      if (i == 0 && raise > align) {
        align = raise;  // the record's raise, spelled on its first member
      }
      const std::string member = CWord(field.name);
      const std::string alignas_text =
          align > natural.align
              ? prefix_ + "_ALIGNAS(" + std::to_string(align) + ") "
              : std::string{};
      body += "    " + alignas_text + Declare(field.type, member) + ";\n";
      asserts.append(prefix_)
          .append("_STATIC_ASSERT(offsetof(")
          .append(name)
          .append(", ");
      asserts.append(member).append(") == ").append(
          std::to_string(laid.fields[i].offset));
      asserts.append(", \"").append(name).append(".").append(member).append(
          " offset\");\n");
    }
    definitions_ += DocLines(UnitOf(record.module_name), record.span.m_Start) +
                    std::string(record.c_union ? "union " : "struct ") + name +
                    " {\n" + body + "};\n" + AssertSize(name, laid.whole) +
                    asserts + "\n";
  }

  // The `///` lines directly above the declaration starting at byte `start` of
  // `unit`, as `//` lines (the checker does not attach doc comments; only `agni
  // doc` does).
  static std::string DocLines(const Unit* unit, size_t start) {
    if (!unit || start > unit->source->m_Text.size()) {
      return {};
    }
    const std::string_view text(unit->source->m_Text);
    std::vector<std::string_view> lines;
    size_t line_start = text.rfind('\n', start == 0 ? 0 : start - 1);
    line_start =
        line_start == std::string_view::npos || start == 0 ? 0 : line_start + 1;
    while (line_start > 0) {
      const size_t end = line_start - 1;  // the '\n' ending the previous line
      const auto before =
          end == 0 ? std::string_view::npos : text.rfind('\n', end - 1);
      const size_t begin = before == std::string_view::npos ? 0 : before + 1;
      auto line = text.substr(begin, end - begin);
      while (!line.empty() && (line.front() == ' ' || line.front() == '\t')) {
        line.remove_prefix(1);
      }
      while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) {
        line.remove_suffix(1);
      }
      if (!line.starts_with("///") || lines.size() >= 64) {
        break;
      }
      line.remove_prefix(3);
      lines.push_back(line);
      line_start = begin;
    }
    std::string out;
    for (auto it = lines.rbegin(); it != lines.rend(); ++it) {
      // A trailing backslash (even before spaces) would splice the next line
      // into the comment (C translation phase 2), so end such a line with a
      // harmless dot.
      out += "//" + std::string(*it) + (it->ends_with('\\') ? " .\n" : "\n");
    }
    return out;
  }
  const Unit* UnitOf(const std::string& module_name) const {
    for (const auto& unit : program_.units) {
      if (unit->module.name == module_name) {
        return unit.get();
      }
    }
    return nullptr;
  }

  std::string Prototype(const Unit& unit, const Function& f) {
    if (f.abi != Agni::Abi::C) {
      Refuse("only the C calling convention is spelled");
      return {};
    }
    std::string params;
    for (const auto& p : f.parameters) {
      params += (params.empty() ? "" : ", ") + Declare(p.type, CWord(p.name));
      if (failed_) {
        return {};
      }
    }
    if (params.empty()) {
      params = "void";
    }
    return DocLines(&unit, f.span.m_Start) + prefix_ + "_API " +
           Declare(f.result, f.link_name + "(" + params + ")") + ";\n";
  }

  CHeader Assemble(const std::string& prototypes) const {
    const std::string guard = prefix_ + "_H";
    std::string out = "// Generated by " + std::string(k_ToolName) +
                      " --emit-header; do not edit.\n#ifndef " + guard +
                      "\n#define " + guard +
                      "\n\n#include <stdbool.h>\n#include "
                      "<stddef.h>\n#include <stdint.h>\n\n";
    out += "#if defined(__cplusplus)\n#define " + prefix_ +
           "_STATIC_ASSERT static_assert\n" + "#define " + prefix_ +
           "_ALIGNOF(T) alignof(T)\n#define " + prefix_ +
           "_ALIGNAS(N) alignas(N)\n#else\n#define " + prefix_ +
           "_STATIC_ASSERT _Static_assert\n#define " + prefix_ +
           "_ALIGNOF(T) _Alignof(T)\n" + "#define " + prefix_ +
           "_ALIGNAS(N) _Alignas(N)\n#endif\n";
    // F-039: one header for every target of a shared library (a repo shared by
    // a Windows and a Linux build gets the same bytes), so the import spelling
    // is chosen by the C compiler, not by the build that wrote the header.
    if (shared_) {
      out += "#if defined(_WIN32)\n#define " + prefix_ +
             "_API __declspec(dllimport)\n#elif defined(__GNUC__)\n#define " +
             prefix_ +
             "_API __attribute__((visibility(\"default\")))\n#else\n#define " +
             prefix_ + "_API\n#endif\n";
    } else {
      out += "#define " + prefix_ + "_API\n";
    }
    out += "\n#if defined(__cplusplus)\nextern \"C\" {\n#endif\n\n";
    if (!simd_types_.empty()) {
      out += simd_types_;
    }
    if (!forwards_.empty()) {
      out += forwards_ + "\n";
    }
    out += definitions_ + prototypes;
    // The ABI tie: the symbol names a hash of everything above, the library
    // defines it (LoweringOptions::abi_symbol) and the header references it
    // from every translation unit, so a host built with a stale header fails to
    // link with the symbol named.
    // `/include:` on MSVC-style links (a DLL's data is reached through
    // `__imp_`).
    const std::string symbol =
        prefix_ + "_CRUX_ABI_" + Fingerprint(out).substr(0, 16);
    out += "\n// ABI check: the library generated with this header defines " +
           symbol + ".\n// \"undefined symbol " + symbol +
           "\" = this header and the library come from different builds;\n// "
           "regenerate "
           "the header with the library (" +
           std::string(k_ToolName) + " --emit-header).\n" + prefix_ +
           "_API extern const unsigned char " + symbol +
           ";\n#if defined(_MSC_VER)\n#pragma comment(linker, \"/include:" +
           (shared_ ? "__imp_" : "") + symbol +
           "\")\n#else\nstatic const unsigned char* const " + prefix_ +
           "_crux_abi_ref __attribute__((used)) = &" + symbol + ";\n#endif\n";
    out += "\n#if defined(__cplusplus)\n}\n#endif\n\n#endif // " + guard + "\n";
    return {out, symbol};
  }
};

}  // namespace

CHeader GenerateCHeader(const Program& program, const CHeaderOptions& options) {
  return Writer(program, options).Run();
}

}  // namespace Agni
