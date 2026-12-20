#include "sema/passes/FunctionSignatures.hpp"

#include <exception>
#include <iostream>
#include <string>

#include "CheckedModule.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/Unit.hpp"
#include "sema/passes/ResultBorrows.hpp"
#include "source/SourceFile.hpp"

namespace Agni
{
namespace
{
using Testing::Require;
void CheckReceiverAndDestructor()
{
    const auto k_Program = Testing::CheckModule("struct Guard {value:i32;} drop fn Guard(self:&mut Guard){} fn "
                                                "Guard.get(self:&Guard):&i32{return &self.value;}");
    const auto& module = k_Program.m_Units.front()->m_Module;
    const auto& drop = module.m_Functions.at(0);
    const auto& method = module.m_Functions.at(1);
    Require(module.m_Structures.front().m_Destructor == &drop && !drop.m_Receiver && method.m_Receiver &&
                method.m_BorrowSource == 0 && !method.m_BorrowSourcesMore,
            "destructor and method signature paths crossed");
}
void CheckDeclaredAndAsyncLoans()
{
    auto program = Testing::CheckModule("fn choose(a:&i32, b:&i32):&i32 from b,a{return b;} fn "
                                        "work(n:i32,x:&i32,y:&i32){}");
    auto& unit = *program.m_Units.front();
    const auto& choose = unit.m_Module.m_Functions.at(0);
    Require(choose.m_BorrowSource == 1 && choose.m_BorrowSourcesMore && choose.m_BorrowSourcesMore->size() == 1 &&
                choose.m_BorrowSourcesMore->front() == 0,
            "explicit borrow source order changed");
    auto& work = unit.m_Module.m_Functions.at(1);
    work.m_AsyncFunction = true;
    ResolveResultBorrows(program, *unit.m_Source, work, program.ContractRole(work));
    Require(work.m_BorrowSource == 1 && work.m_BorrowSourcesMore && work.m_BorrowSourcesMore->size() == 1 &&
                work.m_BorrowSourcesMore->front() == 2,
            "async result dropped a borrowed argument");
    const auto k_Rejected = Testing::CheckModule("fn bad(a:&i32):&i32 from a,a{return a;} fn good(a:&i32):&i32 from "
                                                 "a{return a;}",
                                                 true);
    const auto& failed = *k_Rejected.m_Units.front();
    Require(failed.m_Source->m_Diagnostics.front().m_Code == "E0204" && failed.m_Module.m_Functions.at(0).m_Poisoned &&
                !failed.m_Module.m_Functions.at(1).m_Poisoned && failed.m_Module.m_Functions.at(1).m_BorrowSource == 0,
            "duplicate source disrupted later signatures");
}
void CheckEntryOrder()
{
    const auto k_Program = Testing::CheckModule(R"(struct Scope {}
 @runtime::scope("entry") fn run<F:FnOnce(&Scope)>(f:F){discard f;}
 @runtime::scope("spawn") unsafe fn Scope.spawn(self:&Scope,n:i32){})");
    const auto& functions = k_Program.m_Units.front()->m_Module.m_Functions;
    Require(functions.at(0).m_ScopeEntry && functions.at(1).m_ScopedSpawn,
            "scope entry did not see a later spawn method");
    const auto k_Missing = Testing::CheckModule(R"(struct Scope {}
 @runtime::scope("entry") fn run<F:FnOnce(&Scope)>(f:F){discard f;})",
                                                true);
    const auto& error = k_Missing.m_Units.front()->m_Source->m_Diagnostics.front();
    Require(error.m_Code == "E0801" && error.m_Message.find("callback parameter") != std::string::npos,
            "entry without a spawn method missed validation");
}
} // namespace
} // namespace Agni

auto main() -> int
{
    try
    {
        Agni::CheckReceiverAndDestructor();
        Agni::CheckDeclaredAndAsyncLoans();
        Agni::CheckEntryOrder();
    }
    catch (const std::exception& error)
    {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
