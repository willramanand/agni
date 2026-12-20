#include "ffi/bind_c/Generator.hpp"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <sstream>

#include "ffi/bind_c/bind_c.h"
#include "ffi/bind_c/clang_fallback.h"

namespace crux::bind_c {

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
        static_cast<Generator*>(data)->TopLevel(cursor);
        return kCxChildVisitContinue;
      },
      this);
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
    throw Failure(
        "--dylib-table: the header binds more than 65536 functions");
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

// H9.3b: `DEFINE_GUID(IID_X, l, w1, w2, b1, .., b8)` in a bound header: X's
// IID. Header text is untrusted: exactly 12 arguments, each part an integer
// literal within its C type, the name an `IID_` identifier; two different
// values for one name drop the IID (no guessing).
void Generator::DefineGuid(const std::vector<std::string>& args) {
  if (args.size() != 12 || !args[0].starts_with("IID_") ||
      !AsciiCIdentifier(args[0])) {
    return;
  }
  std::array<unsigned long long, 11> parts{};
  for (size_t i = 0; i < 11; ++i) {
    std::string_view literal = args[i + 1];
    while (!literal.empty() &&
           std::string_view("uUlL").find(literal.back()) !=
               std::string_view::npos) {
      literal.remove_suffix(1);
    }
    int base = 10;
    if (literal.starts_with("0x") || literal.starts_with("0X")) {
      literal.remove_prefix(2);
      base = 16;
    }
    const unsigned long long limit = i == 0  ? 0xFFFFFFFFull
                                     : i < 3 ? 0xFFFFull
                                             : 0xFFull;
    const auto [end, error] = std::from_chars(
        literal.data(), literal.data() + literal.size(), parts[i], base);
    if (literal.empty() || error != std::errc() ||
        end != literal.data() + literal.size() || parts[i] > limit) {
      return;
    }
  }
  RecordGuid(args[0].substr(4), parts);
}

void Generator::RecordGuid(const std::string& name,
                const std::array<unsigned long long, 11>& parts) {
  if (const auto [it, fresh] = guids_.emplace(name, parts);
      !fresh && it->second != parts) {
    bad_guids_.insert(name);
  }
}

// H9.3b: MIDL headers (wincodec.h, objidlbase.h) carry most IIDs only as
// `MIDL_INTERFACE("8-4-4-4-12") X` in their C++ section, which a C parse
// never expands; the bound file's raw text is scanned for that exact shape.
// Untrusted text: the uuid is exactly 36 characters of hex digits and dashes
// at fixed positions, the name an ASCII identifier of at most 256 bytes;
// anything else is ignored. Same conflict rule as DEFINE_GUID.
void Generator::ScanMidl(std::string_view text) {
  static constexpr std::string_view kOpen = "MIDL_INTERFACE(\"";
  for (size_t at = text.find(kOpen); at != std::string_view::npos;
       at = text.find(kOpen, at + 1)) {
    size_t i = at + kOpen.size();
    if (text.size() - i < 38 || text.substr(i + 36, 2) != "\")") {
      continue;
    }
    const std::string_view uuid = text.substr(i, 36);
    i += 38;
    while (i < text.size() && (text[i] == ' ' || text[i] == '\t' ||
                               text[i] == '\r' || text[i] == '\n')) {
      ++i;
    }
    size_t end = i;
    while (end < text.size() && end - i <= 256 &&
           (std::isalnum(static_cast<unsigned char>(text[end])) ||
            text[end] == '_')) {
      ++end;
    }
    const std::string name(text.substr(i, end - i));
    if (name.empty() || name.size() > 256 || !AsciiCIdentifier(name)) {
      continue;
    }
    std::array<unsigned long long, 11> parts{};
    if (ParseUuid(uuid, parts)) {
      RecordGuid(name, parts);
    }
  }
}

bool Generator::ParseUuid(std::string_view uuid,
                      std::array<unsigned long long, 11>& parts) {
  // Groups: 8-4-4-4-12; parts 3..10 are the last 16 digits as bytes.
  static constexpr std::array<std::pair<size_t, size_t>, 11> kSpans{
      {{0, 8},
       {9, 4},
       {14, 4},
       {19, 2},
       {21, 2},
       {24, 2},
       {26, 2},
       {28, 2},
       {30, 2},
       {32, 2},
       {34, 2}}};
  if (uuid.size() != 36 || uuid[8] != '-' || uuid[13] != '-' ||
      uuid[18] != '-' || uuid[23] != '-') {
    return false;
  }
  for (size_t k = 0; k < kSpans.size(); ++k) {
    const std::string_view digits =
        uuid.substr(kSpans[k].first, kSpans[k].second);
    for (const char c : digits) {
      if (!std::isxdigit(static_cast<unsigned char>(c))) {
        return false;
      }
    }
    std::from_chars(digits.data(), digits.data() + digits.size(), parts[k],
                    16);
  }
  return true;
}

std::string Generator::Hex(unsigned long long value) {
  char buffer[24];
  std::snprintf(buffer, sizeof buffer, "0x%llx", value);
  return buffer;
}

// H9.3b: after the visit (slots and interfaces are both known): per interface
// its IID, the overlay's Share / Transfer grants, and one wrapper method per
// non-IUnknown slot.
void Generator::ComFinish() {
  for (const std::string& iface : com_interfaces_) {
    if (com_with_iid_.contains(iface)) {
      const auto& g = guids_.at(iface);
      std::string bytes;
      for (size_t i = 3; i < 11; ++i) {
        bytes += (i > 3 ? ", " : "") + Hex(g[i]);
      }
      items_.push_back(Cat(
          "pub fn ", iface, ".iid(): com::Guid {\n    return com::Guid { ",
          "data1: ", Hex(g[0]), ", data2: ", Hex(g[1]),
          ", data3: ", Hex(g[2]), ", data4: [", bytes, "] };\n}\n"));
    } else {
      Skip("interface", iface,
           bad_guids_.contains(iface)
               ? Cat("IID_", iface,
                     " is defined twice with different values: no "
                     "com::Interface")
               : Cat("no DEFINE_GUID IID_", iface, " or MIDL_INTERFACE(..) ",
                     iface, " in the bound headers: no com::Interface"));
    }
    if (overlay_) {
      if (const auto it = overlay_->interfaces.find(iface);
          it != overlay_->interfaces.end()) {
        // D-C75: the citation is the invariant (overlay strings are
        // printable, one line, bounded by the reader).
        if (!it->second.transfer.empty()) {
          items_.push_back("/// SAFETY(ffi): " + it->second.transfer + "\n" +
                           iface + " impl unsafe Transfer;\n");
        }
        if (!it->second.share.empty()) {
          items_.push_back("/// SAFETY(ffi): " + it->second.share + "\n" +
                           iface + " impl unsafe Share;\n");
        }
      }
    }
    const auto slots = com_vtbls_.find(iface + "Vtbl");
    if (slots == com_vtbls_.end()) {
      continue;
    }
    std::set<std::string> methods{"iid"};
    for (const ComSlot& slot : slots->second) {
      if (slot.name == "QueryInterface" || slot.name == "AddRef" ||
          slot.name == "Release") {
        continue;  // Com<T> owns these
      }
      if (!methods.insert(AgniName(slot.name)).second) {
        Skip("method", slot.name,
             "of " + iface + ": a second slot with this name");
        continue;
      }
      std::string reason;
      com_slot_ = true;
      auto wrapper = ComWrapper(iface, slot, reason);
      com_slot_ = false;
      if (wrapper) {
        items_.push_back(std::move(*wrapper));
      } else {
        Skip("method", slot.name, Cat("of ", iface, ": ", reason));
      }
    }
    if (com_implement_.contains(iface)) {
      std::string reason;
      if (auto server = ComServer(iface, com_implement_.at(iface),
                                  slots->second, methods, reason)) {
        items_.push_back(std::move(*server));
      } else {
        Skip("interface", iface,
             "no " + std::string(BrandTitle()) +
                 " implementation (X.implement): " + reason);
      }
    }
  }
  for (const auto& [name, bases] : com_implement_) {
    if (std::ranges::find(com_interfaces_, name) == com_interfaces_.end()) {
      Skip("interface", name, "--com-implement names no bound COM interface");
    }
  }
}

// A public C record or enum need not promise Copy. Both wrappers and server
// thunks forward these by-value arguments exactly once.
bool Generator::MoveComValue(CXType arg) {
  const auto kind = clang_.clang_getCanonicalType(arg).kind;
  return kind == kCxTypeRecord || kind == kCxTypeEnum;
}

// H9.3d (D-C73, D-C398): Agni-implemented `iface` objects. `ifaceImpl` = one
// method per slot after IUnknown's with the slot's raw C parameters (callers
// are foreign code), one generic `extern C` thunk per slot over
// `com::Object<ifaceVtbl, T>`, and `iface.implement(value)` building the
// vtable. QueryInterface answers IUnknown, `iface` and each base the caller
// listed (`--com-implement X:Base`, D-C399; libclang gives C vtables no base
// list, and a same-shape unrelated interface must not answer S_OK). A listed
// base needs an IID and slots of its own whose slot list (names + types after
// `this`) starts `iface`'s (never an IUnknown-only marker such as
// IAgileObject: that is a promise), since the object hands out one pointer
// for all of them.
std::optional<std::string> Generator::ComServer(const std::string& iface,
                                     const std::vector<std::string>& bases,
                                     const std::vector<ComSlot>& slots,
                                     std::set<std::string>& methods,
                                     std::string& reason) {
  const std::string vtbl = iface + "Vtbl";
  if (!com_with_iid_.contains(iface)) {
    reason = "no IID";
    return std::nullopt;
  }
  if (com_partial_.contains(vtbl)) {
    reason = "a slot is not bound";
    return std::nullopt;
  }
  // IUnknown's slots by their C types (typedefs as HRESULT / REFIID / ULONG
  // seen through): `long(X*, const GUID*, void**)`, `unsigned long(X*)`
  // twice.
  const auto canonical = [&](CXType t) {
    return clang_.clang_getCanonicalType(t);
  };
  const auto pointee = [&](CXType t) {
    return canonical(clang_.clang_getPointeeType(canonical(t)));
  };
  const auto shaped = [&](size_t i, const char* name, bool query) {
    if (slots.size() <= i || slots[i].name != name ||
        slots[i].types.empty() || slots[i].types[0] != iface + "*") {
      return false;
    }
    const CXType f = slots[i].function;
    const int args = clang_.clang_getNumArgTypes(f);
    const auto result = canonical(clang_.clang_getResultType(f)).kind;
    if (!query) {
      return args == 1 && result == kCxTypeULong;
    }
    if (args != 3 || result != kCxTypeLong) {
      return false;
    }
    const CXType riid = clang_.clang_getArgType(f, 1);
    const CXType ppv = clang_.clang_getArgType(f, 2);
    const CXType guid = pointee(riid);
    return canonical(riid).kind == kCxTypePointer &&
           guid.kind == kCxTypeRecord &&
           clang_.clang_isConstQualifiedType(guid) != 0 &&
           Spelling(clang_.clang_getTypeDeclaration(guid)) == "_GUID" &&
           canonical(ppv).kind == kCxTypePointer &&
           pointee(ppv).kind == kCxTypePointer &&
           canonical(clang_.clang_getPointeeType(pointee(ppv))).kind ==
               kCxTypeVoid;
  };
  if (!shaped(0, "QueryInterface", true) || !shaped(1, "AddRef", false) ||
      !shaped(2, "Release", false)) {
    reason = "the vtable does not start with IUnknown's three slots";
    return std::nullopt;
  }
  const std::string impl = iface + "Impl";
  const std::string prefix = iface + "_impl_";
  std::vector<std::string> own{impl, iface + ".implement"};
  for (const ComSlot& slot : slots) {
    own.push_back(prefix + slot.name);
  }
  for (const std::string& name : own) {
    if (names_.contains(name)) {
      reason = name + " is a bound C name";
      return std::nullopt;
    }
  }
  if (!methods.insert("implement").second) {
    reason = "a slot is named implement";
    return std::nullopt;
  }
  for (const std::string& name : own) {
    names_.emplace(name,
                   std::string(BrandTitle()) + " implementation of " + iface);
  }
  // The listed interfaces this object also is (checked vtable prefixes), for
  // QueryInterface.
  std::string iids = iface + ".iid()";
  size_t iid_count = 1;
  std::set<std::string> answered{iface, "IUnknown"};
  for (const std::string& base : bases) {
    if (!answered.insert(base).second) {
      continue;
    }
    const auto other = com_vtbls_.find(base + "Vtbl");
    bool prefix_of =
        std::ranges::find(com_interfaces_, base) != com_interfaces_.end() &&
        com_with_iid_.contains(base) && other != com_vtbls_.end() &&
        !com_partial_.contains(base + "Vtbl") &&
        other->second.size() < slots.size() && other->second.size() > 3;
    for (size_t i = 0; prefix_of && i < other->second.size(); ++i) {
      const auto& a = other->second[i].types;
      const auto& b = slots[i].types;
      prefix_of = other->second[i].name == slots[i].name &&
                  a.size() == b.size() &&
                  std::equal(a.begin() + 1, a.end(), b.begin() + 1);
    }
    if (!prefix_of) {
      reason = "base ";
      reason += base;
      reason +=
          " is no bound COM interface with an IID whose own slots start ";
      reason += iface;
      reason += "'s";
      return std::nullopt;
    }
    iids += ", " + base + ".iid()";
    ++iid_count;
  }
  const std::string bound = "<T: " + impl + " + Share + Transfer>";
  const std::string object = "com::Object<" + vtbl + ", T>";
  std::string out = Cat(
      "/// `", iface, "` implemented in ", BrandTitle(),
      ": one method per vtable slot after "
      "IUnknown's, with\n/// the slot's raw C parameters (the callers are "
      "foreign code: check every pointer).\n/// `",
      iface, ".implement(value)` makes an object.\npub interface ", impl,
      " {\n");
  std::string thunks;
  std::string table;
  for (size_t s = 0; s < slots.size(); ++s) {
    const ComSlot& slot = slots[s];
    const std::vector<std::string>& types = slot.types;
    const std::string& result = types.back();
    const size_t count = types.size() - 1;
    // Parameter names: the C names where usable, else argN; `this_` for
    // `this`.
    std::set<std::string> taken{"this_", "self", "T"};
    std::vector<std::string> names{"this_"};
    std::string args;
    const bool member = count >= 2 && types[1] == result && !result.empty() &&
                        result.ends_with('*') &&
                        count == slot.params.size() + 1;
    for (size_t i = 1; i < count; ++i) {
      const size_t c = member && i >= 2 ? i - 1 : i;
      std::string name = member && i == 1 ? "result" : "";
      if (name.empty() && c < slot.params.size() &&
          AsciiCIdentifier(slot.params[c])) {
        name = AgniName(slot.params[c]);
      }
      if (name.empty() || !taken.insert(name).second) {
        // argN may itself be a C parameter's name: take the first free
        // spelling.
        name = "arg" + std::to_string(i);
        while (!taken.insert(name).second) {
          name += '_';
        }
      }
      names.push_back(name);
      // The member ABI inserts an extra result pointer before the C
      // arguments.
      const bool move =
          !(member && i == 1) &&
          MoveComValue(clang_.clang_getArgType(slot.function, unsigned(c)));
      args += Cat(i > 1 ? ", " : "", move ? "move " : "", name);
    }
    std::string params;
    for (size_t i = 0; i < count; ++i) {
      params += Cat(i ? ", " : "", names[i], ": ", types[i]);
    }
    const std::string returns = result.empty() ? "" : ": " + result;
    std::string body;
    if (s == 0) {
      body = Cat("    let iids: com::Guid[", std::to_string(iid_count),
                 "] = [", iids, "];\n",
                 "    /// SAFETY(ffi): COM calls a slot with this object's "
                 "own interface "
                 "pointer.\n    unsafe {\n        return ",
                 object, ".query(this_, ", names[1], ", ", names[2],
                 ", &iids);\n    }\n");
    } else if (s < 3) {
      body =
          Cat("    /// SAFETY(ffi): COM calls a slot with this object's own "
              "interface "
              "pointer.\n    unsafe {\n        return ",
              object, s == 1 ? ".add_ref" : ".release", "(this_);\n    }\n");
    } else {
      const std::string method = AgniName(slot.name);
      out += Cat("    fn ", method, "(self: &Self", count > 1 ? ", " : "",
                 params.substr(params.find(',') == std::string::npos
                                   ? params.size()
                                   : params.find(',') + 2),
                 ")", returns, ";\n");
      body =
          Cat("    /// SAFETY(ffi): COM calls a slot with this object's own "
              "interface "
              "pointer, holding a\n    /// reference for the call.\n    "
              "unsafe {\n"
              "        ",
              result.empty() ? "" : "return ", "(*", object,
              ".value_of(this_)).", method, "(", args, ");\n    }\n");
    }
    thunks += Cat("extern C fn ", prefix, slot.name, bound, "(", params, ")",
                  returns, " {\n", body, "}\n\n");
    table += Cat("        ", AgniName(slot.name), ": ", prefix, slot.name,
                 "<T>,\n");
  }
  out += "}\n\n" + thunks;
  out += Cat("/// A new ", BrandTitle(), " `", iface,
             "` object over `value` (count 1): COM callers reach its `", impl,
             "`\n/// methods, QueryInterface answers IUnknown, ", iface,
             " and its bases, the last Release drops `value`.\npub fn ",
             iface, ".implement", bound, "(value: T): com::Com<", iface,
             "> {\n    let vtbl = ", vtbl, " {\n", table,
             "    };\n    /// SAFETY(ffi): ", iface,
             "'s vtable, every slot this object's thunk.\n    unsafe {\n     "
             "   return "
             "com::new_object<",
             iface, ", ", vtbl, ", T>(move value, move vtbl);\n    }\n}\n");
  return out;
}

// `X**` (pointer to pointer to a bound COM interface with an IID): that
// interface's name. `X* const*` is an input array (ID3D12Device.Evict), never
// an out-parameter.
std::string Generator::ComOutInterface(CXType type) {
  const CXType outer = clang_.clang_getCanonicalType(type);
  if (outer.kind != kCxTypePointer) {
    return "";
  }
  const CXType inner =
      clang_.clang_getCanonicalType(clang_.clang_getPointeeType(outer));
  if (inner.kind != kCxTypePointer ||
      clang_.clang_isConstQualifiedType(inner)) {
    return "";
  }
  const CXType record =
      clang_.clang_getCanonicalType(clang_.clang_getPointeeType(inner));
  if (record.kind != kCxTypeRecord) {
    return "";
  }
  const CXCursor definition = clang_.clang_getCursorDefinition(
      clang_.clang_getTypeDeclaration(record));
  const auto it = records_.find(CursorLocation(definition));
  return it != records_.end() && com_with_iid_.contains(it->second)
             ? it->second
             : "";
}

// Whether parameter `index` of a slot carries the SAL annotation `name`
// (`_In_`, `_Inout_`..), spelled as SAL or as its MIDL `__RPC__` form.
bool Generator::SlotSal(const ComSlot& slot, int index, std::string_view name) {
  if (index < 0 || size_t(index) >= slot.windows.size()) {
    return false;
  }
  const auto& sites = sal_[slot.file];
  const auto [from, to] = slot.windows[size_t(index)];
  for (auto site = sites.upper_bound(from);
       site != sites.end() && site->first <= to; ++site) {
    if (site->second.name == name) {
      return true;
    }
  }
  const auto& rpc = rpc_sal_[slot.file];
  for (auto site = rpc.upper_bound(from);
       site != rpc.end() && site->first <= to; ++site) {
    if (site->second == name) {
      return true;
    }
  }
  return false;
}

// Whether parameter `index` of a slot carries a sized SAL annotation
// (`_Out_writes_(n)`,
// `_In_reads_(n)`, `_Inout_updates_(n)`, `_Outptr_result_buffer_(n)`, ..): an
// array, never the single out slot a `Com<Y>` wrapper passes.
bool Generator::SlotSized(const ComSlot& slot, int index) {
  if (index < 0 || size_t(index) >= slot.windows.size()) {
    return false;
  }
  const auto& sites = sal_[slot.file];
  const auto [from, to] = slot.windows[size_t(index)];
  for (auto site = sites.upper_bound(from);
       site != sites.end() && site->first <= to; ++site) {
    const std::string_view kind = SalKind(site->second.name)
                                      ? SalKind(site->second.name)
                                      : std::string_view();
    if (kind.starts_with("reads") || kind.starts_with("writes")) {
      return true;
    }
  }
  const auto& sized = sal_sized_[slot.file];
  const auto first = sized.upper_bound(from);
  return first != sized.end() && *first <= to;
}

// Whether parameter `index` of a slot carries an explicit single-element
// out-slot annotation (single_out_name: `_COM_Outptr_`, `_Out_`,
// `__RPC__deref_out_opt`, ..) and no sized one (D-C358).
bool Generator::SlotSingleOut(const ComSlot& slot, int index) {
  if (index < 0 || size_t(index) >= slot.windows.size() ||
      SlotSized(slot, index)) {
    return false;
  }
  const auto [from, to] = slot.windows[size_t(index)];
  const auto& outs = out_slot_[slot.file];
  const auto first = outs.upper_bound(from);
  return first != outs.end() && *first <= to;
}

// H9.3e (D-C359): an integer parameter whose name says it counts something
// (`NumViews`, `cCount`, `nItems`, `cbSize`, `Count`, `BufferSize`,
// `Length`): SAL / MIDL may annotate the pointer beside it as one element
// although the callee reads or writes that many.
bool Generator::CountName(std::string_view name) {
  std::string lower(name);
  for (char& c : lower) {
    c = char(std::tolower(static_cast<unsigned char>(c)));
  }
  const auto has = [&](std::string_view part) {
    return lower.find(part) != lower.npos;
  };
  if (has("num") || has("count") || has("elements") ||
      lower.ends_with("size") || lower.ends_with("length") ||
      lower.ends_with("len") || lower == "n" || lower == "c") {
    return true;
  }
  // Hungarian count prefixes: `c` / `cb` / `cch` / `n` before an upper-case
  // letter or digit.
  for (std::string_view prefix : {"cch", "cb", "c", "n"}) {
    if (name.size() > prefix.size() && name.starts_with(prefix)) {
      const char next = name[prefix.size()];
      if ((next >= 'A' && next <= 'Z') || (next >= '0' && next <= '9') ||
          next == '_') {
        return true;
      }
    }
  }
  return false;
}

// H9.3e (D-C362): an interface parameter whose name says it is a COM
// aggregation's controlling unknown (`pUnkOuter`, `punkOuter`, `pCtrlUnk`,
// `pUnkControlling`, `controllingUnknown`, `OuterObject`). The inner object
// keeps that pointer WITHOUT AddRef (COM aggregation rules), so a borrow
// would let safe code drop the outer while the inner still delegates AddRef /
// QueryInterface to it. Matched loosely: a false hit only costs an `unsafe
// fn`.
bool Generator::AggregationOuterName(std::string_view name) {
  std::string lower(name);
  for (char& c : lower) {
    c = char(std::tolower(static_cast<unsigned char>(c)));
  }
  const auto has = [&](std::string_view part) {
    return lower.find(part) != lower.npos;
  };
  return has("outer") || has("ctrlunk") || has("unkcontrol") ||
         has("controlling");
}

bool Generator::IntegerType(CXType type) {
  switch (clang_.clang_getCanonicalType(type).kind) {
    case kCxTypeCharU:
    case kCxTypeUChar:
    case kCxTypeUShort:
    case kCxTypeUInt:
    case kCxTypeULong:
    case kCxTypeULongLong:
    case kCxTypeUInt128:
    case kCxTypeCharS:
    case kCxTypeSChar:
    case kCxTypeShort:
    case kCxTypeInt:
    case kCxTypeLong:
    case kCxTypeLongLong:
    case kCxTypeInt128:
      return true;
    default:
      return false;
  }
}

// H9.3e (D-C360): an integer that holds a CPU / GPU address (d3d12.h
// `D3D12_CPU_DESCRIPTOR_HANDLE { SIZE_T ptr; }`,
// `D3D12_GPU_VIRTUAL_ADDRESS`): any typedef or record name on the sugar chain
// containing `HANDLE` / `ADDRESS` (any case) or listed under overlay
// `[[address]]`, or a record whose sole field is a pointer-sized integer
// named `ptr` / `address` / `addr`. Passing one lets the callee write
// anywhere.
bool Generator::AddressLike(CXType type) {
  const auto named = [&](const std::string& name) {
    if (overlay_ && overlay_->address_types.contains(name)) {
      address_seen_.insert(name);
      return true;
    }
    std::string upper(name);
    for (char& c : upper) {
      c = char(std::toupper(static_cast<unsigned char>(c)));
    }
    return upper.find("HANDLE") != upper.npos ||
           upper.find("ADDRESS") != upper.npos;
  };
  CXType at = Unwrap(type);
  for (int depth = 0; at.kind == kCxTypeTypedef && depth < 64; ++depth) {
    const CXCursor declaration = clang_.clang_getTypeDeclaration(at);
    if (named(Spelling(declaration))) {
      return true;
    }
    at = Unwrap(clang_.clang_getTypedefDeclUnderlyingType(declaration));
  }
  const CXType canonical = clang_.clang_getCanonicalType(type);
  if (canonical.kind != kCxTypeRecord) {
    return false;
  }
  const CXCursor definition = clang_.clang_getCursorDefinition(
      clang_.clang_getTypeDeclaration(canonical));
  if (Invalid(definition)) {
    return false;
  }
  if (named(Spelling(definition))) {
    return true;
  }
  struct Fields {
    Generator* self;
    int count;
    bool address;
  } fields{this, 0, false};
  clang_.clang_visitChildren(
      definition,
      [](CXCursor child, CXCursor, CXClientData data) {
        auto& f = *static_cast<Fields*>(data);
        if (child.kind == kCxCursorFieldDecl) {
          ++f.count;
          const std::string name = f.self->Spelling(child);
          const CXType field = f.self->clang_.clang_getCursorType(child);
          f.address = f.self->IntegerType(field) &&
                      f.self->clang_.clang_Type_getSizeOf(field) >= 4 &&
                      (name == "ptr" || name == "address" || name == "addr");
        }
        return kCxChildVisitContinue;
      },
      &fields);
  return fields.count == 1 && fields.address;
}

bool Generator::GuidPointer(CXType type) {
  const CXType outer = clang_.clang_getCanonicalType(type);
  if (outer.kind != kCxTypePointer) {
    return false;
  }
  const CXType record =
      clang_.clang_getCanonicalType(clang_.clang_getPointeeType(outer));
  return record.kind == kCxTypeRecord &&
         Spelling(clang_.clang_getTypeDeclaration(record)) == "_GUID";
}

bool Generator::VoidOut(CXType type) {
  const CXType outer = clang_.clang_getCanonicalType(type);
  if (outer.kind != kCxTypePointer) {
    return false;
  }
  const CXType inner =
      clang_.clang_getCanonicalType(clang_.clang_getPointeeType(outer));
  return inner.kind == kCxTypePointer &&
         !clang_.clang_isConstQualifiedType(inner) &&
         clang_.clang_getCanonicalType(clang_.clang_getPointeeType(inner))
                 .kind == kCxTypeVoid;
}

// The SDK `BSTR` typedef (`OLECHAR*`, wtypes.h), by name.
bool Generator::BstrType(CXType type) {
  type = Unwrap(type);
  return type.kind == kCxTypeTypedef &&
         Spelling(clang_.clang_getTypeDeclaration(type)) == "BSTR" &&
         clang_.clang_getCanonicalType(type).kind == kCxTypePointer;
}

// `BSTR*` (non-const BSTR): a callee-allocated out-parameter the caller
// frees.
bool Generator::BstrOut(CXType type) {
  type = Unwrap(type);
  if (type.kind == kCxTypeTypedef) {
    const CXType canonical = clang_.clang_getCanonicalType(type);
    if (canonical.kind != kCxTypePointer) {
      return false;
    }
    // `LPBSTR` = `BSTR*`: look through to the declared pointee.
    type = Unwrap(clang_.clang_getTypedefDeclUnderlyingType(
        clang_.clang_getTypeDeclaration(type)));
  }
  if (type.kind != kCxTypePointer) {
    return false;
  }
  const CXType pointee = clang_.clang_getPointeeType(type);
  return !clang_.clang_isConstQualifiedType(pointee) && BstrType(pointee);
}

// H9.3e (D-C354): a pointer-free value type (scalars, enums, structs / arrays
// of them; never a union or anything holding a raw / fn pointer): passing it,
// or a reference to it, needs no caller contract.
bool Generator::PointerFree(CXType type, int depth) {
  const CXType canonical = clang_.clang_getCanonicalType(type);
  if (depth > 32 || AddressLike(type)) {
    return false;
  }
  if (canonical.kind == kCxTypeEnum || Scalar(canonical.kind) ||
      (canonical.kind == kCxTypeWChar &&
       clang_.clang_Type_getSizeOf(canonical) == 2)) {
    return true;
  }
  if (canonical.kind == kCxTypeConstantArray) {
    // The declared element (typedef sugar kept: `D3D12_GPU_VIRTUAL_ADDRESS
    // a[4]`).
    CXType declared = Unwrap(type);
    while (declared.kind == kCxTypeTypedef) {
      declared = Unwrap(clang_.clang_getTypedefDeclUnderlyingType(
          clang_.clang_getTypeDeclaration(declared)));
    }
    return PointerFree(declared.kind == kCxTypeConstantArray
                           ? clang_.clang_getArrayElementType(declared)
                           : clang_.clang_getArrayElementType(canonical),
                       depth + 1);
  }
  if (canonical.kind != kCxTypeRecord) {
    return false;
  }
  const CXCursor definition = clang_.clang_getCursorDefinition(
      clang_.clang_getTypeDeclaration(canonical));
  if (Invalid(definition) || definition.kind != kCxCursorStructDecl) {
    return false;
  }
  struct Walk {
    Generator* self;
    int depth;
    bool ok;
  } walk{this, depth, true};
  clang_.clang_visitChildren(
      definition,
      [](CXCursor child, CXCursor, CXClientData data) {
        auto& w = *static_cast<Walk*>(data);
        // F-029: a C11 anonymous member (`union { .. };`, RF1.e `Outer_N`)
        // has no FieldDecl, so its record is walked here (a union is never
        // pointer-free).
        const bool anonymous =
            (child.kind == kCxCursorStructDecl ||
             child.kind == kCxCursorUnionDecl) &&
            w.self->clang_.clang_Cursor_isAnonymousRecordDecl(child);
        if (child.kind == kCxCursorFieldDecl || anonymous) {
          w.ok = w.ok &&
                 w.self->PointerFree(
                     w.self->clang_.clang_getCursorType(child), w.depth + 1);
        }
        return w.ok ? kCxChildVisitContinue : kCxChildVisitBreak;
      },
      &walk);
  return walk.ok;
}

// `[[status]]` (D-C72): `iface.method` returns its success code. D-C386
// (F-032): an entry on a base interface also covers every derived one, i.e. a
// bound interface whose vtable starts with the base's whole slot list
// (`IDXGISwapChain.Present` -> `IDXGISwapChain3.Present`).
bool Generator::StatusMethod(const std::string& iface, const std::string& method) {
  if (!overlay_) {
    return false;
  }
  if (overlay_->status.contains(iface + "." + method)) {
    return true;
  }
  const auto own = com_vtbls_.find(iface + "Vtbl");
  if (own == com_vtbls_.end()) {
    return false;
  }
  for (const std::string& entry : overlay_->status) {
    const size_t dot = entry.find('.');
    if (dot == std::string::npos || entry.substr(dot + 1) != method) {
      continue;
    }
    const auto base = com_vtbls_.find(entry.substr(0, dot) + "Vtbl");
    if (base == com_vtbls_.end() ||
        base->second.size() > own->second.size()) {
      continue;
    }
    bool prefix = true;
    bool has = false;
    for (size_t i = 0; i < base->second.size() && prefix; ++i) {
      prefix = base->second[i].name == own->second[i].name;
      has = has || base->second[i].name == method;
    }
    if (prefix && has) {
      return true;
    }
  }
  return false;
}

// The bound COM interface a record type is, else empty.
std::string Generator::ComInterfaceName(CXType type) {
  const CXType record = clang_.clang_getCanonicalType(type);
  if (record.kind != kCxTypeRecord) {
    return "";
  }
  const CXCursor definition = clang_.clang_getCursorDefinition(
      clang_.clang_getTypeDeclaration(record));
  const auto it = records_.find(CursorLocation(definition));
  if (it == records_.end() ||
      std::find(com_interfaces_.begin(), com_interfaces_.end(), it->second) ==
          com_interfaces_.end()) {
    return "";
  }
  return it->second;
}

// H9.3e (D-C363): whether the overlay vouches that `iface.method` AddRefs
// every interface argument it keeps (`[[addref]]` per method or `iface.*`). A
// callee may retain a borrowed interface pointer WITHOUT AddRef (d3d12.h
// command lists: debug layer msg 921), and no header shows it, so an
// unvouched interface borrow keeps the wrapper `unsafe fn`.
bool Generator::AddrefVouched(const std::string& iface, const std::string& method) {
  if (!overlay_) {
    return false;
  }
  for (const std::string& key : {Cat(iface, ".", method), Cat(iface, ".*")}) {
    if (overlay_->addref.contains(key)) {
      addref_used_.insert(key);
      return true;
    }
  }
  return false;
}

// `counted`: the method has a count-like integer parameter (count_name,
// D-C359), so a pointer is proved only when overlay `[[single]]` names it
// (`single`).
Generator::ComParam Generator::MapComParam(const ComSlot& slot, int index, CXType arg,
                  std::string& reason, bool counted, bool single) {
  const auto raw = [&]() -> ComParam {
    const auto mapped = MapParam(arg, reason);
    if (!mapped) {
      return {};
    }
    // An array parameter is a pointer (C11 6.7.6.3p7), never a proved value.
    const auto kind = clang_.clang_getCanonicalType(arg).kind;
    const bool array =
        kind == kCxTypeConstantArray || kind == kCxTypeIncompleteArray;
    return {*mapped, !array && PointerFree(arg) ? "#" : ""};
  };
  // Any sized annotation (SAL `_In_reads_(n)`, MIDL
  // `__RPC__in_ecount_full(n)`) = an array: never proved, whatever else the
  // parameter carries (D-C358).
  if (SlotSized(slot, index)) {
    const auto mapped = MapParam(arg, reason);
    return mapped ? ComParam{*mapped, ""} : ComParam{};
  }
  // The declared pointer (typedef sugar kept for the pointee's name: `const
  // GUID*`).
  CXType pointer = Unwrap(arg);
  while (pointer.kind == kCxTypeTypedef) {
    pointer = Unwrap(clang_.clang_getTypedefDeclUnderlyingType(
        clang_.clang_getTypeDeclaration(pointer)));
  }
  if (pointer.kind != kCxTypePointer) {
    return raw();
  }
  const CXType pointee = clang_.clang_getPointeeType(pointer);
  const bool read_only = clang_.clang_isConstQualifiedType(pointee);
  const bool in = SlotSal(slot, index, "_In_");
  const bool in_opt = SlotSal(slot, index, "_In_opt_");
  const bool out =
      SlotSal(slot, index, "_Out_") || SlotSal(slot, index, "_Inout_");
  // D-C362: an aggregation outer is retained without AddRef: never a proved
  // borrow.
  const bool outer = size_t(index) < slot.params.size() &&
                     AggregationOuterName(slot.params[size_t(index)]);
  const std::string iface = ComInterfaceName(pointee);
  if (!iface.empty() && outer) {
    return raw();
  }
  if (!iface.empty() && !read_only && (in || in_opt)) {
    return in ? ComParam{"&" + iface, "com::this_ptr(#)", true}
              : ComParam{"(&" + iface + ")?", "com::opt_this(#)", true};
  }
  if (!PointerFree(pointee) || !(read_only ? in || in_opt : out)) {
    return raw();
  }
  // SAL alone does not give an element count: beside a count-like integer the
  // pointer may be that many elements (d3d12.h `OMSetRenderTargets`), unless
  // the overlay says one.
  if (counted && !single) {
    return raw();
  }
  // A character / 1- or 2-byte integer pointee is a string buffer in every
  // direction
  // (`LPCWSTR`, `LPCSTR` in; `LPWSTR` / `char*` under `_Out_` / `_Inout_` /
  // `__RPC__inout`): the callee reads or writes past one element, so it is
  // never a proved single-element borrow (D-C354, D-C361).
  {
    const CXType element = clang_.clang_getCanonicalType(pointee);
    const long long size = clang_.clang_Type_getSizeOf(element);
    if ((Scalar(element.kind) || element.kind == kCxTypeWChar) && size > 0 &&
        size <= 2 && element.kind != kCxTypeBool) {
      return raw();
    }
  }
  std::string ignored;
  const auto inner = MapType(pointee, Use::kPointee, ignored);
  if (!inner) {
    return raw();
  }
  if (read_only) {
    return in ? ComParam{"&" + *inner, "&raw *#"}
              : ComParam{"(&" + *inner + ")?", "com::opt_ptr(#)"};
  }
  return {"&mut " + *inner, "&raw mut *#"};
}

// One wrapper `pub fn X.Method(self: &X, ..): R` over a vtable slot (D-C71,
// D-C72). H9.3e (D-C352..D-C357): `self` is a sealed struct only a live COM
// object yields, so the wrapper is safe iff every parameter is proved
// (com_param: values, references SAL / MIDL annotate, Bstr, Com results; an
// interface borrow only under `[[addref]]`, D-C363) and the overlay has no
// `[[unsafe]]` entry; else `pub unsafe fn`:
// - HRESULT + trailing `REFIID, void**` -> `<U: com::Interface>` returning
// `com::Com<U>`;
// - HRESULT + trailing `Y**` (Y a COM interface) -> `com::Com<Y>`;
// - HRESULT + overlay `status` -> the success code as `com::HResult`;
// - HRESULT + trailing `BSTR*` (not SAL `_Inout_`) -> the callee-allocated
// `bstr::Bstr`,
//   caller-owned (H9.3);
// - other HRESULT -> `fails com::HResult` without a value;
// - a `BSTR` parameter -> `&bstr::Bstr` (caller-owned borrow, passed with
// `as_raw()`);
// - an aggregate result (member form, or the SDK's explicit `R* (X*, R*
// RetVal)`) -> `R`;
// - anything else -> the slot's own result.
std::optional<std::string> Generator::ComWrapper(const std::string& iface,
                                      const ComSlot& slot,
                                      std::string& reason) {
  const CXType function = slot.function;
  const int count = clang_.clang_getNumArgTypes(function);
  const CXType result = clang_.clang_getResultType(function);
  const CXType canonical_result = clang_.clang_getCanonicalType(result);
  const bool hresult =
      Text(clang_, clang_.clang_getTypeSpelling(result)) == "HRESULT";
  const std::string method = iface + "." + slot.name;
  enum class Shape {
    kPlain,
    kVoid,
    kStatus,
    kRequire,
    kGeneric,
    kTyped,
    kText,
    kMember,
    kRetVal
  } shape;
  // The `Y` of a trailing `Y**` out-parameter (a bound COM interface), else
  // empty.
  const std::string out_iface = hresult && count >= 2
                                    ? ComOutInterface(clang_.clang_getArgType(
                                          function, unsigned(count - 1)))
                                    : std::string();
  std::string record;  // Member / RetVal result type
  int last = count;    // parameters 1..last-1 are the wrapper's own
  if (canonical_result.kind == kCxTypeRecord) {
    shape = Shape::kMember;
    const auto mapped = MapType(result, Use::kPointee, reason);
    if (!mapped) {
      return std::nullopt;
    }
    record = *mapped;
  } else if (count == 2 && slot.params.size() == 2 &&
             slot.params[1] == "RetVal" &&
             canonical_result.kind == kCxTypePointer) {
    shape = Shape::kRetVal;
    const auto mapped =
        MapType(clang_.clang_getPointeeType(result), Use::kPointee, reason);
    if (!mapped) {
      return std::nullopt;
    }
    record = *mapped;
    last = 1;
  } else if (hresult && StatusMethod(iface, slot.name)) {
    shape = Shape::kStatus;
  } else if (hresult && count >= 3 &&
             GuidPointer(
                 clang_.clang_getArgType(function, unsigned(count - 2))) &&
             VoidOut(
                 clang_.clang_getArgType(function, unsigned(count - 1))) &&
             !SlotSized(slot, count - 1)) {
    shape = Shape::kGeneric;
    last = count - 2;
  } else if (hresult && count >= 2 && !SlotSized(slot, count - 1) &&
             !out_iface.empty()) {
    shape = Shape::kTyped;
    last = count - 1;
  } else if (hresult && count >= 2 && !SlotSized(slot, count - 1) &&
             !SlotSal(slot, count - 1, "_Inout_") &&
             !SlotSal(slot, count - 1, "_Inout_opt_") &&
             !SlotSal(slot, count - 1, "deref_inout") &&
             BstrOut(
                 clang_.clang_getArgType(function, unsigned(count - 1)))) {
    // `[in, out] BSTR*` (SAL `_Inout_`) passes a caller string in: never a
    // pure out.
    shape = Shape::kText;
    last = count - 1;
  } else if (hresult) {
    shape = Shape::kRequire;
  } else {
    shape =
        canonical_result.kind == kCxTypeVoid ? Shape::kVoid : Shape::kPlain;
  }
  std::string params = "self: &" + iface;
  std::string args = "com_this";
  std::set<std::string> taken{"self"};
  bool uses_bstr = false;  // set com_bstr_ only once the wrapper is emitted
  // H9.3e (D-C354): safe when every parameter is proved; the overlay may veto
  // (D-C355).
  bool proved = !(overlay_ && overlay_->unsafe_methods.contains(method));
  // D-C358: a trailing result form (`Com<U>`, `Com<Y>`, `Bstr`) hands the
  // callee one out slot; only an explicit single-element out annotation
  // proves that is all it writes.
  if (shape == Shape::kGeneric || shape == Shape::kTyped ||
      shape == Shape::kText) {
    proved = proved && SlotSingleOut(slot, count - 1);
  }
  // D-C359: a count-like integer anywhere in the slot (the trailing out slot
  // included).
  bool counted = false;
  for (int i = 1; i < count; ++i) {
    const std::string name =
        size_t(i) < slot.params.size() ? slot.params[size_t(i)] : "";
    counted = counted ||
              (IntegerType(clang_.clang_getArgType(function, unsigned(i))) &&
               CountName(name));
  }
  for (int i = 1; i < last; ++i) {
    const CXType arg = clang_.clang_getArgType(function, unsigned(i));
    const bool text_in = BstrType(arg);
    std::string key = method;
    key += '.';
    key += size_t(i) < slot.params.size() ? slot.params[size_t(i)]
                                          : std::string();
    const bool single = overlay_ && overlay_->single_params.contains(key);
    const ComParam form =
        text_in ? ComParam{"&bstr::Bstr", "#.as_raw()"}
                : MapComParam(slot, i, arg, reason, counted, single);
    if (form.type.empty()) {
      return std::nullopt;
    }
    const std::optional<std::string> mapped = form.type;
    // Asked even when already unproved: the entry is then used, not reported
    // stale.
    const bool vouched = !form.borrow || AddrefVouched(iface, slot.name);
    proved = proved && (text_in || !form.pass.empty()) && vouched;
    uses_bstr = uses_bstr || text_in;
    std::string name =
        size_t(i) < slot.params.size() ? slot.params[size_t(i)] : "";
    name = AsciiCIdentifier(name) && !name.starts_with("com_")
               ? AgniName(name)
               : "";
    if (name.empty() || !taken.insert(name).second) {
      name = "a" + std::to_string(i);
      if (!taken.insert(name).second) {
        reason = "parameter names collide";
        return std::nullopt;
      }
    }
    params += ", " + name + ": " + *mapped;
    std::string pass = form.pass.empty() ? "#" : form.pass;
    if (pass == "#" && MoveComValue(arg)) {
      pass = "move #";
    }
    pass.replace(pass.find('#'), 1, name);
    args += ", " + pass;
  }
  const std::string call = "((*self.lpVtbl)." + AgniName(slot.name) + ")(";
  const std::string hr_cast =
      FixedHresult("HRESULT", result) ? "" : " as i32";
  std::string signature = (proved ? "pub fn " : "pub unsafe fn ") + iface +
                          "." + AgniName(slot.name);
  std::string body = "        let com_this = com::this_ptr(self);\n";
  std::string after;
  switch (shape) {
    case Shape::kPlain: {
      const auto mapped = MapType(result, Use::kValue, reason);
      if (!mapped) {
        return std::nullopt;
      }
      signature += "(" + params + "): " + *mapped;
      body += "        return " + call + args + ");\n";
      break;
    }
    case Shape::kVoid:
      signature += "(" + params + ")";
      body += "        " + call + args + ");\n";
      break;
    case Shape::kStatus:
      signature += "(" + params + "): com::HResult fails com::HResult";
      body += "        return com::status(" + call + args + ")" + hr_cast +
              ");\n";
      break;
    case Shape::kRequire:
      signature += "(" + params + ") fails com::HResult";
      body +=
          "        try com::require(" + call + args + ")" + hr_cast + ");\n";
      after = "    return ok();\n";
      break;
    case Shape::kGeneric:
      signature += "<U: com::Interface>(" + params +
                   "): com::Com<U> fails com::HResult";
      body +=
          "        let com_iid = U.iid();\n        var com_out: void*? = "
          "null;\n"
          "        let com_hr = " +
          call + args + ", &raw com_iid, com::void_slot(&mut com_out));\n" +
          "        return com::Com<U>.adopt_out(com_hr" + hr_cast +
          ", com_out);\n";
      break;
    case Shape::kTyped:
      signature +=
          "(" + params + "): com::Com<" + out_iface + "> fails com::HResult";
      body += "        var com_out: " + out_iface +
              "*? = null;\n        let com_hr = " + call + args +
              ", com::out_slot(&mut com_out));\n        return com::Com<" +
              out_iface + ">.adopt_ptr(com_hr" + hr_cast + ", com_out);\n";
      break;
    case Shape::kText:
      // Adopted before the HRESULT check: a failing callee should leave null,
      // and if it does not, the string is still freed.
      uses_bstr = true;
      signature += "(" + params + "): bstr::Bstr fails com::HResult";
      body +=
          "        var com_out: u16*? = null;\n        let com_hr = " + call +
          args +
          ", bstr::out_slot(&mut com_out));\n"
          "        let com_text = bstr::Bstr.from_raw(com_out);\n"
          "        try com::require(com_hr" +
          hr_cast +
          ");\n"
          "        return ok(com_text);\n";
      break;
    case Shape::kMember:
    case Shape::kRetVal:
      com_memory_ = true;
      signature += "(" + params + "): " + record;
      body =
          "        let com_this = com::this_ptr(self);\n"
          "        var com_ret = memory::Uninit<" +
          record + ">.new();\n" + "        " + call +
          "com_this, com_ret.as_mut_ptr()" +
          args.substr(std::string("com_this").size()) + ");\n" +
          "        return com_ret.assume_init();\n";
      break;
  }
  com_bstr_ = com_bstr_ || uses_bstr;
  const char* safety = proved ? " {\n    /// SAFETY(ffi): The sealed "
                                "receiver is live. Each argument is a "
                                "value or a\n"
                                "    /// reference the selected vtable slot "
                                "may access for this call.\n"
                              : " {\n    /// SAFETY(ffi): The sealed "
                                "receiver is live. The caller must keep "
                                "each\n"
                                "    /// pointer valid for the selected "
                                "vtable slot's full contract.\n";
  return signature + safety + "    unsafe {\n" + body + "    }\n" + after +
         "}\n";
}

}  // namespace crux::bind_c
