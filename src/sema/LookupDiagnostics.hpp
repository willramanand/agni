#pragma once

#include <string>
#include <string_view>

#include "model/Type.hpp"
#include "source/Span.hpp"

namespace Agni
{

struct Source;
struct Program;
struct Unit;
struct Expr;
struct Diagnostic;
namespace DiagnosticRules
{
struct Rule;
}

auto MissingName(const Source& source, DiagnosticRules::Rule rule, const std::string& name, Span span,
                 std::string message, std::string operation) -> Diagnostic;
auto GenericNameSpan(const Source& source, const std::string& path, const TypeArguments& args, Span fallback) -> Span;
auto GenericPath(const Expr& expression) -> std::string;
auto GenericNameSpan(const Source& source, const Expr& expression) -> Span;
auto StringImportName(std::string_view name) -> bool;

enum class MissingLookup
{
    Type,
    NullaryGenericCall,
    Function
};
void FailLookup(Program& program, const Unit& unit, const std::string& name, Span span, MissingLookup lookup,
                const std::string& written = {});

} // namespace Agni
