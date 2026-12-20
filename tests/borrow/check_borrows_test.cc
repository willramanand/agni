#include <cstddef>
#include <cstdint>
#include <exception>
#include <iostream>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>

#include "borrow/check.h"
#include "borrow_facts.hpp"
#include "diagnostics/diagnostic.h"
#include "diagnostics/stop.h"
#include "model/function.h"
#include "model/module.h"
#include "model/program.h"
#include "model/unit.h"
#include "sema/check_program.h"
#include "source/source_file.h"
#include "source/span.h"
#include "syntax/lexer.h"
#include "syntax/parser.h"

namespace crux {
namespace {

struct Case {
  std::string_view text;
  uint64_t sparse_work;
  uint64_t dense_work;
  size_t loans;
  std::string_view error = {};
  size_t start = 0;
  size_t end = 0;
};

void Require(bool condition, const char* message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}

void Run(const Case& test, bool dense) {
  set_borrow_engine_for_testing(dense);
  Program program;
  auto& unit = *program.units.emplace_back(std::make_unique<Unit>());
  unit.storage = std::make_unique<Source>();
  unit.source = unit.storage.get();
  auto& source = *unit.source;
  source.text = test.text;
  source.path = "flow.agni";
  unit.module = parse(source, lex(source));
  program.order.push_back(0);
  check(program, false);
  Require(source.diagnostics.empty(), "before borrowing");
  BorrowFacts facts;
  uint64_t work = 0;
  bool stopped = false;
  try {
    check_borrows(program, work, false, &facts);
  } catch (const Stop&) {
    stopped = true;
  }
  Require(stopped == !test.error.empty() && program.borrows_checked &&
              program.borrow_run == 0 && borrow_facts_sink() == nullptr,
          "borrow pass cleanup");
  Require(work == (dense ? test.dense_work : test.sparse_work), "charged work");
  Require(source.diagnostics.size() == (stopped ? 1u : 0u), "diagnostic count");
  if (stopped) {
    const auto& error = source.diagnostics.front();
    Require(error.code == test.error && error.span.start == test.start &&
                error.span.end == test.end,
            "first diagnostic or span");
  }
  Require(facts.loans.size() == test.loans, "loan count");
  if (test.error == "E0201") {
    Require(facts.moves.size() == 1 && facts.moves[0].source == &source &&
                facts.moves[0].site.start == 133,
            "move before rejection");
  } else {
    Require(facts.moves.empty(), "unexpected moves");
  }
  if (unit.module.functions.front().name == "Pair.read") {
    const auto& view = unit.module.functions.front().inferred_receiver_view;
    Require(program.summary_view_edges == 1 && view.active &&
                view.entries.size() == 1 &&
                view.entries.front().field_indices.size() == 1 &&
                view.entries.front().field_indices.front() == 0 &&
                !view.entries.front().exclusive,
            "inferred receiver field");
  }
  if (!stopped && !facts.loans.empty()) {
    Require(facts.loans.front().source == &source &&
                !facts.loans.front().live.empty(),
            "loan use missing");
  }
}
}  // namespace
}  // namespace crux

int main() {
  using crux::Case;
  // Work units and diagnostic spans recorded before the borrow split. The
  // engine override bypasses the small-body shortcut for both runs.
  constexpr Case kCases[] = {
      {"module flow; struct Pair { a:i32; b:i32; } fn "
       "Pair.read(self:&Pair):i32{return self.a;} fn use(p:&Pair):i32{return "
       "p.read();}",
       201, 145, 3},
      {"module flow; fn first():i32{var n:i32=1; let r=&n; let a=*r; let "
       "w=&mut n; *w=2; return a;}",
       249, 173, 2},
      {"module flow; fn first():i32{var n:i32=1; let r=&n; n=2; return *r;}",
       266, 109, 1, "E0202", 51, 55},
      {"module flow; struct Item { value:i32; } fn take(item:own "
       "Item):i32{return item.value;} fn f():i32{let x=new Item{value:3};let "
       "c=take(move x);return c+take(move x);}",
       279, 161, 0, "E0201", 160, 161},
      // Sparse checking sees the repeated move first. Replay must report the
      // earlier conflicting assignment and undo speculative move facts.
      {"module flow; struct Item { value:i32; } fn take(item:own "
       "Item):i32{return item.value;} fn f():i32{var n:i32=1;let r=&n;n=2;let "
       "x=new Item{value:3};let c=take(move x);return c+take(move x)+*r;}",
       414, 212, 1, "E0202", 119, 123},
      {"module flow; fn f(flag:bool):i32{var n:i32=1;var b:i32=0;let "
       "r=&n;if(flag){b=*r;}else{b=4;}n=b;return n;}",
       363, 264, 1}};
  for (const auto& test : kCases) {
    for (bool dense : {false, true}) {
      try {
        crux::Run(test, dense);
      } catch (const std::exception& error) {
        std::cerr << (dense ? "dense" : "sparse") << " failed " << error.what()
                  << "\n"
                  << test.text << "\n";
        return 1;
      }
    }
  }
  crux::set_borrow_engine_for_testing(std::nullopt);
}
