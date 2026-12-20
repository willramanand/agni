#pragma once

#include <cstdio>
#include <cstdlib>
#include <memory>
#include <string>
#include <string_view>

#include "diagnostics/Recovery.hpp"
#include "model/Ast.hpp"
#include "model/Program.hpp"
#include "model/Unit.hpp"
#include "sema/CheckProgram.hpp"
#include "source/SourceFile.hpp"
#include "syntax/Lexer.hpp"
#include "syntax/Parser.hpp"

namespace Agni
{

namespace Testing
{
[[noreturn]]
inline void Fail(const char* message)
{
    std::fputs(message, stderr);
    std::fputc('\n', stderr);
    std::exit(1);
}

inline void Require(bool value, const char* message)
{
    if (!value)
    {
        Fail(message);
    }
}

inline auto ParseModule(std::string_view body, std::string_view moduleName, bool shippedStd) -> std::unique_ptr<Unit>
{
    auto parsed = std::make_unique<Unit>();
    auto& unit = *parsed;
    unit.m_ShippedStd = shippedStd;
    unit.m_Storage = std::make_unique<Source>();
    unit.m_Source = unit.m_Storage.get();
    unit.m_Source->m_Path = std::string(moduleName) + ".agni";
    unit.m_Source->m_Text = "module " + std::string(moduleName) + "; " + std::string(body);
    const auto k_Tokens = Lex(*unit.m_Source);
    unit.m_Module = Parse(*unit.m_Source, k_Tokens);
    Require(unit.m_Source->m_Diagnostics.empty(), "fixture failed to parse");
    return parsed;
}
inline auto CheckModule(std::string_view body, bool expectError = false, std::string_view moduleName = "test",
                        bool shippedStd = false) -> Program
{
    Program program;
    program.m_Units.push_back(ParseModule(body, moduleName, shippedStd));
    program.m_Order = {0};
    const auto& unit = *program.m_Units[0];
    ClearThreadBail();
    Check(program, false);
    const bool k_Stopped = !unit.m_Source->m_Diagnostics.empty();
    ClearThreadBail();
    Require(k_Stopped == expectError && unit.m_Source->m_Diagnostics.size() == (expectError ? 1u : 0u),
            "unexpected diagnostic count");
    return program;
}

inline auto Returned(const Program& program) -> const Expr&
{
    return *program.m_Units[0]->m_Module.m_Functions.at(0).m_Body->m_Statements.at(0)->m_Expr;
}

} // namespace Testing

} // namespace Agni
