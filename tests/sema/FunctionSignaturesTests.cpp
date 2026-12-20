#include "sema/passes/FunctionSignatures.hpp"

#include <exception>
#include <iostream>
#include <string>

#include "checked_module.h"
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
using testing::Require;
void CheckReceiverAndDestructor()
{
    const auto k_Program = testing::CheckModule("struct Guard {value:i32;} drop fn Guard(self:&mut Guard){} fn "
                                                "Guard.get(self:&Guard):&i32{return &self.value;}");
    const auto& module = k_Program.units.front()->module;
    const auto& drop = module.functions.at(0);
    const auto& method = module.functions.at(1);
    Require(module.structures.front().destructor == &drop && !drop.receiver && method.receiver &&
                method.borrow_source == 0 && !method.borrow_sources_more,
            "destructor and method signature paths crossed");
}
void CheckDeclaredAndAsyncLoans()
{
    auto program = testing::CheckModule("fn choose(a:&i32, b:&i32):&i32 from b,a{return b;} fn "
                                        "work(n:i32,x:&i32,y:&i32){}");
    auto& unit = *program.units.front();
    const auto& choose = unit.module.functions.at(0);
    Require(choose.borrow_source == 1 && choose.borrow_sources_more && choose.borrow_sources_more->size() == 1 &&
                choose.borrow_sources_more->front() == 0,
            "explicit borrow source order changed");
    auto& work = unit.module.functions.at(1);
    work.async_function = true;
    ResolveResultBorrows(program, *unit.source, work, program.contract_role(work));
    Require(work.borrow_source == 1 && work.borrow_sources_more && work.borrow_sources_more->size() == 1 &&
                work.borrow_sources_more->front() == 2,
            "async result dropped a borrowed argument");
    const auto k_Rejected = testing::CheckModule("fn bad(a:&i32):&i32 from a,a{return a;} fn good(a:&i32):&i32 from "
                                                 "a{return a;}",
                                                 true);
    const auto& failed = *k_Rejected.units.front();
    Require(failed.source->m_Diagnostics.front().m_Code == "E0204" && failed.module.functions.at(0).poisoned &&
                !failed.module.functions.at(1).poisoned && failed.module.functions.at(1).borrow_source == 0,
            "duplicate source disrupted later signatures");
}
void CheckEntryOrder()
{
    const auto k_Program = testing::CheckModule(R"(struct Scope {}
 @runtime::scope("entry") fn run<F:FnOnce(&Scope)>(f:F){discard f;}
 @runtime::scope("spawn") unsafe fn Scope.spawn(self:&Scope,n:i32){})");
    const auto& functions = k_Program.units.front()->module.functions;
    Require(functions.at(0).scope_entry && functions.at(1).scoped_spawn,
            "scope entry did not see a later spawn method");
    const auto k_Missing = testing::CheckModule(R"(struct Scope {}
 @runtime::scope("entry") fn run<F:FnOnce(&Scope)>(f:F){discard f;})",
                                                true);
    const auto& error = k_Missing.units.front()->source->m_Diagnostics.front();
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
