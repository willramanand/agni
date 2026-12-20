#include <cstddef>
#include <exception>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

#include "diagnostics/Diagnostic.hpp"
#include "diagnostics/Recovery.hpp"
#include "model/Ast.hpp"
#include "model/Function.hpp"
#include "model/GenericParam.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "sema/CheckProgram.hpp"
#include "sema/NameLookup.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"
#include "syntax/Lexer.hpp"
#include "syntax/Parser.hpp"

namespace Agni
{
namespace
{
void AddUnit(Program& program, std::string_view text)
{
    auto& unit = *program.m_Units.emplace_back(std::make_unique<Unit>());
    unit.m_Storage = std::make_unique<Source>();
    unit.m_Source = unit.m_Storage.get();
    unit.m_Source->m_Text = text;
    const auto k_Tokens = Lex(*unit.m_Source);
    unit.m_Module = Parse(*unit.m_Source, k_Tokens);
    unit.m_Source->m_Path = unit.m_Module.m_Name + ".agni";
    program.m_Order.push_back(program.m_Units.size() - 1);
}
void Require(bool value, const char* message)
{
    if (!value)
    {
        throw std::runtime_error(message);
    }
}

void ExpectFailure(Program& program, std::string_view code, size_t begin, size_t end, std::string_view message,
                   std::string_view rule = {})
{
    ClearThreadBail();
    Check(program, false);
    ClearThreadBail();
    const auto& errors = program.m_Units.front()->m_Source->m_Diagnostics;
    if (!errors.empty())
    {
        Require(errors.size() == 1, "unexpected signature diagnostic count");
        const auto& error = errors.front();
        Require(error.m_Code == code && error.m_Span.m_Start == begin && error.m_Span.m_End == end &&
                    error.m_Message == message,
                "signature diagnostic or declaration span changed");
        Require(rule.empty() || (error.m_Facts && error.m_Facts->m_Rule == rule), "signature diagnostic rule changed");
        return;
    }
    throw std::runtime_error("invalid declaration accepted");
}

void Reject(std::string_view text, std::string_view code, size_t begin, size_t end, std::string_view message,
            std::string_view rule = {})
{
    Program program;
    AddUnit(program, text);
    ExpectFailure(program, code, begin, end, message, rule);
}

void AddHydratedUnit(Program& program, std::string_view text)
{
    // Check the dependency first, then install its resolved declarations as
    // the snapshot loader does. Registration must keep the same source order.
    Program frozen;
    AddUnit(frozen, text);
    Check(frozen, false);
    auto api = std::move(frozen.m_Units.front());
    api->m_ShippedStd = true;
    api->m_SnapshotHydrated = true;
    program.m_Order.push_back(program.m_Units.size());
    program.m_Units.push_back(std::move(api));
}

void TestBorrowSignatures()
{
    Program accepted;
    AddUnit(accepted, "module one; fn f<F:Fn():i32>(v:F):i32{return v();}"
                      "interface Get{ref type Item;fn get(self:&mut "
                      "Self,key:&u32):Self.Item from self;}");
    Check(accepted, false);
    Reject("module one; fn f<F:Fn():i32>(v:F):F{return move v;}", "E0204", 12, 51,
           "closure type parameter 'F' cannot escape through the result "
           "(a closure borrows its captures for the call only)",
           "borrow.escaping-closure");
    Reject("module one; fn f<F:Fn():i32>(v:F?){}", "E0204", 29, 30,
           "closure type parameter 'F' may only be a whole parameter type "
           "(F, &F or &mut F)",
           "borrow.nested-closure");
    Reject("module one; interface Get{ref type Item;fn get(self:&mut "
           "Self,key:&u32):Self.Item from key;}",
           "E0204", 40, 91,
           "a requirement whose result names a `ref type` borrows the receiver: "
           "take `self` and write no `from` (or `from self`)",
           "borrow.lending-requirement");
    Reject("module one; interface I{fn f(a:&i32,b:i32):&i32 from b;}", "E0204", 24, 55,
           "'from' must name a borrowed input", "borrow.invalid-input");
    Reject("module one; interface I{fn f(a:&i32):&i32 from a,a;}", "E0204", 24, 51,
           "'from' names an input more than once", "borrow.duplicate-input");
    Reject("module one; fn bad<F: Fn(): i32 from self>(f: F): i32 => f();", "E0204", 19, 20,
           "'from' requires a borrowed result", "borrow.source-without-borrow");
    Reject("module one; fn bad<F: FnOnce(): &i32 from self>(f: F): i32 { discard f; "
           "return 0; }",
           "E0204", 19, 20, "'from self' is not valid on an `FnOnce` bound", "borrow.invalid-input");
}

void TestCSymbols()
{
    constexpr std::string_view k_First = "module one; extern C fn shared(p: u8*);";
    for (const auto k_AddDependency : {AddUnit, AddHydratedUnit})
    {
        Program pointers;
        AddUnit(pointers, k_First);
        k_AddDependency(pointers, "module two; extern C fn shared(p: void*?);");
        Check(pointers, false);
        Program conflict;
        AddUnit(conflict, k_First);
        k_AddDependency(conflict, "module two; extern C fn shared(p: i32);");
        ExpectFailure(conflict, "E0611", 12, 39,
                      "C symbol 'shared' is declared with a different signature in "
                      "module one "
                      "(identical `extern C fn` declarations share one symbol)");
    }

    Program aliases;
    AddUnit(aliases, R"(module one; @link::name("same") extern C fn first();)");
    AddUnit(aliases, R"(module two; @link::name("same") extern C fn second();)");
    Check(aliases, false);
    for (const auto& unit : aliases.m_Units)
    {
        Require(unit->m_Module.m_Functions.front().m_LinkName == "same", "explicit link name lost");
    }
    Reject(R"(module one; @link::name("same") extern C fn first(); @link::name("same") extern C fn second();)", "E0611",
           53, 94, "duplicate C symbol 'same' (also declared in module one)");
    Reject("module one; extern C fn crux_rt_secret();", "E0611", 12, 41,
           "C symbol 'crux_rt_secret' conflicts with the Agni runtime "
           "(`main`, `crux_*` reserved)");
}

void TestBinders()
{
    Program independent;
    AddUnit(independent, "module one; fn first<T>(a:T):T{return a;} fn "
                         "second<T>(b:T):T{return b;}");
    Check(independent, false);
    const auto& functions = independent.m_Units.front()->m_Module.m_Functions;
    Require(functions[0].m_Generics.front().m_Type.m_ParameterScope.Str() == "one:21" &&
                functions[1].m_Generics.front().m_Type.m_ParameterScope.Str() == "one:52",
            "unrelated generic functions share a binder");
    Program inherited;
    AddUnit(inherited, "module one; struct Cell<T> { item:T; } fn "
                       "Cell.view(self:&Cell<T>):&T from self{return &self.item;}");
    Check(inherited, false);
    const auto& member = inherited.m_Units.front()->m_Module.m_Functions.front();
    Require(member.m_Generics.front().m_Type.m_ParameterScope.Str() == "one:24", "member lost its owner's binder");
    Reject("module one; fn f<T,T>(a:T):T{return a;}", "E0101", 19, 20, "duplicate type parameter 'T'");
    Reject("module one; type Bytes<const N: usize> = u8[N];", "E0901", 29, 30,
           "const parameters on generic aliases are not checked yet");
    Reject("module one; fn f<const N: f32>() {}", "E0102", 23, 24,
           "const parameter 'N' needs an integer type (`const N: usize`)");
    Reject("module one; struct Cell<T> { item:T; } fn Cell<U>.view(self:&Self):&T "
           "from self{return &self.item;}",
           "E0419", 46, 49, "parameters come from `struct Cell<T>`; write `fn Cell.view`");
}
void TestOwners()
{
    Program associated;
    AddUnit(associated, R"(module one;
interface Get { type Item; fn get(self:&Self):Self.Item; }
struct First impl Get { item:i32; }
type First.Item=i32;
fn First.get(self:&Self):Self.Item{return self.item;}
struct Second impl Get { item:u32; }
type Second.Item=u32;
fn Second.get(self:&Self):Self.Item{return self.item;}
)");
    Check(associated, false);
    const auto& methods = associated.m_Units.front()->m_Module.m_Functions;
    Require(methods.at(0).m_Result.m_Name.Str() == "i32" && methods.at(1).m_Result.m_Name.Str() == "u32",
            "associated type escaped its method owner");

    Program generic;
    AddUnit(generic, R"(module one;
struct Cell<T>{item:T;}
fn Cell.make(value:T):Self{return Self{item:value};}
fn mk():Cell<i32>{return Cell<i32>.make(42);}
)");
    Check(generic, false);
    const auto& functions = generic.m_Units.front()->m_Module.m_Functions;
    const auto& factory = functions.at(0);
    Require(factory.m_Body && factory.m_Body->m_Statements.at(0)->m_Expr &&
                factory.m_Body->m_Statements.front()->m_Expr->m_Text == "Cell" &&
                functions.at(1).m_Result.m_Name.Str() == "one.Cell<i32>",
            "generic Self initializer lost its owner");
}

void TestLookupOrder()
{
    Program program;
    AddUnit(program, "module here;");
    AddUnit(program, "module remote;");
    auto& local = *program.m_Units.front();
    local.m_PackageId = "pkg";
    local.m_Module.m_Name = "pkg.here";
    local.m_Imports = {{"here", 1}, {"alias", 1}};
    local.m_ImportPaths = {{"alias", 0}, {"pkg.remote", 1}};
    const auto* remote = program.m_Units.back().get();
    Require(ExactUnit(program, local, "here") == &local && ExactUnit(program, local, "alias") == remote &&
                ExactUnit(program, local, "pkg.remote") == remote && ExactUnit(program, local, "missing") == nullptr,
            "logical name, alias or path precedence changed");
    // An imported type alias can refer to its target's defining module without a
    // user-visible alias. Only a valid hidden index can name it this way.
    Require(ExactUnit(program, local, "\0011") == remote && !ExactUnit(program, local, "\0012") &&
                !ExactUnit(program, local, "\001x"),
            "hidden module prefix accepted an invalid index");
}

} // namespace
} // namespace Agni

auto main() -> int
{
    try
    {
        Agni::TestCSymbols();
        Agni::TestBorrowSignatures();
        Agni::TestBinders();
        Agni::TestOwners();
        Agni::TestLookupOrder();
    }
    catch (const std::exception& error)
    {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
