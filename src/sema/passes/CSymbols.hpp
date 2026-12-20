#pragma once

#include <cstddef>
#include <string>
#include <unordered_map>
#include <vector>

#include "sema/passes/DeclarationRecovery.hpp"
#include "source/Span.hpp"

namespace Agni
{

struct BuiltinAnnotation;
struct Function;
struct GlobalDeclaration;
struct Unit;

// Owned by one declaration/signature pass. Registrations retain function
// indices because specialization can grow the module's function vector.
// Compare imports in registration order once every signature is resolved.
class CSymbolTable
{
public:
    static auto LinkName(const std::vector<BuiltinAnnotation>& annotations, const std::string& name) -> std::string;
    [[nodiscard]]
    static auto CheckLocalAbi(Unit& unit, const Function& function) -> SemaBailKind;
    [[nodiscard]]
    static auto CheckGenericExport(Unit& unit, const Function& function) -> SemaBailKind;
    [[nodiscard]]
    auto RegisterFunction(Unit& unit, const Function& function) -> SemaBailKind;
    [[nodiscard]]
    auto RegisterHydratedFunction(Unit& unit, size_t index) -> SemaBailKind;
    [[nodiscard]]
    auto RegisterGlobal(Unit& unit, const GlobalDeclaration& global) -> SemaBailKind;
    [[nodiscard]]
    auto CheckSignatures() const -> SemaBailKind;

private:
    struct Symbol
    {
        std::string m_Module;
        Unit* m_Unit = nullptr;
        size_t m_Function = 0;
    };
    struct Twin
    {
        Unit* m_Unit;
        size_t m_Function;
        Symbol m_First;
    };
    [[nodiscard]]
    auto Register(Unit& unit, const std::string& name, Span span, bool plain, const std::string& what, bool imported,
                  size_t function, const std::vector<BuiltinAnnotation>& annotations) -> SemaBailKind;

    std::unordered_map<std::string, Symbol> m_Symbols;
    std::vector<Twin> m_Twins;
};

} // namespace Agni
