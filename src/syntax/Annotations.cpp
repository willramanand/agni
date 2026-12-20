#include "syntax/Annotations.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <span>
#include <string>
#include <string_view>
#include <utility>

#include "language/LangItems.hpp"

namespace Agni::annotations {
namespace {

constexpr std::array<std::string_view, 8> kNamespaces = {
    "target", "build", "link", "codegen", "layout", "runtime", "meta", "test"};
constexpr std::array<std::string_view, 5> kAnnotationTargets = {
    "struct", "enum", "field", "variant", "fn"};
constexpr std::array<std::string_view, 1> kMetaFieldsChoices = {"all"};
constexpr std::array<std::string_view, 4> kGpuRules = {
    "std140", "std430", "scalar", "hlsl_cbuffer"};
// Sealed standard library declarations, in registry order.
constexpr auto kLangItems = [] {
  std::array<std::string_view, k_LangItemSpecs.size() + k_ReflectItems.size() +
                                   k_ContractItems.size()>
      names{};
  for (size_t i = 0; i < k_LangItemSpecs.size(); ++i) {
    names[i] = k_LangItemSpecs[i].Name();
  }
  for (size_t i = 0; i < k_ReflectItems.size(); ++i) {
    names[k_LangItemSpecs.size() + i] = k_ReflectItems[i].m_Marker;
  }
  for (size_t i = 0; i < k_ContractItems.size(); ++i) {
    names[k_LangItemSpecs.size() + k_ReflectItems.size() + i] =
        k_ContractItems[i].m_Marker;
  }
  return names;
}();
// SA.6 slice 2 (D-C295): `@runtime::print` stream kinds; the index is the
// `Handler.to` argument.
constexpr std::array<std::string_view, 4> kPrintStreams = {
    "stdout", "stdout_line", "stderr", "stderr_line"};
// LC7 / L10.10: `@runtime::hook` executable startup hook kinds.
constexpr std::array<std::string_view, 5> kHookKinds = {
    "args", "ignore_sigpipe", "main_thread", "executable", "async_main"};
// L5.7 / LC5: `@runtime::scope` marks scoped-spawn entry points (`entry`) and
// spawn methods
// (`spawn`) checked under S1-S2 borrow scoping outside `shipped_std`.
constexpr std::array<std::string_view, 2> kScopeRoles = {"entry", "spawn"};
constexpr unsigned kRecord = kStruct | kCStruct | kCUnion;
constexpr unsigned kDeprecatedTargets =
    kFunction | kCFunction | kStruct | kCStruct | kCUnion | kDistinct | kEnum |
    kVariant | kInterface | kTypeAlias | kConstant | kStatic | kField |
    kGpuField | kCField;
// Attachment table (history.md#layout-control, D-C52 [L]).
// Layout rows not effective yet (D695) on a target are refused (E0901): align
// is effective on struct since H3.1b, field + c struct since H3.1b2 (c union
// H3.1b3, static H4.3, D696), packed on struct since H3.2a, c struct since
// H3.2b, bits on c struct fields since H3.3a (native + packed H3.3b, checker),
// gpu (std140 / std430 / scalar) + vec H3.4a, hlsl_cbuffer + cb_element H3.4b.
constexpr auto kTable = std::to_array<Entry>({
    {"task",
     "local",
     kFunction,
     Argument::kNone,
     {},
     "async fn declarations",
     kFunction},
    {"task",
     "no_share",
     kFunction,
     Argument::kNone,
     {},
     "async fn declarations",
     kFunction},
    {"task",
     "not_across_await",
     kStruct | kEnum,
     Argument::kNone,
     {},
     "struct and enum declarations",
     kStruct | kEnum},
    {"task",
     "fixed",
     kStruct | kEnum,
     Argument::kNone,
     {},
     "struct and enum declarations",
     kStruct | kEnum},
    {"target",
     "os",
     kDeclaration,
     Argument::kTargetValue,
     {},
     "imports and declarations",
     kDeclaration},
    {"target",
     "arch",
     kDeclaration,
     Argument::kTargetValue,
     {},
     "imports and declarations",
     kDeclaration},
    {"target",
     "family",
     kDeclaration,
     Argument::kTargetValue,
     {},
     "imports and declarations",
     kDeclaration},
    {"layout",
     "align",
     kRecord | kField | kStatic,
     Argument::kPowerOfTwo,
     {},
     "struct, c struct, c union, their fields, static",
     kStruct | kCStruct | kCUnion | kField | kStatic},
    {"layout",
     "packed",
     kStruct | kCStruct,
     Argument::kOptionalPowerOfTwo,
     {},
     "struct, c struct",
     kStruct | kCStruct},
    {"layout",
     "bits",
     kField,
     Argument::kBitWidth,
     {},
     "fields of struct, c struct",
     kField},
    // H3.4a: std140 / std430 / scalar check (layout::GpuCheck); `hlsl_cbuffer`
    // lands in H3.4b (Parser::AttachBuiltins refuses it, E0901).
    {"layout", "gpu", kCStruct, Argument::kChoice, kGpuRules, "c struct",
     kCStruct},
    {"layout",
     "vec",
     kGpuField,
     Argument::kNone,
     {},
     "fields of a @layout::gpu c struct",
     kGpuField},
    // R6a.7 slice 4 (D-C241): an `extern C let / var` defined in a DLL; Windows
    // reads it through the import table (`__imp_name`), other targets ignore
    // it.
    {"link",
     "dllimport",
     kStatic,
     Argument::kNone,
     {},
     "extern C let / var",
     kStatic},
    // R6a.8 (spec 15, D-C242): the C symbol of an `extern` / `export C fn` or
    // an `extern C let / var` when it differs from the Agni name; an ASCII C
    // identifier. H9.2b (D-C69): on a `c struct` field, the symbol
    // `Library.load_table` resolves for it.
    {"link",
     "name",
     kCFunction | kStatic | kCField,
     Argument::kSymbol,
     {},
     "extern / export C fn, extern C let / var, c struct fields",
     kCFunction | kStatic | kCField},
    // L5.1b: native library(-ies) needed at link time when a reached `extern C
    // fn` or `extern C let / var` is linked (vendored archive name or OS import
    // library name).
    {"link",
     "library",
     kCFunction | kStatic,
     Argument::kFeatureList,
     {},
     "extern C fn, extern C let / var",
     kCFunction | kStatic},
    // LC7: marks declared `@link::library(...)` on this extern as vendored C
    // archive(s) so missing vendor `DEPS` errors (E9002) instead of falling
    // back to OS `-l` system links.
    {"link",
     "vendor",
     kCFunction | kStatic,
     Argument::kNone,
     {},
     "extern C fn, extern C let / var",
     kCFunction | kStatic},
    // L4: compile-time file / directory embed (history.md#core-ergonomics
    // section 4); expression position only.
    {"build",
     "embed",
     kExpression,
     Argument::kEmbedPath,
     {},
     "expressions",
     kExpression},
    {"build",
     "embed_text",
     kExpression,
     Argument::kEmbedPath,
     {},
     "expressions",
     kExpression},
    {"build",
     "embed_dir",
     kExpression,
     Argument::kEmbedPath,
     {},
     "expressions",
     kExpression},
    {"runtime", "lang_item",
     kStruct | kCStruct | kEnum | kInterface | kFunction, Argument::kChoice,
     kLangItems,
     "struct, c struct, enum, interface and fn declarations in shipped std",
     kStruct | kCStruct | kEnum | kInterface | kFunction},
    // SA.6 slice 3 (D-C296): a bodiless shipped-std `fn` whose semantics the
    // compiler provides
    // (`std::memory` intrinsics); the checker binds calls by this marker, not
    // by a name list.
    {"runtime",
     "builtin",
     kFunction,
     Argument::kNone,
     {},
     "fn declarations in shipped std",
     kFunction},
    // SA.6 slice 2 (D-C295): a shipped-std print fn; a statement call
    // `f($"..")` formats into the callee module's `fmt::Handler` type made by
    // `Handler.to(k)`, k = the choice's index.
    {"runtime", "print", kFunction, Argument::kChoice, kPrintStreams,
     "fn declarations in shipped std", kFunction},
    {"runtime", "hook", kFunction, Argument::kChoice, kHookKinds,
     "fn declarations in shipped std", kFunction},
    {"runtime", "scope", kFunction, Argument::kChoice, kScopeRoles,
     "fn declarations", kFunction},
    // H7.4 (spec 15 SIMD rule 7, D-H7.8): a fn compiled with these LLVM
    // per-arch features (names checked against the target's feature table,
    // E0802); calls outside a context that enables them need `unsafe` (E0851).
    {"codegen",
     "target_feature",
     kFunction,
     Argument::kFeatureList,
     {},
     "fn declarations",
     kFunction},
    {"codegen",
     "inline",
     kFunction,
     Argument::kNone,
     {},
     "fn declarations",
     kFunction},
    {"codegen",
     "noinline",
     kFunction,
     Argument::kNone,
     {},
     "fn declarations",
     kFunction},
    // RO.5 (history.md#vortex-mid-gaps): hosted process-wide panic hook in
    // executable builds.
    {"runtime",
     "panic",
     kFunction,
     Argument::kNone,
     {},
     "free function",
     kFunction},
    // UA.1 (history.md#user-annotations, D-GX.79): marks a struct as a user
    // annotation type.
    {"meta", "annotation", kStruct, Argument::kTargetList, kAnnotationTargets,
     "struct declarations", kStruct},
    // UA.6 (spec 13, D-GX.85): opts a struct into exposing non-pub fields to
    // external `meta::fields<T>()`.
    {"meta", "fields", kStruct | kCStruct, Argument::kChoice,
     kMetaFieldsChoices, "struct and c struct declarations",
     kStruct | kCStruct},
    // Test filtering and concurrency metadata on `test "..."` declarations.
    {"test", "tag", kTest, Argument::kTagList, {}, "test declarations", kTest},
    {"test", "serial", kTest, Argument::kNone, {}, "test declarations", kTest},
    {"lint",
     "deprecated",
     kDeprecatedTargets,
     Argument::kDeprecated,
     {},
     "fn, method, struct, enum, variant, interface, type alias, const, static, "
     "and field "
     "declarations",
     kDeprecatedTargets},
});

std::string_view ArgumentName(Argument argument) {
  switch (argument) {
    case Argument::kNone:
      return "none";
    case Argument::kTargetValue:
      return "target_string";
    case Argument::kPowerOfTwo:
      return "const_power_of_two";
    case Argument::kOptionalPowerOfTwo:
      return "optional_const_power_of_two";
    case Argument::kBitWidth:
      return "const_bit_width";
    case Argument::kChoice:
      return "string_choice";
    case Argument::kEmbedPath:
      return "embed_path";
    case Argument::kSymbol:
      return "symbol_text";
    case Argument::kFeatureList:
      return "feature_texts";
    case Argument::kTargetList:
      return "target_list";
    case Argument::kTagList:
      return "tag_texts";
    case Argument::kDeprecated:
      return "deprecated";
  }
  return "none";
}

}  // namespace

bool ReservedNamespace(std::string_view space) {
  for (const auto name : kNamespaces) {
    if (name == space) {
      return true;
    }
  }
  return false;
}

const Entry* Find(std::string_view space, std::string_view name) {
  for (const auto& entry : kTable) {
    if (entry.space == space && entry.name == name) {
      return &entry;
    }
  }
  return nullptr;
}

std::span<const Entry> Entries() { return kTable; }

std::string CapabilitiesJson() {
  // Names, argument kinds and choices are fixed identifiers: no JSON escaping
  // needed.
  std::string out = "[";
  for (const auto& entry : kTable) {
    if (out.size() > 1) {
      out += ',';
    }
    out += "{\"name\":\"";
    out += entry.space;
    out += "::";
    out += entry.name;
    out += "\",\"argument\":\"";
    out += ArgumentName(entry.argument);
    out += "\",\"attaches\":\"";
    out += entry.attaches;
    out += "\",\"effective\":";
    out += entry.effective != 0 ? "true" : "false";
    if (!entry.choices.empty()) {
      out += ",\"choices\":[";
      for (size_t i = 0; i < entry.choices.size(); ++i) {
        out += i == 0 ? "\"" : ",\"";
        out += entry.choices[i];
        out += '"';
      }
      out += ']';
    }
    out += '}';
  }
  out += ']';
  return out;
}

std::string FormatDeprecationMessage(std::string_view item_name,
                                     const DeprecationInfo& info) {
  std::string msg = "'";
  msg += item_name;
  msg += "' is deprecated";
  if (!info.since.empty()) {
    msg += " (since ";
    msg += info.since;
    msg += ')';
  }
  if (!info.note.empty()) {
    msg += ": ";
    msg += info.note;
  }
  return msg;
}

namespace {

bool IsIdentStart(char c) {
  const auto u = static_cast<unsigned char>(c);
  return (u >= 'a' && u <= 'z') || (u >= 'A' && u <= 'Z') || u == '_';
}

bool IsIdentChar(char c) {
  const auto u = static_cast<unsigned char>(c);
  return IsIdentStart(c) || (u >= '0' && u <= '9');
}

void SkipWsComments(std::string_view text, size_t& pos, size_t end) {
  while (pos < end) {
    const char c = text[pos];
    if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
      ++pos;
      continue;
    }
    if (c == '/' && pos + 1 < end && text[pos + 1] == '/') {
      pos += 2;
      while (pos < end && text[pos] != '\n') {
        ++pos;
      }
      continue;
    }
    if (c == '/' && pos + 1 < end && text[pos + 1] == '*') {
      pos += 2;
      while (pos + 1 < end && !(text[pos] == '*' && text[pos + 1] == '/')) {
        ++pos;
      }
      pos = (pos + 1 < end) ? pos + 2 : end;
      continue;
    }
    break;
  }
}

bool ParseStringLit(std::string_view text, size_t& pos, size_t end,
                    std::string& out) {
  if (pos >= end || text[pos] != '"') {
    return false;
  }
  ++pos;
  out.clear();
  while (pos < end) {
    const char c = text[pos++];
    if (c == '"') {
      return true;
    }
    if (c == '\\' && pos < end) {
      const char esc = text[pos++];
      switch (esc) {
        case 'n':
          out.push_back('\n');
          break;
        case 'r':
          out.push_back('\r');
          break;
        case 't':
          out.push_back('\t');
          break;
        case '0':
          out.push_back('\0');
          break;
        case '\\':
          out.push_back('\\');
          break;
        case '"':
          out.push_back('"');
          break;
        default:
          out.push_back(esc);
          break;
      }
      continue;
    }
    out.push_back(c);
  }
  return false;
}

void SkipBalanced(std::string_view text, size_t& pos, size_t end, char open_ch,
                  char close_ch) {
  if (pos >= end || text[pos] != open_ch) {
    return;
  }
  int depth = 0;
  while (pos < end) {
    const char c = text[pos];
    if (c == '"') {
      std::string dummy;
      (void)ParseStringLit(text, pos, end, dummy);
      continue;
    }
    if (c == '/' && pos + 1 < end &&
        (text[pos + 1] == '/' || text[pos + 1] == '*')) {
      SkipWsComments(text, pos, end);
      continue;
    }
    if (c == open_ch) {
      ++depth;
    } else if (c == close_ch) {
      --depth;
      ++pos;
      if (depth <= 0) {
        return;
      }
      continue;
    }
    ++pos;
  }
}

}  // namespace

bool ParseLeadingDeprecation(std::string_view source_text, size_t start,
                             size_t end, DeprecationInfo& out) {
  end = std::min(end, source_text.size());
  if (start >= end) {
    return false;
  }
  size_t pos = start;
  while (true) {
    SkipWsComments(source_text, pos, end);
    if (pos >= end || source_text[pos] != '@') {
      return false;
    }
    ++pos;
    SkipWsComments(source_text, pos, end);
    if (pos >= end || !IsIdentStart(source_text[pos])) {
      return false;
    }
    const size_t first_start = pos;
    while (pos < end && IsIdentChar(source_text[pos])) {
      ++pos;
    }
    const std::string_view first =
        source_text.substr(first_start, pos - first_start);
    SkipWsComments(source_text, pos, end);

    bool is_dep = false;
    if (pos + 1 < end && source_text[pos] == ':' &&
        source_text[pos + 1] == ':') {
      pos += 2;
      SkipWsComments(source_text, pos, end);
      const size_t second_start = pos;
      while (pos < end && IsIdentChar(source_text[pos])) {
        ++pos;
      }
      const std::string_view second =
          source_text.substr(second_start, pos - second_start);
      SkipWsComments(source_text, pos, end);
      const bool more_colons = pos + 1 < end && source_text[pos] == ':' &&
                               source_text[pos + 1] == ':';
      is_dep = !more_colons && first == "lint" && second == "deprecated";
      while (pos + 1 < end && source_text[pos] == ':' &&
             source_text[pos + 1] == ':') {
        pos += 2;
        SkipWsComments(source_text, pos, end);
        while (pos < end && IsIdentChar(source_text[pos])) {
          ++pos;
        }
        SkipWsComments(source_text, pos, end);
      }
    } else {
      is_dep = (first == "deprecated");
    }

    if (!is_dep) {
      if (pos < end && source_text[pos] == '(') {
        SkipBalanced(source_text, pos, end, '(', ')');
        SkipWsComments(source_text, pos, end);
      }
      if (pos < end && source_text[pos] == '{') {
        SkipBalanced(source_text, pos, end, '{', '}');
      }
      continue;
    }

    out = {};
    if (pos < end && source_text[pos] == '(') {
      ++pos;
      SkipWsComments(source_text, pos, end);
      if (pos < end && source_text[pos] == '"') {
        (void)ParseStringLit(source_text, pos, end, out.note);
      } else {
        while (pos < end && source_text[pos] != ')') {
          if (!IsIdentStart(source_text[pos])) {
            break;
          }
          const size_t kstart = pos;
          while (pos < end && IsIdentChar(source_text[pos])) {
            ++pos;
          }
          const std::string_view key = source_text.substr(kstart, pos - kstart);
          SkipWsComments(source_text, pos, end);
          if (pos >= end || source_text[pos] != '=') {
            break;
          }
          ++pos;
          SkipWsComments(source_text, pos, end);
          std::string val;
          if (!ParseStringLit(source_text, pos, end, val)) {
            break;
          }
          if (key == "since") {
            out.since = std::move(val);
          } else if (key == "note") {
            out.note = std::move(val);
          }
          SkipWsComments(source_text, pos, end);
          if (pos < end && source_text[pos] == ',') {
            ++pos;
            SkipWsComments(source_text, pos, end);
          } else {
            break;
          }
        }
      }
    }
    return true;
  }
}

}  // namespace Agni::annotations
