#include "ffi/bind_c/Generator.hpp"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <sstream>

#include "ffi/bind_c/BindC.hpp"
#include "ffi/bind_c/ClangFallback.hpp"

namespace Agni::bind_c {

std::string Text(const LibClang& clang, CXString value) {
  const char* raw = clang.clang_getCString(value);
  std::string result = raw ? raw : "";
  clang.clang_disposeString(value);
  return result;
}


Generator::Generator(const LibClang& clang, const TargetDescription& target,
          std::vector<fs::path> bound, const Overlay* overlay, bool com,
          std::map<std::string, std::vector<std::string>> implement,
          std::string strip_prefix, std::string dylib_table)
    : clang_(clang),
      windows_(std::string_view(target.os) == "windows"),
      long64_(!windows_ && target.pointer_bits == 64),
      bound_(std::move(bound)),
      overlay_(overlay),
      com_(com),
      com_implement_(std::move(implement)),
      strip_prefix_(std::move(strip_prefix)),
      dylib_table_(std::move(dylib_table)) {
  if (!dylib_table_.empty()) {
    // Claimed first: a C declaration with the same Agni name is E0611.
    Claim(dylib_table_, "dylib table", dylib_table_);
  }
}

// H9.3b: one bound file's raw text, before collect() (COM mode only).
void Generator::ScanMidlText(std::string_view text) {
  if (com_) {
    ScanMidl(text);
  }
}

void Generator::Collect(CXTranslationUnit unit) {
  unit_ = unit;
  // Macros first: a handle typedef is recognised by the macro expansion it
  // came from.
  clang_.clang_visitChildren(
      clang_.clang_getTranslationUnitCursor(unit),
      [](CXCursor cursor, CXCursor, CXClientData data) {
        static_cast<Generator*>(data)->Preprocessor(cursor);
        return kCxChildVisitContinue;
      },
      this);
  clang_.clang_visitChildren(
      clang_.clang_getTranslationUnitCursor(unit),
      [](CXCursor cursor, CXCursor, CXClientData data) {
        auto* self = static_cast<Generator*>(data);
        self->TopLevel(cursor);
        return self->Error().empty() ? kCxChildVisitContinue
                                     : kCxChildVisitBreak;
      },
      this);
  if (!error_.empty()) {
    return;
  }
  // Anonymous enums no typedef named: their constants become `pub const`.
  for (const auto& [where, cursor] : anonymous_enums_) {
    if (!enums_.contains(where)) {
      EnumConstants(cursor);
    }
  }
  if (com_) {
    ComFinish();
  }
  OverlayUnused();
}

// An overlay entry that names nothing bound is a typo or a stale name: its
// contract / grant would otherwise vanish silently, so each is reported (the
// parameter level is checked in function()).
void Generator::OverlayUnused() {
  if (!overlay_) {
    return;
  }
  for (const auto& [function, params] : overlay_->params) {
    if (!seen_functions_.contains(function)) {
      Skip("overlay", function,
           "no such function in the bound headers: its parameter "
           "contracts are not applied");
    }
  }
  for (const auto& [function, kind] : overlay_->results) {
    if (!seen_functions_.contains(function)) {
      Skip("overlay", function,
           "no such function in the bound headers: its result "
           "contract is not applied");
    }
  }
  const std::set<std::string> bound(com_interfaces_.begin(),
                                    com_interfaces_.end());
  for (const auto& [iface, config] : overlay_->interfaces) {
    if (!bound.contains(iface)) {
      Skip("overlay", iface,
           "no such COM interface bound (--com): its Share / Transfer grants "
           "are not "
           "applied");
    }
  }
  const auto report = [&](const std::string& method, const char* config) {
    const size_t dot = method.find('.');
    bool found = false;
    if (dot != std::string::npos) {
      const auto slots = com_vtbls_.find(method.substr(0, dot) + "Vtbl");
      if (slots != com_vtbls_.end() &&
          bound.contains(method.substr(0, dot))) {
        for (const ComSlot& slot : slots->second) {
          found = found || slot.name == method.substr(dot + 1);
        }
      }
    }
    if (!found) {
      Skip("overlay", method.substr(0, dot),
           Cat("no such COM method ", method, " bound (--com): its ", config,
               " config is not applied"));
    }
  };
  for (const std::string& method : overlay_->status) {
    report(method, "status");
  }
  for (const std::string& method : overlay_->unsafe_methods) {
    report(method, "unsafe");
  }
  // `[[single]]` "I.M.param": the method's slot must have that parameter.
  for (const std::string& entry : overlay_->single_params) {
    const size_t dot = entry.find('.');
    const size_t last = entry.rfind('.');
    bool found = false;
    if (dot != last) {
      const auto slots = com_vtbls_.find(entry.substr(0, dot) + "Vtbl");
      if (slots != com_vtbls_.end() && bound.contains(entry.substr(0, dot))) {
        for (const ComSlot& slot : slots->second) {
          found = found ||
                  (slot.name == entry.substr(dot + 1, last - dot - 1) &&
                   slot.params.size() > 1 &&
                   std::find(slot.params.begin() + 1, slot.params.end(),
                             entry.substr(last + 1)) != slot.params.end());
        }
      }
    }
    if (!found) {
      Skip("overlay", entry.substr(0, dot),
           Cat("no such COM parameter ", entry,
               " bound (--com): its single config is not applied"));
    }
  }
  // `[[address]]`: a type no COM wrapper parameter reached (typo, or not used
  // by --com).
  for (const std::string& type : overlay_->address_types) {
    if (!address_seen_.contains(type)) {
      Skip("overlay", type,
           "no COM wrapper parameter reaches this [[address]] type (--com): "
           "check "
           "the spelling");
    }
  }
  // `[[addref]]`: a typo, an unbound method, or a method with no borrowed
  // interface argument (the entry vouches for nothing).
  for (const auto& [key, reason] : overlay_->addref) {
    if (!addref_used_.contains(key)) {
      Skip("overlay", key.substr(0, key.find('.')),
           Cat("no borrowed interface argument of ", key,
               " (--com): its addref entry is not applied"));
    }
  }
}

// A macro clang evaluated to an integer or floating constant of C type
// `type`.
void Generator::Constant(const std::string& name, CXType type,
              const std::string& literal, std::string_view kind) {
  const int canonical = clang_.clang_getCanonicalType(type).kind;
  const char* mapped = Scalar(canonical);
  if (!mapped || std::string_view(mapped) == "c_bool") {
    Skip(kind, name, "E0606 constant of a C type with no Agni constant form");
    return;
  }
  // RF1.m (Rhift F-026, D-C374): a 64-bit integer constant is fixed-width
  // `u64` / `i64`, not `c_ulong` (Linux) vs `c_ulonglong` (Windows) for one
  // `uint64_t` / `0ULL`, so portable code passes `VK_WHOLE_SIZE` to a `u64`
  // field on every target.
  if (canonical == kCxTypeULongLong ||
      (long64_ && canonical == kCxTypeULong)) {
    mapped = "u64";
  } else if (canonical == kCxTypeLongLong ||
             (long64_ && canonical == kCxTypeLong)) {
    mapped = "i64";
  }
  const std::string agni_name = AgniName(name);
  // `enum { P_ONE = 1 }; #define P_ONE P_ONE` (glibc idiom): the macro
  // re-states the enum constant already bound, so it is dropped, not an E0611
  // collision. Only the same value: `enum { A = 1 }; #define A 2` stays a
  // collision.
  if (const auto taken = enum_constant_values_.find(agni_name);
      taken != enum_constant_values_.end() && taken->second == literal) {
    return;
  }
  if (Claim(agni_name, kind, name)) {
    constants_.push_back("pub const " + agni_name + ": " + mapped + " = " +
                         literal + ";\n");
    constant_notes_.push_back({agni_name, name, mapped});
  }
}

bool Generator::TryStringMacro(const std::string& name) {
  const auto it = string_macro_values_.find(name);
  if (it == string_macro_values_.end()) {
    return false;
  }
  const auto encoded = fallback_detail::EncodeCLiteralBody(it->second);
  if (!encoded) {
    return false;
  }
  const std::string agni_name = AgniName(name);
  if (Claim(agni_name, "macro", name)) {
    uses_cstr_ = true;
    constants_.push_back("pub const " + agni_name + ": CStr = c\"" +
                         *encoded + "\";\n");
    constant_notes_.push_back({agni_name, name, "CStr"});
  }
  return true;
}

void Generator::MacroSkipped(const std::string& name) {
  Skip("macro", name, "E0606 not an integer or floating constant");
}

std::string Generator::Render(const std::string& module,
                   const std::string& header_name) {
  std::ostringstream out;
  // No generator version in the text: a version bump must not churn
  // checked-in output (the 9c manifest carries it).
  out << Banner();
  if (AsciiCIdentifierPath(header_name)) {
    out << kBannerFrom << header_name;
  }
  out << kBannerEnd << "\nmodule " << module << ";\n";
  if (uses_cstr_) {
    out << "\nimport std::ffi::CStr;\n";
  }
  if (!com_interfaces_.empty() || com_guid_) {
    out << (com_memory_ ? "\nimport std::memory;\n" : "\n")
        << (com_bstr_ ? "import std::os::windows::bstr;\n" : "")
        << "import std::os::windows::com;\n";
  }
  for (const std::string& item : items_) {
    out << "\n" << item;
  }
  if (!dylib_table_.empty()) {
    out << "\n/// The bound functions as a dynamic-load table: fill it with\n"
        << "/// `(move lib).load_table<" << dylib_table_
        << ">()` (std::dylib); a symbol "
        << "the library lacks\n/// is DylibError `missing` naming it.\n"
        << "pub reflect c struct " << dylib_table_ << " {\n";
    for (const std::string& field : table_fields_) {
      out << field;
    }
    out << "}\n";
  }
  if (!constants_.empty()) {
    out << "\n";
    for (const std::string& item : constants_) {
      out << item;
    }
  }
  if (!skipped_.empty()) {
    out << "\n// Not bound:\n";
    for (const std::string& line : skipped_) {
      out << "// " << line << "\n";
    }
  }
  return out.str();
}

std::vector<std::string> Generator::ManifestItems() const {
  std::vector<std::string> result = manifest_;
  for (const ConstantNote& c : constant_notes_) {
    result.push_back(
        "\n[[item]]\nkind = \"constant\"\nname = " + TomlQuote(c.agni_name) +
        "\nc_name = " + TomlQuote(c.c_name) +
        "\ntype = " + TomlQuote(c.type) + "\n");
  }
  return result;
}

bool Generator::AsciiCIdentifierPath(std::string_view name) {
  if (name.empty()) {
    return false;
  }
  for (char c : name) {
    const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                    (c >= '0' && c <= '9') || c == '_' || c == '.' ||
                    c == '-';
    if (!ok) {
      return false;
    }
  }
  return true;
}

Generator::Location Generator::CursorLocation(CXCursor cursor) const {
  CXFile file = nullptr;
  unsigned line = 0, column = 0, offset = 0;
  clang_.clang_getFileLocation(clang_.clang_getCursorLocation(cursor), &file,
                               &line, &column, &offset);
  Location result;
  if (file) {
    result.file = Text(clang_, clang_.clang_getFileName(file));
  }
  result.offset = offset;
  return result;
}

bool Generator::InBoundFile(CXCursor cursor) const {
  const Location where = CursorLocation(cursor);
  if (where.file.empty()) {
    return false;
  }
  const fs::path path = CanonicalOrEmpty(where.file);
  for (const fs::path& root : bound_) {
    if (Under(path, root)) {
      return true;
    }
  }
  return false;
}

std::string Generator::Spelling(CXCursor cursor) const {
  return Text(clang_, clang_.clang_getCursorSpelling(cursor));
}

void Generator::Skip(std::string_view kind, const std::string& name,
          std::string_view reason) {
  std::string line(kind);
  line += ' ';
  line += name.empty()             ? std::string("<anonymous>")
          : AsciiCIdentifier(name) ? name
                                   : std::string("<non-ASCII name>");
  line += ": ";
  line += reason;
  skipped_.push_back(std::move(line));
  skips_.push_back({std::string(kind),
                    name.empty() ? std::string("<anonymous>")
                    : AsciiCIdentifier(name)
                        ? name
                        : std::string("<non-ASCII name>"),
                    std::string(reason)});
}

// R6a.9c manifest: the bound file `cursor` comes from, relative to its
// include root.
std::string Generator::Origin(CXCursor cursor) const {
  const fs::path path = CanonicalOrEmpty(CursorLocation(cursor).file);
  for (const fs::path& root : bound_) {
    if (!path.empty() && Under(path, root)) {
      const std::string relative =
          path.lexically_relative(root).generic_string();
      return SafeRelativePath(relative) ? relative
                                        : std::string("<non-ASCII path>");
    }
  }
  return "<unknown>";
}

// Strips the sugar a raw `kind` test must not see: an attributed type (`T*
// _Nonnull`, kept by CXTranslationUnit_IncludeAttributedTypes so nullability
// survives) and elaboration.
CXType Generator::Unwrap(CXType type) const {
  for (;;) {
    if (type.kind == kCxTypeAttributed) {
      type = clang_.clang_Type_getModifiedType(type);
    } else if (type.kind == kCxTypeElaborated) {
      type = clang_.clang_Type_getNamedType(type);
    } else {
      return type;
    }
  }
}

// Declared nullability of a C pointer type (`_Nonnull` / `_Nullable`), empty
// for a non-pointer. Plain C pointers are "unspecified".
std::string Generator::Nullability(CXType type) const {
  if (clang_.clang_getCanonicalType(type).kind != kCxTypePointer) {
    return "";
  }
  switch (clang_.clang_Type_getNullability(type)) {
    case 0:
      return "nonnull";
    case 1:
    case 4:  // _Nullable_result
      return "nullable";
    default:
      return "unspecified";
  }
}

// `{ name = "n", nullability = "x" }` (nullability only for pointers).
std::string Generator::Part(
    const std::string& name, CXType type,
    const std::optional<Contract>& contract) const {
  std::string result = "{ name = " + TomlQuote(name);
  if (const std::string null = Nullability(type); !null.empty()) {
    result += ", nullability = " + TomlQuote(null);
  }
  if (contract) {
    result += ", contract = " + TomlQuote(contract->kind);
    if (!contract->len.empty()) {
      result += ", len = " + TomlQuote(contract->len);
    }
  }
  return result + " }";
}

// One `[[item]]` table per emitted item, in output order.
void Generator::Note(std::string_view kind, const std::string& agni_name,
          const std::string& c_name, const std::string& from,
          const std::string& extra) {
  std::string entry = "\n[[item]]\nkind = " + TomlQuote(kind);
  entry += "\nname = " + TomlQuote(agni_name);
  entry += "\nc_name = " + TomlQuote(c_name);
  if (!from.empty()) {
    entry += "\norigin = " + TomlQuote(from);
  }
  entry += "\n" + extra;
  manifest_.push_back(std::move(entry));
}

// D985: one Agni namespace for every emitted item; a second C entity mapping
// to a taken name (C tag vs ordinary name, keyword escape `type` vs `type_`)
// is E0611. CI.3 (D-CI3-1): one `--dylib-table` field, the bound function's
// type as an extern fn pointer; `@link::name` keeps the C symbol when the
// Agni name differs. Bounded: a symbol over dylib_table_max_symbol bytes
// stays out (noted), past dylib_table_max_fields fails.
void Generator::TableField(const std::string& agni_name, const std::string& symbol,
                const char* abi, const std::string& types,
                const std::string& result) {
  if (symbol.size() > kDylibTableMaxSymbol) {
    Skip("dylib table", symbol,
         "symbol name over 1024 bytes (not in the table)");
    return;
  }
  if (table_fields_.size() >= kDylibTableMaxFields) {
    if (error_.empty()) {
      error_ = "--dylib-table: the header binds more than 65536 functions";
    }
    return;
  }
  std::string field;
  if (agni_name != symbol) {
    field = Cat("    @link::name(\"", symbol, "\")\n");
  }
  field += Cat("    pub ", agni_name, ": extern ", abi, " fn(", types, ")",
               result, ";\n");
  table_fields_.push_back(std::move(field));
}

bool Generator::Claim(const std::string& agni_name, std::string_view kind,
           const std::string& c_name) {
  auto [it, fresh] =
      names_.emplace(agni_name, std::string(kind) + " " + c_name);
  if (fresh) {
    return true;
  }
  std::string message = "error[E0611]: C ";
  message += kind;
  message += ' ';
  message += c_name;
  message += " maps to Agni name ";
  message += agni_name;
  message += ", already taken by C ";
  message += it->second;
  collisions_.push_back(std::move(message));
  return false;
}

void Generator::TopLevel(CXCursor cursor) {
  if (!InBoundFile(cursor)) {
    return;
  }
  const std::string name = Spelling(cursor);
  switch (cursor.kind) {
    case kCxCursorFunctionDecl:
      BindFunction(cursor, name);
      break;
    case kCxCursorStructDecl:
      if (clang_.clang_isCursorDefinition(cursor) &&
          !clang_.clang_Cursor_isAnonymous(cursor)) {
        Record(cursor, name, name);
      }
      break;
    case kCxCursorTypedefDecl:
      TypedefDecl(cursor, name);
      break;
    case kCxCursorUnionDecl:
      if (clang_.clang_isCursorDefinition(cursor) &&
          !clang_.clang_Cursor_isAnonymous(cursor)) {
        Record(cursor, name, name);
      }
      break;
    case kCxCursorEnumDecl:
      if (!clang_.clang_isCursorDefinition(cursor)) {
        break;
      }
      if (clang_.clang_Cursor_isAnonymous(cursor)) {
        anonymous_enums_.emplace_back(CursorLocation(cursor), cursor);
      } else {
        EnumDecl(cursor, name);
      }
      break;
    case kCxCursorVarDecl: {
      // R6a.9d: a `const` variable with a constant initializer (Vulkan's
      // 64-bit flag bits, `static const VkAccessFlagBits2 VK_ACCESS_2_.. =
      // 0x..ULL;`) is a constant.
      const CXType type = clang_.clang_getCursorType(cursor);
      const std::string literal =
          clang_.clang_isConstQualifiedType(type)
              ? EvaluatedLiteral(clang_, clang_.clang_Cursor_Evaluate(cursor))
              : std::string();
      if (name.starts_with("crux_")) {
        // The generator's own names (`crux_bind_c_macro_N`) never come from a
        // header.
        Skip(
            "variable", name,
            "name reserved by the " + std::string(BrandTitle()) + " runtime");
      } else if (literal.empty() || !AsciiCIdentifier(name)) {
        Skip("variable", name, "C globals are not bound yet");
      } else {
        Constant(name, type, literal, "variable");
      }
      break;
    }
    default:
      break;
  }
}

}  // namespace Agni::bind_c
