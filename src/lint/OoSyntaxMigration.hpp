#pragma once

#include <string>
#include <vector>

#include "source/Span.hpp"

namespace Agni
{

struct Program;
struct Unit;

struct MigrationEdit
{
    Span m_Span;
    std::string m_Replacement;
    std::string m_Rule;
    std::string m_OriginalSha256;
};

struct MigrationException
{
    Span m_Span;
    std::string m_Rule;
    std::string m_Reason;
};

struct OoSyntaxMigrationResult
{
    std::vector<MigrationEdit> m_Edits;
    std::vector<MigrationException> m_Exceptions;
    std::string m_Error;
};

[[nodiscard]]
auto CollectOoSyntaxMigrationResult(const Program& program, const Unit& unit) -> OoSyntaxMigrationResult;

[[nodiscard]]
auto CollectOoSyntaxMigrationEdits(const Program& program, const Unit& unit) -> std::vector<MigrationEdit>;

} // namespace Agni
