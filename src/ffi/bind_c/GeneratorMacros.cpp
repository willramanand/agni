#include "ffi/bind_c/Generator.hpp"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "ffi/bind_c/ClangFallback.hpp"

namespace Agni::bind_c {

std::string EvaluatedLiteral(const LibClang& clang, CXEvalResult result) {
  std::string literal;
  if (!result) {
    return literal;
  }
  const int kind = clang.clang_EvalResult_getKind(result);
  if (kind == kCxEvalInt) {
    literal =
        clang.clang_EvalResult_isUnsignedInt(result)
            ? std::to_string(clang.clang_EvalResult_getAsUnsigned(result))
            : std::to_string(clang.clang_EvalResult_getAsLongLong(result));
  } else if (kind == kCxEvalFloat) {
    const double value = clang.clang_EvalResult_getAsDouble(result);
    if (std::isfinite(value)) {
      literal = FloatLiteral(value);
    }
  }
  clang.clang_EvalResult_dispose(result);
  return literal;
}

// Pass 1: object-like macros (evaluated later through clang) and the
// expansion sites of VK_DEFINE_NON_DISPATCHABLE_HANDLE (their typedefs bind
// as `distinct`).
void Generator::Preprocessor(CXCursor cursor) {
  if (cursor.kind == kCxCursorMacroExpansion) {
    const std::string name = Spelling(cursor);
    if (com_ && SingleOutName(name) && InBoundFile(cursor)) {
      // Recorded beside (not instead of) the SAL / MIDL tables below: `_Out_`
      // is both.
      const Location where = CursorLocation(cursor);
      out_slot_[where.file].insert(where.offset);
    }
    if (name == "VK_DEFINE_NON_DISPATCHABLE_HANDLE") {
      handle_sites_.insert(CursorLocation(cursor));
    } else if (com_ && name == "DEFINE_GUID" && InBoundFile(cursor)) {
      DefineGuid(MacroArgs(cursor, 12));
    } else if (SalKind(name) && InBoundFile(cursor)) {
      const Location where = CursorLocation(cursor);
      sal_[where.file][where.offset] = {name, MacroArgs(cursor)};
    } else if (com_ && RpcSal(name) && InBoundFile(cursor)) {
      const Location where = CursorLocation(cursor);
      rpc_sal_[where.file][where.offset] = RpcSal(name);
    } else if (SalSizedName(name) && InBoundFile(cursor)) {
      const Location where = CursorLocation(cursor);
      sal_sized_[where.file].insert(where.offset);
    }
    return;
  }
  if (cursor.kind != kCxCursorMacroDefinition ||
      clang_.clang_Cursor_isMacroBuiltin(cursor) || !InBoundFile(cursor)) {
    return;
  }
  const std::string name = Spelling(cursor);
  if (clang_.clang_Cursor_isMacroFunctionLike(cursor)) {
    Skip("macro", name, "function-like macros are not bound");
    return;
  }
  if (!AsciiCIdentifier(name)) {
    Skip("macro", name, "name is not an ASCII C identifier");
    return;
  }
  // An empty body (include guard, feature flag) is not a constant: ignored,
  // not listed.
  CXToken* tokens = nullptr;
  unsigned count = 0;
  clang_.clang_tokenize(unit_, clang_.clang_getCursorExtent(cursor), &tokens,
                        &count);
  if (count > 1) {
    std::string joined;
    for (unsigned ti = 1; ti < count; ++ti) {
      const std::string piece =
          Text(clang_, clang_.clang_getTokenSpelling(unit_, tokens[ti]));
      if (!joined.empty()) {
        joined.push_back(' ');
      }
      joined += piece;
    }
    std::string_view body_view = fallback_detail::TrimView(joined);
    // Strip matching outer parens once if macro defines `("1.3.1")`.
    if (body_view.size() >= 2 && body_view.front() == '(' &&
        body_view.back() == ')') {
      body_view = fallback_detail::TrimView(
          body_view.substr(1, body_view.size() - 2));
    }
    if (auto decoded =
            fallback_detail::DecodeCStringTokenSequence(body_view)) {
      string_macro_values_.try_emplace(name, std::move(*decoded));
    }
  }
  clang_.clang_disposeTokens(unit_, tokens, count);
  if (count > 1 && seen_macros_.insert(name).second) {
    macros_.push_back(name);
  }
}

// H9.3a SAL table (docs/manual/25-native-interop.md#binding-overlays):
// annotation -> contract kind;
// `_Ret_maybenull_` is the one result annotation. Others are not read (never
// guessed).
const char* Generator::SalKind(std::string_view name) {
  static const std::map<std::string_view, const char*> kTable = {
      {"_In_", "nonnull"},
      {"_Out_", "nonnull"},
      {"_Inout_", "nonnull"},
      {"_In_opt_", "optional"},
      {"_Out_opt_", "optional"},
      {"_Inout_opt_", "optional"},
      {"_In_reads_", "reads"},
      {"_In_reads_bytes_", "reads_bytes"},
      {"_Out_writes_", "writes"},
      {"_Out_writes_bytes_", "writes_bytes"},
      {"_Out_writes_to_", "writes"},
      {"_COM_Outptr_", "com_outptr"},
      {"_COM_Outptr_opt_", "com_outptr_opt"},
      {"_Outptr_opt_result_maybenull_", "com_outptr_opt"},
      {"_Ret_maybenull_", "nullable"},
  };
  const auto found = kTable.find(name);
  return found == kTable.end() ? nullptr : found->second;
}

// H9.3e (D-C357): the MIDL spellings of the unsized SAL annotations
// (rpcsal.h; wincodec.h, objidlbase.h slots use them) -> the SAL name they
// mean. Read only to prove a COM wrapper parameter (slot_sal), plus the
// `deref_inout` marker (never a proof); sized forms
// (`__RPC__in_ecount_full(n)`) are not listed, so such a parameter stays raw.
const char* Generator::RpcSal(std::string_view name) {
  static const std::map<std::string_view, const char*> kTable = {
      {"__RPC__in", "_In_"},
      {"__RPC__in_opt", "_In_opt_"},
      {"__RPC__out", "_Out_"},
      {"__RPC__inout", "_Inout_"},
      {"__RPC__inout_opt", "_Inout_opt_"},
      // `[in, out] T*` on a `T**` / `BSTR*` slot: a caller string goes in.
      // Its own name, not
      // `_Inout_`, so it keeps the Text guard and never proves a parameter.
      {"__RPC__deref_inout", "deref_inout"},
      {"__RPC__deref_inout_opt", "deref_inout"},
      {"__RPC__deref_inout_string", "deref_inout"},
      {"__RPC__deref_inout_opt_string", "deref_inout"},
  };
  const auto found = kTable.find(name);
  return found == kTable.end() ? nullptr : found->second;
}

// A sized buffer annotation the contract table does not read
// (`_Inout_updates_(n)`,
// `_Outptr_result_buffer_(n)`, `_Out_writes_opt_(n)`, ..): it only tells a
// slot's pointer parameter is an array, never a single `Com<Y>` out slot
// (slot_sized), so it carries no contract. H9.3e (D-C358): also the MIDL
// sized forms (`__RPC__in_ecount_full(n)`,
// `__RPC__out_bcount_part(n, m)`, `[size_is]` / `[length_is]` slots) and the
// SAL 1 ones
// (`__in_ecount(n)`, `_Out_cap_(n)`), so no COM wrapper proves a sized
// parameter.
bool Generator::SalSizedName(std::string_view name) {
  const auto has = [&](std::string_view part) {
    return name.find(part) != name.npos;
  };
  if ((name.starts_with("_In_") || name.starts_with("_Out_") ||
       name.starts_with("_Inout_") || name.starts_with("_Outptr_")) &&
      (has("reads_") || has("writes_") || has("updates_") ||
       has("result_buffer") || has("result_bytebuffer") || has("cap_") ||
       has("count_"))) {
    return true;
  }
  return name.starts_with("__") &&
         (has("ecount") || has("bcount") || has("_cap") || has("size_is") ||
          has("length_is"));
}

// H9.3e (D-C358): an explicit single-element out-slot annotation on a
// trailing `Y**` / `void**` / `BSTR*` (exact names; sized forms are
// sal_sized_name). Without one the trailing result forms (`Com<Y>`, `Com<U>`,
// `Bstr`) keep the wrapper `unsafe`.
bool Generator::SingleOutName(std::string_view name) {
  static const std::set<std::string_view> kNames = {
      "_Out_",
      "_Out_opt_",
      "_Outptr_",
      "_Outptr_opt_",
      "_Outptr_result_maybenull_",
      "_Outptr_opt_result_maybenull_",
      "_Outptr_result_nullonfailure_",
      "_Outptr_opt_result_nullonfailure_",
      "_COM_Outptr_",
      "_COM_Outptr_opt_",
      "_COM_Outptr_result_maybenull_",
      "_COM_Outptr_opt_result_maybenull_",
      "_Deref_out_",
      "_Deref_out_opt_",
      "__RPC__deref_out",
      "__RPC__deref_out_opt",
  };
  return kNames.contains(name);
}

// The top-level comma-separated arguments of a function-like macro use, each
// as its tokens' spellings joined without spaces (`_In_reads_(a->n)` ->
// {"a->n"}); at most `most` (one more collected so a caller sees "too many").
std::vector<std::string> Generator::MacroArgs(CXCursor cursor, size_t most) const {
  CXToken* tokens = nullptr;
  unsigned count = 0;
  clang_.clang_tokenize(unit_, clang_.clang_getCursorExtent(cursor), &tokens,
                        &count);
  std::vector<std::string> args;
  int depth = 0;
  for (unsigned i = 1; i < count && args.size() <= most; ++i) {
    const std::string token =
        Text(clang_, clang_.clang_getTokenSpelling(unit_, tokens[i]));
    if (token == "(" && depth++ == 0) {
      args.emplace_back();
      continue;
    }
    if (token == ")" && --depth == 0) {
      break;
    }
    if (token == "," && depth == 1) {
      args.emplace_back();
      continue;
    }
    if (depth > 0 && !args.empty() && args.back().size() < 256) {
      args.back() += token;
    }
  }
  clang_.clang_disposeTokens(unit_, tokens, count);
  return args;
}

// File offset of a source location (0 when it has no file).
unsigned Generator::OffsetOf(CXSourceLocation where) const {
  CXFile file = nullptr;
  unsigned line = 0, column = 0, offset = 0;
  clang_.clang_getFileLocation(where, &file, &line, &column, &offset);
  return offset;
}

// A SAL length argument: a sibling parameter, a member path `p->n` from one,
// or a decimal constant; anything else is not resolved (N27: contract
// `unknown`, never guessed).
bool Generator::SalLength(const std::string& arg,
                      const std::set<std::string>& params) {
  if (!arg.empty() && std::all_of(arg.begin(), arg.end(), [](char c) {
        return c >= '0' && c <= '9';
      })) {
    return arg.size() <= 19;
  }
  const std::string head = arg.substr(0, arg.find("->"));
  if (!params.contains(head)) {
    return false;
  }
  size_t start = head.size();
  while (start < arg.size()) {
    const size_t next = arg.find("->", start + 2);
    if (!AsciiCIdentifier(arg.substr(start + 2, next - start - 2))) {
      return false;
    }
    start = next == std::string::npos ? arg.size() : next;
  }
  return true;
}

// The source contract of one SAL site; `unknown` (with `why`) for an
// unresolved length.
Contract Generator::SalContract(const SalSite& site, const std::set<std::string>& params,
                     std::string& why) const {
  Contract contract{SalKind(site.name), ""};
  if (contract.kind.starts_with("reads") ||
      contract.kind.starts_with("writes")) {
    if (site.args.empty() || !SalLength(site.args[0], params)) {
      why = site.name + "(" + (site.args.empty() ? "" : site.args[0]) +
            "): length names no parameter or constant";
      return {"unknown", ""};
    }
    contract.len = site.args[0];
  }
  return contract;
}

// Merges a source (SAL) and an overlay contract: equal or one-sided -> that
// one; an `unknown` side yields to the other; otherwise E0803 (source vs
// binding configuration).
std::optional<Contract> Generator::MergeContract(const std::string& where,
                                      const std::optional<Contract>& source,
                                      const std::optional<Contract>& stated) {
  if (!source || (stated && source->kind == "unknown")) {
    return stated;
  }
  if (!stated || stated->kind == "unknown" || *stated == *source) {
    return source;
  }
  conflicts_.push_back("error E0803: source vs binding configuration: " +
                       where + ": the header says " + source->kind +
                       (source->len.empty() ? "" : "(" + source->len + ")") +
                       ", the overlay says " + stated->kind +
                       (stated->len.empty() ? "" : "(" + stated->len + ")"));
  return std::nullopt;
}

// Where a declaration was expanded from (a macro use site, else its own
// location).
Generator::Location Generator::Expansion(CXCursor cursor) const {
  CXFile file = nullptr;
  unsigned line = 0, column = 0, offset = 0;
  clang_.clang_getExpansionLocation(clang_.clang_getCursorLocation(cursor),
                                    &file, &line, &column, &offset);
  Location result;
  if (file) {
    result.file = Text(clang_, clang_.clang_getFileName(file));
  }
  result.offset = offset;
  return result;
}

std::string FloatLiteral(double value) {
  char buffer[64];
  const auto [end, error] =
      std::to_chars(buffer, buffer + sizeof buffer, value);
  std::string result(buffer, error == std::errc() ? end : buffer);
  // Agni needs a `.` in a float literal: `1e+30` -> `1.0e+30`, `2` -> `2.0`.
  if (result.find('.') == std::string::npos) {
    const size_t exponent = result.find('e');
    result.insert(exponent == std::string::npos ? result.size() : exponent,
                  ".0");
  }
  return result;
}

// Numeric object-like macros (R6a.9b): a second parse of a synthetic TU that
// includes the header and declares `static const __typeof__((M))
// crux_bind_c_macro_N = (M);` per macro; clang evaluates each initializer. Not
// an integer / finite floating constant -> listed (E0606).
void EvaluateMacros(const LibClang& clang, CXIndex index,
                    const fs::path& header,
                    const std::vector<std::string>& arguments,
                    Generator& generator, bool string_macros) {
  const std::vector<std::string>& macros = generator.Macros();
  if (macros.empty()) {
    return;
  }
  std::string source = "#include \"" + header.generic_string() + "\"\n";
  for (size_t i = 0; i < macros.size(); ++i) {
    const std::string& m = macros[i];
    source += "static const __typeof__((";
    source += m;
    source += ")) crux_bind_c_macro_";
    source += std::to_string(i);
    source += " = (";
    source += m;
    source += ");\n";
  }
  // Same directory as the header: every opened file stays the header's own set
  // (D985).
  const std::string name =
      (header.parent_path() / "crux_bind_c_macros.c").string();
  CXUnsavedFile unsaved{
      name.c_str(), source.c_str(),
      static_cast<unsigned long>(source.size())};  // NOLINT(google-runtime-int)
  std::vector<const char*> argv;
  argv.reserve(arguments.size() + 1);
  for (const std::string& argument : arguments) {
    argv.push_back(argument.c_str());
  }
  argv.push_back("-ferror-limit=0");
  CXTranslationUnit unit = nullptr;
  clang.clang_parseTranslationUnit2(
      index, name.c_str(), argv.data(), static_cast<int>(argv.size()), &unsaved,
      1, kCxTranslationUnitSkipFunctionBodies, &unit);
  struct State {
    const LibClang* clang;
    fs::path synthetic;
    std::map<size_t, CXCursor> found;
  } state{&clang, fs::path(name).lexically_normal(), {}};
  if (unit) {
    clang.clang_visitChildren(
        clang.clang_getTranslationUnitCursor(unit),
        [](CXCursor cursor, CXCursor, CXClientData data) {
          auto& s = *static_cast<State*>(data);
          if (cursor.kind != kCxCursorVarDecl) {
            return kCxChildVisitContinue;
          }
          // Only the synthetic file's own declarations: the untrusted header
          // may declare a `crux_bind_c_macro_*` name too (a non-number must not
          // throw, nor win).
          CXFile file = nullptr;
          unsigned line = 0, column = 0, offset = 0;
          s.clang->clang_getFileLocation(
              s.clang->clang_getCursorLocation(cursor), &file, &line, &column,
              &offset);
          if (!file ||
              fs::path(Text(*s.clang, s.clang->clang_getFileName(file)))
                      .lexically_normal() != s.synthetic) {
            return kCxChildVisitContinue;
          }
          const std::string var =
              Text(*s.clang, s.clang->clang_getCursorSpelling(cursor));
          constexpr std::string_view kPrefix = "crux_bind_c_macro_";
          if (var.starts_with(kPrefix)) {
            const std::string_view digits =
                std::string_view(var).substr(kPrefix.size());
            size_t index = 0;
            const auto parsed = std::from_chars(
                digits.data(), digits.data() + digits.size(), index);
            if (parsed.ec == std::errc() &&
                parsed.ptr == digits.data() + digits.size()) {
              s.found.emplace(index, cursor);
            }
          }
          return kCxChildVisitContinue;
        },
        &state);
  }
  for (size_t i = 0; i < macros.size(); ++i) {
    const auto it = state.found.find(i);
    const std::string literal =
        EvaluatedLiteral(clang, it == state.found.end()
                                    ? nullptr
                                    : clang.clang_Cursor_Evaluate(it->second));
    if (literal.empty()) {
      if (!string_macros || !generator.TryStringMacro(macros[i])) {
        generator.MacroSkipped(macros[i]);
      }
    } else {
      generator.Constant(macros[i], clang.clang_getCursorType(it->second),
                         literal);
    }
  }
  if (unit) {
    clang.clang_disposeTranslationUnit(unit);
  }
}


}  // namespace Agni::bind_c
