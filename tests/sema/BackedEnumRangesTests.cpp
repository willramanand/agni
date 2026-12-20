#include <cstddef>
#include <exception>
#include <iostream>
#include <string>
#include <string_view>
#include <vector>

#include "CheckedModule.hpp"
#include "diagnostics/Diagnostic.hpp"
#include "diagnostics/Recovery.hpp"
#include "model/Program.hpp"
#include "sema/CheckProgram.hpp"
#include "source/SourceFile.hpp"

namespace Agni
{
namespace
{
using testing::Require;

struct ExpectedDiagnostic
{
    std::string_view m_Code;
    std::size_t m_StartOffset;
};

[[nodiscard]]
auto CheckFixture(std::string_view body) -> std::vector<Diagnostic>
{
    Program program;
    program.m_Units.push_back(testing::ParseModule(body, "local", false));
    program.m_Order = {0};
    ClearThreadBail();
    check(program, false);
    ClearThreadBail();
    return program.m_Units.front()->m_Source->m_Diagnostics;
}

void VerifyDiagnostics(std::string_view body, const std::vector<ExpectedDiagnostic>& expected, const char* context)
{
    const auto k_Actual = CheckFixture(body);
    if (k_Actual.size() != expected.size())
    {
        std::string msg = context;
        msg += ": expected ";
        msg += std::to_string(expected.size());
        msg += " diagnostics, got ";
        msg += std::to_string(k_Actual.size());
        for (const auto& diag : k_Actual)
        {
            msg += " [";
            msg += diag.m_Code;
            msg += "@";
            msg += std::to_string(diag.m_Span.m_Start);
            msg += "]";
        }
        throw std::runtime_error(msg);
    }
    for (std::size_t index = 0; index < expected.size(); ++index)
    {
        const auto& diag = k_Actual[index];
        const auto& want = expected[index];
        Require(diag.m_Code == want.m_Code && diag.m_Span.m_Start == want.m_StartOffset, context);
    }
}

void CheckOverflowDoesNotLeakConstantState()
{
    VerifyDiagnostics("enum Bad:u8 { a=256 } fn ok(){} fn go(){ok();}", {{"E0501", 30}},
                      "invalid u8 discriminant leaked constant_initializer into ordinary call");
    VerifyDiagnostics("enum Bad:u8 { a=256 } fn ok(){} fn go(){ok();} fn after(){missing();}",
                      {{"E0501", 30}, {"E0100", 72}},
                      "invalid u8 discriminant leaked constant_initializer or hid missing() E0100");
    VerifyDiagnostics("enum Good:u8 { a=0 } fn ok(){} fn go(){ok();}", {}, "valid backed enum control failed");
}
} // namespace
} // namespace Agni

auto main() -> int
{
    try
    {
        Agni::CheckOverflowDoesNotLeakConstantState();
    }
    catch (const std::exception& error)
    {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
