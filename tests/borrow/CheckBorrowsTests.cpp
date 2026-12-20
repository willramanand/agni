#include <cstddef>
#include <cstdint>
#include <exception>
#include <iostream>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>

#include "borrow/Check.hpp"
#include "borrow/Facts.hpp"
#include "diagnostics/Diagnostic.hpp"
#include "model/Function.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/Unit.hpp"
#include "sema/check_program.h"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"
#include "syntax/Lexer.hpp"
#include "syntax/Parser.hpp"

namespace Agni
{
namespace
{

struct Case
{
    std::string_view m_Text;
    uint64_t m_SparseWork;
    uint64_t m_DenseWork;
    size_t m_Loans;
    std::string_view m_Error = {};
    size_t m_Start = 0;
    size_t m_End = 0;
};

void Require(bool condition, const char* message)
{
    if (!condition)
    {
        throw std::runtime_error(message);
    }
}

void Run(const Case& test, bool dense)
{
    SetBorrowEngineForTesting(dense);
    Program program;
    auto& unit = *program.m_Units.emplace_back(std::make_unique<Unit>());
    unit.m_Storage = std::make_unique<Source>();
    unit.m_Source = unit.m_Storage.get();
    auto& source = *unit.m_Source;
    source.m_Text = test.m_Text;
    source.m_Path = "flow.agni";
    unit.m_Module = Parse(source, Lex(source));
    program.m_Order.push_back(0);
    check(program, false);
    Require(source.m_Diagnostics.empty(), "before borrowing");
    BorrowFacts facts;
    uint64_t work = 0;
    const bool k_Stopped = !TryCheckBorrows(program, work, false, &facts);
    Require(k_Stopped == !test.m_Error.empty() && program.m_BorrowsChecked && program.m_BorrowRun == 0 &&
                BorrowFactsSink() == nullptr,
            "borrow pass cleanup");
    Require(work == (dense ? test.m_DenseWork : test.m_SparseWork), "charged work");
    Require(source.m_Diagnostics.size() == (k_Stopped ? 1u : 0u), "diagnostic count");
    if (k_Stopped)
    {
        const auto& error = source.m_Diagnostics.front();
        Require(error.m_Code == test.m_Error && error.m_Span.m_Start == test.m_Start &&
                    error.m_Span.m_End == test.m_End,
                "first diagnostic or span");
    }
    Require(facts.m_Loans.size() == test.m_Loans, "loan count");
    if (test.m_Error == "E0201")
    {
        Require(facts.m_Moves.size() == 1 && facts.m_Moves[0].m_Source == &source &&
                    facts.m_Moves[0].m_Site.m_Start == 133,
                "move before rejection");
    }
    else
    {
        Require(facts.m_Moves.empty(), "unexpected moves");
    }
    if (unit.m_Module.m_Functions.front().m_Name == "Pair.read")
    {
        const auto& view = unit.m_Module.m_Functions.front().m_InferredReceiverView;
        Require(program.m_SummaryViewEdges == 1 && view.m_Active && view.m_Entries.size() == 1 &&
                    view.m_Entries.front().m_FieldIndices.size() == 1 &&
                    view.m_Entries.front().m_FieldIndices.front() == 0 && !view.m_Entries.front().m_Exclusive,
                "inferred receiver field");
    }
    if (!k_Stopped && !facts.m_Loans.empty())
    {
        Require(facts.m_Loans.front().m_Source == &source && !facts.m_Loans.front().m_Live.empty(), "loan use missing");
    }
}
} // namespace
} // namespace Agni

auto main() -> int
{
    using Agni::Case;
    // Work units and diagnostic spans recorded before the borrow split. The
    // engine override bypasses the small-body shortcut for both runs.
    constexpr Case k_Cases[] = {
        {"module flow; struct Pair { a:i32; b:i32; } fn "
         "Pair.read(self:&Pair):i32{return self.a;} fn use(p:&Pair):i32{return "
         "p.read();}",
         201, 145, 3},
        {"module flow; fn first():i32{var n:i32=1; let r=&n; let a=*r; let "
         "w=&mut n; *w=2; return a;}",
         249, 173, 2},
        {"module flow; fn first():i32{var n:i32=1; let r=&n; n=2; return *r;}", 266, 109, 1, "E0202", 51, 55},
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
    for (const auto& test : k_Cases)
    {
        for (bool dense : {false, true})
        {
            try
            {
                Agni::Run(test, dense);
            }
            catch (const std::exception& error)
            {
                std::cerr << (dense ? "dense" : "sparse") << " failed " << error.what() << "\n" << test.m_Text << "\n";
                return 1;
            }
        }
    }
    Agni::SetBorrowEngineForTesting(std::nullopt);
}
