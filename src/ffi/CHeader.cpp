#include "ffi/CHeader.hpp"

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
#include "ir/DataLayout.hpp"
#include "ir/RecordLayout.hpp"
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
    for (const auto& unit : program_.m_Units) {
      for (const auto& f : unit->m_Module.m_Functions) {
        if (LibraryExport(program_, *unit, f)) {
          exports.emplace_back(unit.get(), &f);
        }
      }
    }
    std::string prototypes;
    for (const auto& [unit, f] : exports) {
      at_unit_ = unit;
      at_span_ = f->m_Span;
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
    at_unit_->m_Source->RecordError(
        "E0614", "the C header cannot spell this export: " + why, at_span_);
  }

  const Structure* Nominal(const Type& t) const {
    if (t.m_Form != Type::Form::Named || !program_.m_Structures) {
      return nullptr;
    }
    const auto found = program_.m_Structures->find(t.m_Name.Str());
    return found == program_.m_Structures->end() ? nullptr : found->second;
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
    const std::string name = t.m_Name.Str();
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
    const auto lane = Scalar(*t.m_Element);
    if (lane.empty() || t.m_Element->m_Name == "bool") {
      Refuse("`" + DisplayName(t.m_Name.Str()) + "` has no C lane type");
      return {};
    }
    const std::string name =
        "crux_" + t.m_Element->m_Name.Str() + "x" + std::to_string(t.m_Length);
    if (simd_done_.insert(name).second) {
      const auto shape = SimdLayout(t);
      const std::string guard =
          "CRUX_SIMD_" + t.m_Element->m_Name.Str() + "X" + std::to_string(t.m_Length);
      std::string upper;
      for (char c : guard) {
        upper += (c >= 'a' && c <= 'z') ? static_cast<char>(c - 'a' + 'A') : c;
      }
      simd_types_ += "#ifndef " + upper + "\n#define " + upper +
                     "\n#if defined(__clang__)\n" + "typedef " + lane + " " +
                     name + " __attribute__((ext_vector_type(" +
                     std::to_string(t.m_Length) + ")));\n#else\ntypedef struct " +
                     name + " {\n" + "    " + prefix_ + "_ALIGNAS(" +
                     std::to_string(shape.m_Align) + ") " + lane + " v[" +
                     std::to_string(t.m_Length) + "];\n} " + name +
                     ";\n#endif\n#endif\n" + AssertSize(name, shape) + "\n";
    }
    return name;
  }

  std::string AssertSize(const std::string& name, StorageLayout shape) const {
    return prefix_ + "_STATIC_ASSERT(sizeof(" + name +
           ") == " + std::to_string(shape.m_Size) + ", \"" + name +
           " size\");\n" + prefix_ + "_STATIC_ASSERT(" + prefix_ + "_ALIGNOF(" +
           name + ") == " + std::to_string(shape.m_Align) + ", \"" + name +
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
    if (t.Simd()) {
      return Simd(t);
    }
    if (const auto s = Scalar(t); !s.empty()) {
      return s;
    }
    const auto* record = Nominal(t);
    if (!record) {
      if (pointee && t.m_Form == Type::Form::Named && program_.m_Enumerations &&
          program_.m_Enumerations->contains(t.m_Name.Str())) {
        const auto name = Claim(t.m_Name.Str());
        Forward("struct", name);
        return name;
      }
      Refuse("type `" + DisplayName(t.m_Name.Str()) + "` has no C spelling");
      return {};
    }
    const auto name = Claim(t.m_Name.Str());
    if (failed_) {
      return {};
    }
    if (record->m_COpaque) {
      Forward("struct", name);
      return name;
    }
    if (record->m_Distinct) {
      DefineDistinct(*record, name);
      return name;
    }
    if (record->m_CLayout) {
      const auto laid = program_.m_NominalLayouts->find(t.m_Name.Str());
      if (laid == program_.m_NominalLayouts->end() || laid->second.m_Size == 0) {
        // C has no empty struct: an empty or unsized record is a handle.
        Forward(record->m_CUnion ? "union" : "struct", name);
        return name;
      }
      Forward(record->m_CUnion ? "union" : "struct", name);
      DefineRecord(*record, name);
      return name;
    }
    if (pointee) {
      Forward("struct", name);  // a native record: opaque to C
      return name;
    }
    Refuse("native type `" + DisplayName(t.m_Name.Str()) + "` crosses by value");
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
    switch (t.m_Form) {
      case Type::Form::Pointer:
      case Type::Form::ConstPointer: {
        std::string next =
            "*" + (constant ? std::string(" const ") : std::string()) + inner;
        const auto& element = *t.m_Element;
        if (element.m_Form == Type::Form::Array || element.FnPointer()) {
          next = "(" + next + ")";
        }
        return Declare(element, next, true, t.m_Form == Type::Form::ConstPointer);
      }
      case Type::Form::Optional:
        if (!t.NullNiche()) {
          Refuse("optional `" + DisplayName(t.m_Name.Str()) + "` has no C form");
          return {};
        }
        return Declare(*t.m_Element, inner, pointee, constant);
      case Type::Form::Array:
        if (t.m_Length == Type::k_Unsized) {
          Refuse("an unsized array has no C form");
          return {};
        }
        return Declare(*t.m_Element, inner + "[" + std::to_string(t.m_Length) + "]",
                       false, constant);
      case Type::Form::FnPointer: {
        if (!t.CFnPointer() || t.FnAbi() != Agni::Abi::C) {
          Refuse("only `extern C fn` pointers cross into C");
          return {};
        }
        std::string params;
        for (const auto& p : *t.m_Params) {
          params += (params.empty() ? "" : ", ") + Declare(p, "");
          if (failed_) {
            return {};
          }
        }
        if (t.CVariadic()) {
          params += params.empty() ? "..." : ", ...";
        }
        if (params.empty()) {
          params = "void";
        }
        return Declare(*t.m_Element, "(*" +
                                       (constant ? std::string("const ") : "") +
                                       inner + ")(" + params + ")");
      }
      case Type::Form::Named: {
        const auto b = Base(t, pointee);
        if (failed_) {
          return {};
        }
        return qualifier + b + (inner.empty() ? "" : " " + inner);
      }
      default:
        Refuse("type `" + DisplayName(t.m_Name.Str()) + "` has no C form");
        return {};
    }
  }

  void DefineDistinct(const Structure& record, const std::string& name) {
    if (!defined_.insert(name).second) {
      return;
    }
    std::string text =
        "typedef " + Declare(record.m_Fields[0].m_Type, name) + ";\n";
    if (record.m_CEnum) {
      std::string constants, defines;
      for (const auto& member : record.m_CEnumMembers) {
        const auto value = EnumValue(member.m_Value);
        if (!value) {
          Refuse("c enum constant `" + member.m_Name +
                 "` is not an integer literal");
          return;
        }
        const auto [negative, magnitude] = *value;
        const std::string constant = name + "_" + member.m_Name;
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
    if (Layout::HasBitfields(record)) {
      Refuse("c struct `" + name +
             "` has bitfields (no portable C spelling yet)");
      return;
    }
    if (Layout::PackedCap(record.m_Annotations) != 0) {
      Refuse("c struct `" + name + "` is packed (no portable C spelling yet)");
      return;
    }
    const auto laid = record_layout(program_, record);
    const auto raise = Layout::RecordAlignment(record.m_Annotations);
    std::string body, asserts;
    for (size_t i = 0; i < record.m_Fields.size(); ++i) {
      const auto& field = record.m_Fields[i];
      const auto natural = storage_layout(program_, field.m_Type);
      auto align = laid.fields[i].storage.m_Align;
      if (i == 0 && raise > align) {
        align = raise;  // the record's raise, spelled on its first member
      }
      const std::string member = CWord(field.m_Name);
      const std::string alignas_text =
          align > natural.m_Align
              ? prefix_ + "_ALIGNAS(" + std::to_string(align) + ") "
              : std::string{};
      body += "    " + alignas_text + Declare(field.m_Type, member) + ";\n";
      asserts.append(prefix_)
          .append("_STATIC_ASSERT(offsetof(")
          .append(name)
          .append(", ");
      asserts.append(member).append(") == ").append(
          std::to_string(laid.fields[i].offset));
      asserts.append(", \"").append(name).append(".").append(member).append(
          " offset\");\n");
    }
    definitions_ += DocLines(UnitOf(record.m_ModuleName), record.m_Span.m_Start) +
                    std::string(record.m_CUnion ? "union " : "struct ") + name +
                    " {\n" + body + "};\n" + AssertSize(name, laid.whole) +
                    asserts + "\n";
  }

  // The `///` lines directly above the declaration starting at byte `start` of
  // `unit`, as `//` lines (the checker does not attach doc comments; only `agni
  // doc` does).
  static std::string DocLines(const Unit* unit, size_t start) {
    if (!unit || start > unit->m_Source->m_Text.size()) {
      return {};
    }
    const std::string_view text(unit->m_Source->m_Text);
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
    for (const auto& unit : program_.m_Units) {
      if (unit->m_Module.m_Name == module_name) {
        return unit.get();
      }
    }
    return nullptr;
  }

  std::string Prototype(const Unit& unit, const Function& f) {
    if (f.m_Abi != Agni::Abi::C) {
      Refuse("only the C calling convention is spelled");
      return {};
    }
    std::string params;
    for (const auto& p : f.m_Parameters) {
      params += (params.empty() ? "" : ", ") + Declare(p.m_Type, CWord(p.m_Name));
      if (failed_) {
        return {};
      }
    }
    if (params.empty()) {
      params = "void";
    }
    return DocLines(&unit, f.m_Span.m_Start) + prefix_ + "_API " +
           Declare(f.m_Result, f.m_LinkName + "(" + params + ")") + ";\n";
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
