#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "base/Digest.hpp"
#include "cache/snapshot/SnapshotStore.hpp"
#include "driver/ModuleSession.hpp"
#include "model/Arena.hpp"
#include "model/Function.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "modules/Load.hpp"
#include "source/ShippedStd.hpp"
#include "source/SourceFile.hpp"
#include "syntax/Lexer.hpp"
#include "syntax/Parser.hpp"
#include "Target.hpp"

using namespace Agni;
namespace fs = std::filesystem;

static void check_or_die(bool cond, const char* msg) {
  if (!cond) {
    std::cerr << "FAIL: " << msg << '\n';
    std::exit(1);
  }
}

static bool has_import_alias(const Module& m, std::string_view alias) {
  for (const auto& imp : m.m_Imports) {
    if (imp.m_Alias == alias) {
      return true;
    }
  }
  return false;
}

static bool has_closure_fn(const Module& m) {
  for (const auto& f : m.m_Functions) {
    if (f.m_Closure && f.m_Name.rfind("$closure", 0) == 0) {
      return true;
    }
  }
  return false;
}

int main() {
  const fs::path& std_root = ShippedStdRoot();
  check_or_die(!std_root.empty(),
               "probe must discover the staged standard library");

  // 1. Regression: `..`/`..=` for/slice must NOT trigger `$Range` or
  // `$RangeInclusive` imports.
  {
    const std::string src = R"(
module regr::ranges;
fn loop_only(xs: Slice<i32>): i32 {
    var acc: i32 = 0;
    for (i in 0..3) { acc = acc + i; }
    let sub = xs[0..=1];
    return acc + sub[0];
}
fn plain_skippable(x: i32): i32 {
    return x + 42;
}
)";
    Source s_full{"ranges_full.agni", src, {}};
    check_or_die(s_full.TryValidate(), "ranges full validate clean");
    Module m_full = Parse(s_full, Lex(s_full));
    check_or_die(s_full.m_Diagnostics.empty(), "ranges full parse clean");

    Source s_decl{"ranges_decl.agni", src, {}};
    check_or_die(s_decl.TryValidate(), "ranges decl validate clean");
    Module m_decl = ParseDeclOnly(s_decl, Lex(s_decl));
    check_or_die(s_decl.m_Diagnostics.empty(), "ranges decl parse clean");

    check_or_die(!has_import_alias(m_full, "$Range"),
                 "full must not inject $Range");
    check_or_die(!has_import_alias(m_decl, "$Range"),
                 "decl_only must NOT inject spurious $Range on for/slice ..");
    check_or_die(!has_import_alias(m_full, "$RangeInclusive"),
                 "full must not inject $RangeInclusive on slice ..=");
    check_or_die(
        !has_import_alias(m_decl, "$RangeInclusive"),
        "decl_only must NOT inject spurious $RangeInclusive on slice ..=");

    const Function* loop_fn = nullptr;
    Function* skip_fn = nullptr;
    for (auto& f : m_decl.m_Functions) {
      if (f.m_Name == "loop_only") {
        loop_fn = &f;
      }
      if (f.m_Name == "plain_skippable") {
        skip_fn = &f;
      }
    }
    check_or_die(loop_fn && loop_fn->m_LazyBody.m_End == 0,
                 "loop_only with ../..= must fall back cleanly");
    check_or_die(skip_fn && skip_fn->m_LazyBody.m_End != 0,
                 "plain_skippable must skip");
    AstArenaScope scope(m_decl.m_Arena.get());
    check_or_die(ParseLazyBody(s_decl, *skip_fn),
                 "plain_skippable lazy reparse");
  }

  // 2. Regression: closure literals `fn(` / `fn[` and interpolated strings
  // `$"..."` must fall back cleanly so `$closureN` lifting is preserved and
  // `ParseLazyBody` never drops closures.
  {
    const std::string src = R"(
module regr::closures;
fn with_closure(x: i32): i32 {
    let f = fn(n: i32): i32 => n + x;
    return f(1);
}
fn with_block_closure(x: i32): i32 {
    let f = fn(n: i32): i32 { return n + x; };
    return f(2);
}
fn with_interp(x: i32): StringView {
    return $"val={x}";
}
struct GenBox<T> { value: T; }
fn GenBox.get(self: &GenBox<T>): T { return self.value; }
const fn cadd(a: i32, b: i32): i32 { return a + b; }
struct Foo { x: i32; }
fn Foo.inc(self: Foo): i32 { return self.x + 1; }
drop fn Foo(self: &mut Foo) {}
)";
    Source s{"closures.agni", src, {}};
    check_or_die(s.TryValidate(), "closures validate clean");
    Module m = ParseDeclOnly(s, Lex(s));
    check_or_die(s.m_Diagnostics.empty(), "closures parse clean");
    check_or_die(has_closure_fn(m),
                 "decl_only must preserve lifted $closureN functions");
    check_or_die(has_import_alias(m, "$text"),
                 "decl_only must preserve $text import");

    auto find_fn = [&](std::string_view name) -> Function* {
      for (auto& f : m.m_Functions) {
        if (f.m_Name == name) {
          return &f;
        }
      }
      return nullptr;
    };
    Function* w_cl = find_fn("with_closure");
    Function* w_cap = find_fn("with_block_closure");
    Function* w_int = find_fn("with_interp");
    Function* gen_m = find_fn("GenBox.get");
    Function* c_fn = find_fn("cadd");
    Function* f_drop = find_fn("$drop.Foo");
    Function* f_inc = find_fn("Foo.inc");
    check_or_die(w_cl && w_cl->m_LazyBody.m_End == 0,
                 "with_closure must fall back cleanly");
    check_or_die(w_cap && w_cap->m_LazyBody.m_End == 0,
                 "with_capture_closure must fall back cleanly");
    check_or_die(w_int && w_int->m_LazyBody.m_End == 0,
                 "with_interp must fall back cleanly");
    check_or_die(gen_m && gen_m->m_LazyBody.m_End == 0,
                 "GenBox.get must NOT skip");
    check_or_die(c_fn && c_fn->m_LazyBody.m_End == 0,
                 "const fn cadd must NOT skip");
    check_or_die(f_drop && f_drop->m_LazyBody.m_End == 0,
                 "drop Foo must NOT skip");
    check_or_die(f_inc && f_inc->m_LazyBody.m_End != 0, "Foo.inc must skip");

    AstArenaScope scope(m.m_Arena.get());
    check_or_die(ParseLazyBody(s, *f_inc), "Foo.inc lazy reparse must succeed");
  }

  // 3. Full vs decl_only closure on std::uuid::Uuid: exact module/import
  // parity, 100% lazy-reparse, and SerializeStdSnapshot refusal when any
  // `lazy_body.end != 0`.
  {
    const std::string entry_text =
        "module app::main;\nimport std::uuid::Uuid;\nfn main() { let u = "
        "Uuid.nil(); discard u.is_nil(); }\n";
    TargetDescription target = host_target();
    BuildConfig cfg{&target};
    const fs::path app_root = fs::temp_directory_path();

    Source e_decl{"app.agni", entry_text, {}};
    check_or_die(e_decl.TryValidate(), "decl entry validate clean");
    Module m_decl_entry = Parse(e_decl, Lex(e_decl));
    Program p_decl = LoadProgramDeclOnlyStd(e_decl, std::move(m_decl_entry),
                                            app_root, nullptr, cfg);

    Source e_full{"app.agni", entry_text, {}};
    check_or_die(e_full.TryValidate(), "full entry validate clean");
    Module m_full_entry = Parse(e_full, Lex(e_full));
    Program p_full =
        LoadProgram(e_full, std::move(m_full_entry), app_root, nullptr, cfg);

    check_or_die(p_full.m_Units.size() == p_decl.m_Units.size(),
                 "closure unit count mismatch");
    size_t std_total = 0, std_skipped = 0, std_reparsed = 0;
    for (size_t i = 0; i < p_decl.m_Units.size(); ++i) {
      auto& du = *p_decl.m_Units[i];
      const auto& fu = *p_full.m_Units[i];
      check_or_die(du.m_Module.m_Name == fu.m_Module.m_Name,
                   "unit name order mismatch");
      check_or_die(du.m_Module.m_Imports.size() == fu.m_Module.m_Imports.size(),
                   "decl_only must match full import count per unit (no "
                   "spurious $Range)");
      for (size_t j = 0; j < du.m_Module.m_Imports.size(); ++j) {
        check_or_die(
            du.m_Module.m_Imports[j].m_Path == fu.m_Module.m_Imports[j].m_Path &&
                du.m_Module.m_Imports[j].m_Alias == fu.m_Module.m_Imports[j].m_Alias,
            "import entry mismatch");
      }
      if (i == 0) {
        for (const auto& f : du.m_Module.m_Functions) {
          check_or_die(f.m_LazyBody.m_End == 0, "entry unit must not skip bodies");
        }
      } else if (du.m_ShippedStd) {
        check_or_die(du.m_Module.m_Functions.size() == fu.m_Module.m_Functions.size(),
                     "std fn count mismatch (no dropped $closureN)");
        AstArenaScope scope(du.m_Module.m_Arena.get());
        for (auto& f : du.m_Module.m_Functions) {
          ++std_total;
          if (f.m_LazyBody.m_End != 0) {
            ++std_skipped;
            check_or_die(
                ParseLazyBody(*du.m_Source, f),
                "every decl_only skipped std body must reparse cleanly");
            ++std_reparsed;
          }
        }
      }
    }
    std::cout << "REGR: uuid_units=" << p_decl.m_Units.size()
              << " std_fns=" << std_total << " std_skipped=" << std_skipped
              << " std_reparsed=" << std_reparsed << '\n';
    check_or_die(std_skipped > 100 && std_skipped == std_reparsed,
                 "expected >100 skipped std bodies with 100% lazy reparse");

    // Reload decl-only (since we reparsed above) and verify snapshot refusal.
    Source e_decl2{"app2.agni", entry_text, {}};
    check_or_die(e_decl2.TryValidate(), "decl2 entry validate clean");
    Module m_decl2 = Parse(e_decl2, Lex(e_decl2));
    Program p_decl2 = LoadProgramDeclOnlyStd(e_decl2, std::move(m_decl2),
                                             app_root, nullptr, cfg);
    Digest secret{};
    Digest ctx{};
    check_or_die(
        !SerializeStdSnapshot(secret, ctx, p_decl2, std_root).has_value(),
        "serialize_std_snapshot must refuse unit with lazy_body");
  }

  std::cout << "L53_REGR_OK\n";
  return 0;
}
