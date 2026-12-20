#include <cstddef>
#include <exception>
#include <iostream>
#include <string_view>

#include "CheckedModule.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/Program.hpp"
#include "model/Unit.hpp"
#include "source/SourceFile.hpp"

namespace Agni
{
namespace
{
using Testing::Require;
auto CheckClosure(std::string_view body, std::string_view code = {}, std::string_view message = {}, size_t start = 0,
                  size_t end = 0) -> Program
{
    auto program = Testing::CheckModule(body, !code.empty(), "closures");
    if (!code.empty())
    {
        const auto& error = program.m_Units[0]->m_Source->m_Diagnostics.at(0);
        Require(error.m_Code == code && error.m_Message == message && error.m_Span.m_Start == start &&
                    error.m_Span.m_End == end,
                "closure diagnostic changed");
    }
    return program;
}
auto Capture(const Structure& env) -> const Function::Capture&
{
    const auto& closure = *env.m_Closure;
    Require(closure.m_ClosureScanned && closure.m_ClosureRewritten && closure.m_ClosureCaptures.size() == 1,
            "expected one rewritten capture");
    return closure.m_ClosureCaptures.front();
}
void TestNested()
{
    const auto k_Program = CheckClosure("fn main() { var k = 1; var o = fn() { var i = fn() { k += 1; }; i(); }; "
                                        "o(); }");
    Require(k_Program.m_ClosureEnvironments.size() == 2, "nested assignment lost an environment");
    for (const auto& env : k_Program.m_ClosureEnvironments)
    {
        const auto& capture = Capture(*env);
        Require(capture.m_Name == "k" && capture.m_Assigned && env->m_ClosureMutable && !env->m_ClosureOnce,
                "nested assignment did not propagate through outer closure");
    }
    CheckClosure("fn main() { var k = 1; let o = fn() { var i = fn() { k += 1; }; i(); }; "
                 "o(); }",
                 "E0104", "an exclusive borrow requires a mutable place", 89, 90);
    const auto k_Shadow = CheckClosure("fn main() { let k = 1; let o = fn(): i32 { let k = 2; let i = fn(): i32 "
                                       "=> k; return i(); }; o(); }");
    Require(k_Shadow.m_ClosureEnvironments.size() == 1 &&
                Capture(*k_Shadow.m_ClosureEnvironments.front()).m_Name == "k",
            "outer closure kept an inner-only capture hidden by a local");
    CheckClosure("fn main() { let k = 1; let f = fn(): i32 { let k = 2; return k; }; }", "E0901",
                 "closure rebinds captured name 'k' in its body; rename the inner binding", 48, 82);
}
void TestMoves()
{
    const auto k_Moved = CheckClosure("fn moved<T>(x:T):T{let f=fn [move x]():T=>move x;return f();}");
    const auto& once = *k_Moved.m_ClosureEnvironments.at(0);
    Require(once.m_ClosureOnce && Capture(once).m_Moved && Capture(once).m_Consumed,
            "owned capture did not require a consuming call");
    const auto k_Projected = CheckClosure("struct Res {id:i32;} fn main(){let x=Res{id:1};let f=fn [move "
                                          "x]():i32=>x.id;f();f();}");
    const auto& reusable = *k_Projected.m_ClosureEnvironments.at(0);
    Require(!reusable.m_ClosureOnce && Capture(reusable).m_Moved && !Capture(reusable).m_Consumed,
            "copyable projection consumed an owned capture");
}
void TestReturns()
{
    const auto k_Implicit = CheckClosure("fn pass<T>(x:T):T{let f=fn [move x]()=>x;return f();}");
    Require(k_Implicit.m_ClosureEnvironments.at(0)->m_ClosureOnce,
            "implicit return did not consume its generic capture");
    const auto k_Conditional = CheckClosure("struct Item{value:i32;} struct Pair{a:own Item;b:own Item;} "
                                            "struct Wrapper{pair:Pair;} fn pass(p:Wrapper):own Item{let f=fn [move "
                                            "p](c:bool):own Item=>"
                                            "if c{(p.pair).a}else{p.pair.b};return f(true);}");
    Require(k_Conditional.m_ClosureEnvironments.at(0)->m_ClosureOnce, "conditional owned projection remained reusable");
    const auto k_Result = CheckClosure("struct Item{value:i32;} struct Pair{a:own Item;b:own Item;} "
                                       "enum E{bad} fn pass(p:Pair):own Item fails E{let f=fn [move p]():own "
                                       "Item fails E{return ok(p.a);};return f();}");
    Require(k_Result.m_ClosureEnvironments.at(0)->m_ClosureOnce, "result payload lost its consuming return context");
    const auto k_Projected = CheckClosure("struct Item{value:i32;} struct Pair{a:own Item;b:own Item;} "
                                          "fn pass(p:Pair):i32{let f=fn [move p]()=>p.a.value;return f()+f();}");
    Require(!k_Projected.m_ClosureEnvironments.at(0)->m_ClosureOnce, "read through an owner consumed its capture");
}
void TestReborrows()
{
    const auto k_Receiver = CheckClosure("struct Item{value:i32;} fn Item.bump(self:&mut Item){self.value+=1;} "
                                         "fn main(){var x=Item{value:0};let r=&mut x;var f=fn(){r.bump();};f();}");
    const auto& method = Capture(*k_Receiver.m_ClosureEnvironments.at(0));
    Require(method.m_Reborrow == 2 && method.m_Methods.size() == 1 && method.m_Methods.front() == "bump",
            "exclusive method receiver was not reborrowed");

    const auto k_MutableRef = CheckClosure("fn bump(r:&mut i32){*r+=1;} fn main(){var x=1;let r=&mut x;var "
                                           "f=fn(){bump(r);};f();}");
    const auto& exclusive = *k_MutableRef.m_ClosureEnvironments.at(0);
    const auto& argument = Capture(exclusive);
    Require(exclusive.m_ClosureMutable && argument.m_Reborrow == 2 && argument.m_Passed.size() == 1 &&
                argument.m_Passed.front().first == "bump" && argument.m_Passed.front().second == 0,
            "exclusive argument was not reborrowed in place");
    const auto k_SharedRef = CheckClosure("fn main(){let x=1;let r=&x;let f=fn():i32=>*r;f();}");
    const auto& shared = *k_SharedRef.m_ClosureEnvironments.at(0);
    Require(!shared.m_ClosureMutable && Capture(shared).m_ByCopy && !Capture(shared).m_Reborrow,
            "shared reference was not captured by copy");
}
} // namespace
} // namespace Agni
auto main() -> int
{
    try
    {
        Agni::TestNested();
        Agni::TestMoves();
        Agni::TestReturns();
        Agni::TestReborrows();
    }
    catch (const std::exception& error)
    {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
