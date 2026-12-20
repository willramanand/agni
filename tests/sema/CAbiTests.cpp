#include <cstddef>
#include <exception>
#include <iostream>
#include <string_view>

#include "CheckedModule.hpp"
#include "model/Unit.hpp"
#include "source/SourceFile.hpp"

namespace Agni
{
namespace
{
using Testing::CheckModule;
using Testing::Require;

void Reject(std::string_view body, std::string_view message, size_t start, size_t end)
{
    const auto k_Program = CheckModule(body, true);
    const auto& error = k_Program.m_Units[0]->m_Source->m_Diagnostics.at(0);
    Require(error.m_Code == "E0609" && error.m_Message == message && error.m_Span.m_Start == start &&
                error.m_Span.m_End == end,
            "C ABI diagnostic changed");
}
void TestStorageAndSignatures()
{
    Reject("type A = bool; type B = A; extern C fn f(x:B):i32;",
           "native type 'bool' cannot be exposed in a C signature; use `c_bool`", 54, 55);
    CheckModule("type A = c_bool; type B = A; extern C fn f(x:B):B;");
    Reject("type A = bool; extern C fn f():A;", "native type 'bool' cannot be exposed in a C signature; use `c_bool`",
           28, 46);
    CheckModule("type A = c_bool[2]; extern C var b:A[2];");
    Reject("type A = bool[2]; extern C var b:A[2];",
           "type 'bool[2][2]' cannot be the type of C storage; use C scalars "
           "(`c_int`, ..), `c_bool`, raw pointers, c enum / c struct / c union "
           "or fixed arrays of them",
           31, 51);
    Reject("extern C let b:(c_int,i32);", "tuple type '(i32, i32)' cannot be C storage; use a `c struct`", 13, 40);
    Reject("extern C fn f(x:(i32,i32));",
           "tuple type '(i32, i32)' cannot be exposed in a C signature; use a `c "
           "struct`",
           27, 28);
    Reject("extern C fn f(x:i32?);",
           "native type 'i32?' cannot be exposed in a C signature; only a "
           "nullable raw or C fn pointer (`T*?`) crosses the C boundary",
           27, 28);
    CheckModule("extern C fn f(x:i32*?):i128;");
    Reject("extern C fn f(x:extern C fn(bool));",
           "native type 'bool' cannot be exposed in a C function pointer type; "
           "use C scalars, raw pointers or c struct",
           27, 28);
    Reject("c struct A {} extern C fn f(x:A);",
           "c struct 'test::A' has size zero and cannot pass by value in a C "
           "signature; pass a pointer",
           41, 42);
    Reject("c struct A {} extern C let b:A;",
           "type 'test::A' cannot be the type of C storage; use C scalars "
           "(`c_int`, ..), `c_bool`, raw pointers, c enum / c struct / c union "
           "or fixed arrays of them",
           27, 44);
    CheckModule("c struct A { x:i32; } extern C let b:A;");
    Reject("c struct A { x:bool; }",
           "c struct field 'x' has type bool, which has no C layout (use "
           "fixed-width numbers, raw pointers, fixed arrays or a c struct / c "
           "union)",
           26, 33);
    Reject("struct A { x:i32; } c struct B { x:A; }",
           "c struct field 'x' has type test::A, which has no C layout (use "
           "fixed-width numbers, raw pointers, fixed arrays or a c struct / c "
           "union)",
           46, 50);
}
} // namespace
} // namespace Agni

auto main() -> int
{
    try
    {
        Agni::TestStorageAndSignatures();
    }
    catch (const std::exception& error)
    {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
