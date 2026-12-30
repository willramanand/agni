#include "lint/OoSyntaxMigration.hpp"

#include "DiagnosticRender.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/LanguageMode.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"
#include "syntax/Lexer.hpp"
#include "syntax/Parser.hpp"
#include "syntax/Token.hpp"

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

namespace Agni
{
namespace
{

auto IsHorizontalSpace(char c) -> bool
{
    return c == ' ' || c == '\t';
}

auto IsClosingAngle(std::string_view text) -> bool
{
    return text == ">" || text == ">>" || text == ">>>";
}

auto IsSimdAliasName(std::string_view name) -> bool
{
    if (name.size() < 4)
    {
        return false;
    }
    size_t i = 0;
    if (name[i] == 'b' && i + 1 < name.size() && name[i + 1] == 'f')
    {
        i = 2;
    }
    else if (name[i] == 'f' || name[i] == 'i' || name[i] == 'u')
    {
        i = 1;
    }
    else
    {
        return false;
    }
    const size_t k_WidthStart = i;
    while (i < name.size() && std::isdigit(static_cast<unsigned char>(name[i])))
    {
        ++i;
    }
    if (i == k_WidthStart || i >= name.size() || name[i] != 'x')
    {
        return false;
    }
    ++i;
    const size_t k_LaneStart = i;
    while (i < name.size() && std::isdigit(static_cast<unsigned char>(name[i])))
    {
        ++i;
    }
    return i > k_LaneStart && i == name.size();
}

auto IsBuiltinTypeName(std::string_view name) -> bool
{
    static constexpr std::string_view k_Builtins[] = {
        "bool",     "char",   "i8",      "i16",        "i32",         "i64",     "i128",     "isize",
        "u8",       "u16",    "u32",     "u64",        "u128",        "usize",   "f16",      "bf16",
        "f32",      "f64",    "c_char",  "c_schar",    "c_uchar",     "c_short", "c_ushort", "c_int",
        "c_uint",   "c_long", "c_ulong", "c_longlong", "c_ulonglong", "c_float", "c_double", "Slice",
        "SliceMut", "Option", "Result",  "Simd",       "Self",
    };
    for (const auto k_Item : k_Builtins)
    {
        if (name == k_Item)
        {
            return true;
        }
    }
    return IsSimdAliasName(name);
}

auto HasSelfParameter(const std::vector<Parameter>& params) -> bool
{
    return !params.empty() && params[0].m_Name == "self";
}

auto IsTopLevelTypeDecl(const Unit& unit, std::string_view name) -> bool
{
    if (name.empty())
    {
        return false;
    }
    for (const auto& s : unit.m_Module.m_Structures)
    {
        if (!s.m_Poisoned && !s.m_Closure && !s.m_Tuple && s.m_Name == name)
        {
            return true;
        }
    }
    for (const auto& e : unit.m_Module.m_Enumerations)
    {
        if (!e.m_Poisoned && e.m_Name == name)
        {
            return true;
        }
    }
    for (const auto& a : unit.m_Module.m_Aliases)
    {
        if (!a.m_Poisoned && a.m_Name == name)
        {
            return true;
        }
    }
    for (const auto& iface : unit.m_Module.m_Interfaces)
    {
        if (!iface.m_Poisoned && iface.m_Name == name)
        {
            return true;
        }
    }
    if (const auto k_It = unit.m_ImportedSymbols.find(std::string(name)); k_It != unit.m_ImportedSymbols.end())
    {
        using Kind = Unit::ImportedSymbol::Kind;
        switch (k_It->second.m_Kind)
        {
        case Kind::Structure:
        case Kind::Enumeration:
        case Kind::Alias:
        case Kind::Interface:
            return true;
        case Kind::Function:
        case Kind::Constant:
        case Kind::Static:
            return false;
        }
    }
    return unit.m_BuiltinTypes.contains(std::string(name));
}

auto IsModuleExportedType(const Program& program, const Unit& unit, std::string_view modAlias,
                          std::string_view typeName) -> bool
{
    size_t targetUnitIdx = SIZE_MAX;
    if (const auto k_It = unit.m_Imports.find(std::string(modAlias)); k_It != unit.m_Imports.end())
    {
        targetUnitIdx = k_It->second;
    }
    else if (const auto k_Pit = unit.m_ImportPaths.find(std::string(modAlias)); k_Pit != unit.m_ImportPaths.end())
    {
        targetUnitIdx = k_Pit->second;
    }
    if (targetUnitIdx >= program.m_Units.size() || !program.m_Units[targetUnitIdx])
    {
        return false;
    }
    const Unit& targetUnit = *program.m_Units[targetUnitIdx];
    return IsTopLevelTypeDecl(targetUnit, typeName);
}

auto IsImportedModuleAlias(const Unit& unit, std::string_view name) -> bool
{
    return unit.m_Imports.contains(std::string(name)) || unit.m_ImportPaths.contains(std::string(name));
}

auto IsQualifiedModuleTypePath(const Program& program, const Unit& unit, const std::vector<std::string>& modSegments,
                               std::string_view typeName) -> bool
{
    if (modSegments.empty() || typeName.empty())
    {
        return false;
    }
    std::string joined;
    for (size_t i = 0; i < modSegments.size(); ++i)
    {
        if (i > 0)
        {
            joined += "::";
        }
        joined += modSegments[i];
    }
    if (IsModuleExportedType(program, unit, joined, typeName))
    {
        return true;
    }
    std::string dotted;
    for (size_t i = 0; i < modSegments.size(); ++i)
    {
        if (i > 0)
        {
            dotted += '.';
        }
        dotted += modSegments[i];
    }
    if (IsModuleExportedType(program, unit, dotted, typeName))
    {
        return true;
    }
    if (modSegments.size() == 1 && IsImportedModuleAlias(unit, modSegments[0]))
    {
        return IsModuleExportedType(program, unit, modSegments[0], typeName);
    }
    if (const auto k_It = unit.m_SymbolPaths.find(joined + "::" + std::string(typeName));
        k_It != unit.m_SymbolPaths.end())
    {
        using Kind = Unit::ImportedSymbol::Kind;
        switch (k_It->second.m_Kind)
        {
        case Kind::Structure:
        case Kind::Enumeration:
        case Kind::Alias:
        case Kind::Interface:
            return true;
        case Kind::Function:
        case Kind::Constant:
        case Kind::Static:
            return false;
        }
    }
    return false;
}

auto NormalizeModuleKey(std::string_view path) -> std::string
{
    std::string out;
    out.reserve(path.size());
    for (size_t i = 0; i < path.size(); ++i)
    {
        if (path[i] == ':' && i + 1 < path.size() && path[i + 1] == ':')
        {
            out.push_back('.');
            ++i;
        }
        else
        {
            out.push_back(path[i]);
        }
    }
    return out;
}

struct SpanKey
{
    size_t m_Start = 0;
    size_t m_End = 0;

    auto operator<(const SpanKey& other) const -> bool
    {
        return std::tie(m_Start, m_End) < std::tie(other.m_Start, other.m_End);
    }
};

auto MakeSpanKey(Span span) -> SpanKey
{
    return {span.m_Start, span.m_End};
}

class OoSyntaxMigrator
{
public:
    OoSyntaxMigrator(const Program& program, const Unit& unit, const Module* rawModule, std::vector<Token> tokens,
                     std::string fileSha)
        : m_Program(program), m_Unit(unit), m_RawModule(rawModule), m_Text(unit.m_Source->m_Text),
          m_Tokens(std::move(tokens)), m_FileSha(std::move(fileSha))
    {
        for (const auto& g : unit.m_Module.m_Globals)
        {
            if (!g.m_Name.empty())
            {
                m_GlobalValues.insert(g.m_Name);
            }
        }
        for (const auto& c : unit.m_Module.m_Constants)
        {
            if (!c.m_Name.empty() && c.m_Name.find('.') == std::string::npos && !c.m_Name.starts_with('$'))
            {
                m_GlobalValues.insert(c.m_Name);
            }
        }
        if (m_RawModule)
        {
            for (const auto& s : m_RawModule->m_Structures)
            {
                if (!s.m_Poisoned && !s.m_Closure && !s.m_Tuple && !s.m_Name.empty())
                {
                    m_RawTypeDecls.insert(s.m_Name);
                }
            }
            for (const auto& e : m_RawModule->m_Enumerations)
            {
                if (!e.m_Poisoned && !e.m_Name.empty())
                {
                    m_RawTypeDecls.insert(e.m_Name);
                }
            }
            for (const auto& a : m_RawModule->m_Aliases)
            {
                if (!a.m_Poisoned && !a.m_Name.empty())
                {
                    m_RawTypeDecls.insert(a.m_Name);
                }
            }
            for (const auto& iface : m_RawModule->m_Interfaces)
            {
                if (!iface.m_Poisoned && !iface.m_Name.empty())
                {
                    m_RawTypeDecls.insert(iface.m_Name);
                    m_RawInterfaceDecls.insert(iface.m_Name);
                }
            }
            for (const auto& g : m_RawModule->m_Globals)
            {
                if (!g.m_Name.empty())
                {
                    m_RawGlobalValues.insert(g.m_Name);
                }
            }
            for (const auto& c : m_RawModule->m_Constants)
            {
                if (!c.m_Name.empty() && c.m_Name.find('.') == std::string::npos && !c.m_Name.starts_with('$'))
                {
                    m_RawGlobalValues.insert(c.m_Name);
                }
            }
            // Resolve `m_RawModule->m_Imports` against `m_Program.m_Units` so types
            // imported for inactive `@target`/`@build::feature` branches resolve.
            std::map<std::string, size_t> unitsByNormName;
            for (size_t i = 0; i < m_Program.m_Units.size(); ++i)
            {
                const auto& uPtr = m_Program.m_Units[i];
                if (!uPtr || uPtr->m_Module.m_Name.empty())
                {
                    continue;
                }
                unitsByNormName.emplace(NormalizeModuleKey(uPtr->m_Module.m_Name), i);
            }
            const std::string k_SelfNorm = NormalizeModuleKey(m_Unit.m_Module.m_Name);
            const size_t k_SelfFirstDot = k_SelfNorm.find('.');
            const std::string_view k_SelfPrefix = k_SelfFirstDot == std::string::npos
                                                      ? std::string_view{}
                                                      : std::string_view(k_SelfNorm).substr(0, k_SelfFirstDot);
            for (size_t i = 0; i < m_Program.m_Units.size(); ++i)
            {
                const auto& uPtr = m_Program.m_Units[i];
                if (!uPtr || uPtr->m_Module.m_Name.empty() || uPtr->m_PackageId != m_Unit.m_PackageId)
                {
                    continue;
                }
                const std::string k_NormName = NormalizeModuleKey(uPtr->m_Module.m_Name);
                const size_t k_FirstDot = k_NormName.find('.');
                if (k_FirstDot == std::string::npos)
                {
                    continue;
                }
                const std::string_view k_Prefix(k_NormName.data(), k_FirstDot);
                const bool k_IsPackagePrefix = (!m_Unit.m_PackageId.empty() && k_Prefix == m_Unit.m_PackageId) ||
                                               (!k_SelfPrefix.empty() && k_Prefix == k_SelfPrefix);
                if (k_IsPackagePrefix)
                {
                    const std::string k_Stripped = k_NormName.substr(k_FirstDot + 1);
                    if (!k_Stripped.empty())
                    {
                        unitsByNormName.emplace(k_Stripped, i);
                    }
                }
            }
            for (const auto& imp : m_RawModule->m_Imports)
            {
                if (imp.m_Path.empty())
                {
                    continue;
                }
                const std::string k_NormPath = NormalizeModuleKey(imp.m_Path);
                const size_t k_LastDot = k_NormPath.rfind('.');
                const std::string k_Tail =
                    k_LastDot == std::string::npos ? k_NormPath : k_NormPath.substr(k_LastDot + 1);
                const std::string k_BindName = imp.m_Alias.empty() ? k_Tail : imp.m_Alias;

                const auto k_BindUnit = [&](size_t unitIdx)
                {
                    m_RawImportedModules.emplace(k_NormPath, unitIdx);
                    if (!k_BindName.empty())
                    {
                        m_RawImportedModules.emplace(k_BindName, unitIdx);
                    }
                };
                if (const auto k_It = unitsByNormName.find(k_NormPath); k_It != unitsByNormName.end())
                {
                    k_BindUnit(k_It->second);
                    continue;
                }
                if (k_LastDot != std::string::npos)
                {
                    const std::string k_ModKey = k_NormPath.substr(0, k_LastDot);
                    if (const auto k_ModIt = unitsByNormName.find(k_ModKey); k_ModIt != unitsByNormName.end())
                    {
                        const Unit& targetUnit = *m_Program.m_Units[k_ModIt->second];
                        if (IsTopLevelTypeDecl(targetUnit, k_Tail) && !k_BindName.empty())
                        {
                            m_RawTypeDecls.insert(k_BindName);
                            for (const auto& iface : targetUnit.m_Module.m_Interfaces)
                            {
                                if (!iface.m_Poisoned && iface.m_Name == k_Tail)
                                {
                                    m_RawInterfaceDecls.insert(k_BindName);
                                    break;
                                }
                            }
                        }
                    }
                }
            }
        }
    }

    auto Run() -> OoSyntaxMigrationResult
    {
        std::set<SpanKey> activeConformances;
        std::set<SpanKey> activeAssociatedDefs;
        std::set<SpanKey> activeConstants;
        std::set<SpanKey> activeInterfaces;
        std::set<SpanKey> activeStructures;
        std::set<SpanKey> activeEnumerations;
        std::set<SpanKey> activeAliases;
        std::set<SpanKey> activeGlobals;
        std::set<SpanKey> activeFunctions;
        std::set<SpanKey> activeStaticAsserts;

        const auto k_CollectActive = [](const auto& items, std::set<SpanKey>& out)
        {
            for (const auto& item : items)
            {
                if (item.m_Span.m_End > item.m_Span.m_Start)
                {
                    out.insert(MakeSpanKey(item.m_Span));
                }
            }
        };
        k_CollectActive(m_Unit.m_Module.m_Conformances, activeConformances);
        k_CollectActive(m_Unit.m_Module.m_AssociatedDefinitions, activeAssociatedDefs);
        k_CollectActive(m_Unit.m_Module.m_Constants, activeConstants);
        k_CollectActive(m_Unit.m_Module.m_Interfaces, activeInterfaces);
        k_CollectActive(m_Unit.m_Module.m_Structures, activeStructures);
        k_CollectActive(m_Unit.m_Module.m_Enumerations, activeEnumerations);
        k_CollectActive(m_Unit.m_Module.m_Aliases, activeAliases);
        k_CollectActive(m_Unit.m_Module.m_Globals, activeGlobals);
        k_CollectActive(m_Unit.m_Module.m_Functions, activeFunctions);
        k_CollectActive(m_Unit.m_Module.m_StaticAsserts, activeStaticAsserts);

        m_RawMode = false;
        MigrateConformances(m_Unit.m_Module, nullptr);
        MigrateAssociatedDefs(m_Unit.m_Module, nullptr);
        MigrateAssociatedConsts(m_Unit.m_Module, nullptr);
        MigrateInterfaces(m_Unit.m_Module, nullptr);
        MigrateStructAndEnumTypes(m_Unit.m_Module, nullptr, nullptr);
        MigrateAliases(m_Unit.m_Module, nullptr);
        MigrateGlobals(m_Unit.m_Module, nullptr);
        MigrateConstants(m_Unit.m_Module, nullptr);
        MigrateFunctions(m_Unit.m_Module, nullptr);
        MigrateStaticAsserts(m_Unit.m_Module, nullptr);

        if (m_RawModule)
        {
            m_RawMode = true;
            MigrateConformances(*m_RawModule, &activeConformances);
            MigrateAssociatedDefs(*m_RawModule, &activeAssociatedDefs);
            MigrateAssociatedConsts(*m_RawModule, &activeConstants);
            MigrateInterfaces(*m_RawModule, &activeInterfaces);
            MigrateStructAndEnumTypes(*m_RawModule, &activeStructures, &activeEnumerations);
            MigrateAliases(*m_RawModule, &activeAliases);
            MigrateGlobals(*m_RawModule, &activeGlobals);
            MigrateConstants(*m_RawModule, &activeConstants);
            MigrateFunctions(*m_RawModule, &activeFunctions);
            MigrateStaticAsserts(*m_RawModule, &activeStaticAsserts);
            m_RawMode = false;
        }
        return Finalize();
    }

private:
    const Program& m_Program;
    const Unit& m_Unit;
    const Module* m_RawModule = nullptr;
    const std::string& m_Text;
    std::vector<Token> m_Tokens;
    std::string m_FileSha;
    std::set<std::string> m_GlobalValues;
    std::set<std::string> m_RawTypeDecls;
    std::set<std::string> m_RawInterfaceDecls;
    std::set<std::string> m_RawGlobalValues;
    std::map<std::string, size_t> m_RawImportedModules;
    bool m_RawMode = false;
    bool m_EmitOnlyInInactive = false;
    std::vector<MigrationEdit> m_Edits;
    std::vector<MigrationException> m_Exceptions;
    std::set<std::string> m_ActiveTypeParams;
    std::vector<std::set<std::string>> m_ValueScopes;

    [[nodiscard]]
    auto IsInInactiveSpan(Span span) const -> bool
    {
        for (const auto& inactive : m_Unit.m_InactiveSpans)
        {
            if (inactive.m_End > inactive.m_Start && inactive.m_Start <= span.m_Start && span.m_End <= inactive.m_End)
            {
                return true;
            }
        }
        return false;
    }

    [[nodiscard]]
    auto HasInactiveSubspan(Span span) const -> bool
    {
        for (const auto& inactive : m_Unit.m_InactiveSpans)
        {
            if (inactive.m_End > inactive.m_Start && inactive.m_Start >= span.m_Start && inactive.m_End <= span.m_End)
            {
                return true;
            }
        }
        return false;
    }

    [[nodiscard]]
    auto IsKnownInterfaceSegment(std::string_view name) const -> bool
    {
        if (name.empty())
        {
            return false;
        }
        for (const auto& iface : m_Unit.m_Module.m_Interfaces)
        {
            if (!iface.m_Poisoned && iface.m_Name == name)
            {
                return true;
            }
        }
        if (const auto k_It = m_Unit.m_ImportedSymbols.find(std::string(name)); k_It != m_Unit.m_ImportedSymbols.end())
        {
            if (k_It->second.m_Kind == Unit::ImportedSymbol::Kind::Interface)
            {
                return true;
            }
        }
        return m_RawMode && m_RawInterfaceDecls.contains(std::string(name));
    }

    [[nodiscard]]
    auto IsRawQualifiedModuleType(const std::vector<std::string>& modSegments, std::string_view typeName) const -> bool
    {
        if (!m_RawMode || modSegments.empty() || typeName.empty())
        {
            return false;
        }
        std::string dotted;
        for (size_t i = 0; i < modSegments.size(); ++i)
        {
            if (i > 0)
            {
                dotted += '.';
            }
            dotted += modSegments[i];
        }
        if (const auto k_It = m_RawImportedModules.find(dotted); k_It != m_RawImportedModules.end())
        {
            if (k_It->second < m_Program.m_Units.size() && m_Program.m_Units[k_It->second])
            {
                return IsTopLevelTypeDecl(*m_Program.m_Units[k_It->second], typeName);
            }
        }
        if (modSegments.size() == 1)
        {
            if (const auto k_It = m_RawImportedModules.find(modSegments[0]); k_It != m_RawImportedModules.end())
            {
                if (k_It->second < m_Program.m_Units.size() && m_Program.m_Units[k_It->second])
                {
                    return IsTopLevelTypeDecl(*m_Program.m_Units[k_It->second], typeName);
                }
            }
        }
        return false;
    }

    [[nodiscard]]
    auto HasValueBinding(std::string_view name) const -> bool
    {
        if (name == "self")
        {
            return true;
        }
        for (auto it = m_ValueScopes.rbegin(); it != m_ValueScopes.rend(); ++it)
        {
            if (it->contains(std::string(name)))
            {
                return true;
            }
        }
        if (m_GlobalValues.contains(std::string(name)))
        {
            return true;
        }
        return m_RawMode && m_RawGlobalValues.contains(std::string(name));
    }

    auto PushScope() -> void
    {
        m_ValueScopes.emplace_back();
    }

    auto PopScope() -> void
    {
        if (!m_ValueScopes.empty())
        {
            m_ValueScopes.pop_back();
        }
    }

    auto BindLocal(const std::string& name) -> void
    {
        if (!name.empty() && !name.starts_with('$') && !m_ValueScopes.empty())
        {
            m_ValueScopes.back().insert(name);
        }
    }

    [[nodiscard]]
    auto IsResolvedTypeHead(std::string_view name) const -> bool
    {
        if (name.empty() || HasValueBinding(name))
        {
            return false;
        }
        if (m_ActiveTypeParams.contains(std::string(name)))
        {
            return true;
        }
        if (IsBuiltinTypeName(name))
        {
            return true;
        }
        if (IsTopLevelTypeDecl(m_Unit, name))
        {
            return true;
        }
        return m_RawMode && m_RawTypeDecls.contains(std::string(name));
    }

    auto AddEdit(Span span, std::string replacement, std::string rule) -> void
    {
        if (m_EmitOnlyInInactive && !IsInInactiveSpan(span))
        {
            return;
        }
        if (span.m_Start > span.m_End || span.m_End > m_Text.size())
        {
            return;
        }
        if (span.m_Start < span.m_End && m_Text.substr(span.m_Start, span.m_End - span.m_Start) == replacement)
        {
            return;
        }
        m_Edits.push_back({span, std::move(replacement), std::move(rule), m_FileSha});
    }

    auto AddException(Span span, std::string rule, std::string reason) -> void
    {
        if (m_EmitOnlyInInactive && !IsInInactiveSpan(span))
        {
            return;
        }
        m_Exceptions.push_back({span, std::move(rule), std::move(reason)});
    }

    [[nodiscard]]
    auto FirstTokenAtOrAfter(size_t byteOffset) const -> size_t
    {
        const auto k_It = std::lower_bound(m_Tokens.begin(), m_Tokens.end(), byteOffset,
                                           [](const Token& tok, size_t off)
                                           {
                                               return tok.m_Span.m_Start < off;
                                           });
        return static_cast<size_t>(k_It - m_Tokens.begin());
    }

    [[nodiscard]]
    auto TokenEndingAt(size_t byteOffset) const -> std::optional<size_t>
    {
        const auto k_It = std::lower_bound(m_Tokens.begin(), m_Tokens.end(), byteOffset,
                                           [](const Token& tok, size_t off)
                                           {
                                               return tok.m_Span.m_End < off;
                                           });
        if (k_It != m_Tokens.end() && k_It->m_Span.m_End == byteOffset)
        {
            return static_cast<size_t>(k_It - m_Tokens.begin());
        }
        return std::nullopt;
    }

    [[nodiscard]]
    auto TokenRangeForSpan(Span span) const -> std::pair<size_t, size_t>
    {
        const size_t k_Start = FirstTokenAtOrAfter(span.m_Start);
        size_t end = k_Start;
        while (end < m_Tokens.size() && m_Tokens[end].m_Kind != Token::Kind::End &&
               m_Tokens[end].m_Span.m_End <= span.m_End)
        {
            ++end;
        }
        return {k_Start, end};
    }

    [[nodiscard]]
    auto FindMatchingClose(size_t openIdx, size_t limit, std::string_view openTok, std::string_view closeTok) const
        -> std::optional<size_t>
    {
        int depth = 0;
        for (size_t i = openIdx; i < limit && i < m_Tokens.size(); ++i)
        {
            if (m_Tokens[i].m_Kind == Token::Kind::End)
            {
                break;
            }
            const auto& txt = m_Tokens[i].m_Text;
            if (txt == openTok)
            {
                ++depth;
            }
            else if (txt == closeTok)
            {
                --depth;
                if (depth == 0)
                {
                    return i;
                }
            }
        }
        return std::nullopt;
    }

    [[nodiscard]]
    auto AdvanceAngleGroup(size_t startIdx, size_t limit) const -> std::optional<size_t>
    {
        if (startIdx >= limit || startIdx >= m_Tokens.size() || m_Tokens[startIdx].m_Text != "<")
        {
            return std::nullopt;
        }
        int depth = 0;
        for (size_t i = startIdx; i < limit && i < m_Tokens.size(); ++i)
        {
            const auto& tok = m_Tokens[i];
            if (tok.m_Kind == Token::Kind::End)
            {
                return std::nullopt;
            }
            if (tok.m_Text == "<")
            {
                ++depth;
            }
            else if (IsClosingAngle(tok.m_Text))
            {
                const int k_CloseCount = static_cast<int>(tok.m_Text.size());
                depth -= k_CloseCount;
                if (depth <= 0)
                {
                    return i + 1;
                }
            }
        }
        return std::nullopt;
    }

    auto RewriteDotsInTypeRange(size_t startIdx, size_t endIdx, std::string_view rule) -> void
    {
        int parenDepth = 0;
        int bracketDepth = 0;
        int bracketExprDepth = -1;
        for (size_t i = startIdx; i < endIdx && i < m_Tokens.size(); ++i)
        {
            const auto& tok = m_Tokens[i];
            if (tok.m_Kind == Token::Kind::End)
            {
                break;
            }
            if (tok.m_Text == "(")
            {
                ++parenDepth;
                continue;
            }
            if (tok.m_Text == ")")
            {
                if (parenDepth > 0)
                {
                    --parenDepth;
                }
                continue;
            }
            if (tok.m_Text == "[")
            {
                ++bracketDepth;
                continue;
            }
            if (tok.m_Text == "]")
            {
                if (bracketExprDepth == bracketDepth)
                {
                    bracketExprDepth = -1;
                }
                if (bracketDepth > 0)
                {
                    --bracketDepth;
                }
                continue;
            }
            if (bracketDepth > 0 && tok.m_Text == ";")
            {
                bracketExprDepth = bracketDepth;
                continue;
            }
            if (bracketExprDepth >= 0 && bracketDepth >= bracketExprDepth)
            {
                continue;
            }
            if (tok.m_Text == "." && i + 1 < endIdx && m_Tokens[i + 1].m_Text == "{")
            {
                if (const auto k_CloseBrace = FindMatchingClose(i + 1, endIdx, "{", "}"))
                {
                    i = *k_CloseBrace;
                    continue;
                }
            }
            if (tok.m_Text == "." && i > startIdx && i + 1 < endIdx)
            {
                const auto& prev = m_Tokens[i - 1];
                const auto& next = m_Tokens[i + 1];
                const bool k_ValidPrev = prev.m_Kind == Token::Kind::Word || IsClosingAngle(prev.m_Text);
                const bool k_ValidNext = next.m_Kind == Token::Kind::Word;
                if (k_ValidPrev && k_ValidNext)
                {
                    AddEdit(tok.m_Span, "::", std::string(rule));
                }
            }
        }
        (void)parenDepth;
    }

    auto RewriteGenericAngleGroups(size_t startIdx, size_t endIdx) -> void
    {
        int parenDepth = 0;
        for (size_t i = startIdx; i < endIdx && i < m_Tokens.size(); ++i)
        {
            const auto& tok = m_Tokens[i];
            if (tok.m_Kind == Token::Kind::End)
            {
                break;
            }
            if (tok.m_Text == "(" || tok.m_Text == "[" || tok.m_Text == "{")
            {
                ++parenDepth;
                continue;
            }
            if (tok.m_Text == ")" || tok.m_Text == "]" || tok.m_Text == "}")
            {
                if (parenDepth > 0)
                {
                    --parenDepth;
                }
                continue;
            }
            if (parenDepth == 0 && tok.m_Text == "<")
            {
                if (const auto k_After = AdvanceAngleGroup(i, endIdx))
                {
                    RewriteDotsInTypeRange(i + 1, *k_After - 1, "oo-syntax.type-projection");
                    i = *k_After - 1;
                }
            }
        }
    }

    [[nodiscard]]
    auto FindKeyword(size_t startIdx, size_t endIdx, std::string_view keyword) const -> std::optional<size_t>
    {
        int depth = 0;
        for (size_t i = startIdx; i < endIdx && i < m_Tokens.size(); ++i)
        {
            const auto& tok = m_Tokens[i];
            if (tok.m_Kind == Token::Kind::End)
            {
                break;
            }
            if (tok.m_Text == "(" || tok.m_Text == "[" || tok.m_Text == "{")
            {
                ++depth;
                continue;
            }
            if (tok.m_Text == ")" || tok.m_Text == "]" || tok.m_Text == "}")
            {
                if (depth > 0)
                {
                    --depth;
                }
                continue;
            }
            if (depth == 0 && tok.m_Kind == Token::Kind::Word && tok.m_Text == keyword)
            {
                return i;
            }
        }
        return std::nullopt;
    }

    [[nodiscard]]
    auto FindFnKeyword(size_t startIdx, size_t endIdx) const -> std::optional<size_t>
    {
        return FindKeyword(startIdx, endIdx, "fn");
    }

    [[nodiscard]]
    auto FindDeclHeaderEnd(size_t startIdx, size_t endIdx, bool stopAtColon, bool stopAtEq, bool stopAtImpl) const
        -> size_t
    {
        int angleDepth = 0;
        int parenDepth = 0;
        for (size_t i = startIdx; i < endIdx && i < m_Tokens.size(); ++i)
        {
            const auto& tok = m_Tokens[i];
            if (tok.m_Kind == Token::Kind::End)
            {
                return i;
            }
            if (parenDepth == 0 && tok.m_Text == "<")
            {
                ++angleDepth;
                continue;
            }
            if (parenDepth == 0 && IsClosingAngle(tok.m_Text))
            {
                angleDepth = std::max(0, angleDepth - static_cast<int>(tok.m_Text.size()));
                continue;
            }
            if (tok.m_Text == "(" || tok.m_Text == "[")
            {
                ++parenDepth;
                continue;
            }
            if (tok.m_Text == ")" || tok.m_Text == "]")
            {
                if (parenDepth > 0)
                {
                    --parenDepth;
                }
                continue;
            }
            if (angleDepth == 0 && parenDepth == 0)
            {
                if (tok.m_Text == "{" || tok.m_Text == ";" || (stopAtColon && tok.m_Text == ":") ||
                    (stopAtEq && tok.m_Text == "=") ||
                    (stopAtImpl && tok.m_Kind == Token::Kind::Word && tok.m_Text == "impl"))
                {
                    return i;
                }
            }
        }
        return endIdx;
    }

    [[nodiscard]]
    auto ComputeSelfParamRemovalSpan(size_t openParenIdx, size_t closeParenIdx) const -> std::optional<Span>
    {
        if (openParenIdx + 1 >= closeParenIdx)
        {
            return std::nullopt;
        }
        const size_t k_FirstIdx = openParenIdx + 1;
        int depth = 0;
        int angleDepth = 0;
        std::optional<size_t> commaIdx;
        for (size_t i = k_FirstIdx; i < closeParenIdx; ++i)
        {
            const auto& tok = m_Tokens[i];
            if (tok.m_Text == "(" || tok.m_Text == "[" || tok.m_Text == "{")
            {
                ++depth;
            }
            else if (tok.m_Text == ")" || tok.m_Text == "]" || tok.m_Text == "}")
            {
                if (depth > 0)
                {
                    --depth;
                }
            }
            else if (depth == 0 && tok.m_Text == "<")
            {
                ++angleDepth;
            }
            else if (depth == 0 && IsClosingAngle(tok.m_Text))
            {
                angleDepth = std::max(0, angleDepth - static_cast<int>(tok.m_Text.size()));
            }
            else if (depth == 0 && angleDepth == 0 && tok.m_Text == ",")
            {
                commaIdx = i;
                break;
            }
        }
        const size_t k_RmStart = m_Tokens[k_FirstIdx].m_Span.m_Start;
        if (commaIdx)
        {
            size_t rmEnd = m_Tokens[*commaIdx].m_Span.m_End;
            while (rmEnd < m_Text.size() && IsHorizontalSpace(m_Text[rmEnd]))
            {
                ++rmEnd;
            }
            return Span{k_RmStart, rmEnd};
        }
        return Span{k_RmStart, m_Tokens[closeParenIdx].m_Span.m_Start};
    }

    auto MigrateFunctionSignatureParamsAndResult(size_t openParenIdx, size_t closeParenIdx, size_t limitIdx,
                                                 bool hasSelfParam) -> void
    {
        // Rewrite type projections in parameter types (skipping self param if stripped).
        size_t i = openParenIdx + 1;
        int depth = 0;
        int angleDepth = 0;
        size_t paramIndex = 0;
        size_t paramStart = i;
        const auto k_ProcessParam = [&](size_t pStart, size_t pEnd)
        {
            if (hasSelfParam && paramIndex == 0)
            {
                ++paramIndex;
                return;
            }
            int pDepth = 0;
            int pAngle = 0;
            for (size_t k = pStart; k < pEnd; ++k)
            {
                const auto& tok = m_Tokens[k];
                if (tok.m_Text == "(" || tok.m_Text == "[" || tok.m_Text == "{")
                {
                    ++pDepth;
                }
                else if (tok.m_Text == ")" || tok.m_Text == "]" || tok.m_Text == "}")
                {
                    if (pDepth > 0)
                    {
                        --pDepth;
                    }
                }
                else if (pDepth == 0 && tok.m_Text == "<")
                {
                    ++pAngle;
                }
                else if (pDepth == 0 && IsClosingAngle(tok.m_Text))
                {
                    pAngle = std::max(0, pAngle - static_cast<int>(tok.m_Text.size()));
                }
                else if (pDepth == 0 && pAngle == 0 && tok.m_Text == ":")
                {
                    RewriteDotsInTypeRange(k + 1, pEnd, "oo-syntax.type-projection");
                    break;
                }
            }
            ++paramIndex;
        };
        while (i < closeParenIdx)
        {
            const auto& tok = m_Tokens[i];
            if (tok.m_Text == "(" || tok.m_Text == "[" || tok.m_Text == "{")
            {
                ++depth;
            }
            else if (tok.m_Text == ")" || tok.m_Text == "]" || tok.m_Text == "}")
            {
                if (depth > 0)
                {
                    --depth;
                }
            }
            else if (depth == 0 && tok.m_Text == "<")
            {
                ++angleDepth;
            }
            else if (depth == 0 && IsClosingAngle(tok.m_Text))
            {
                angleDepth = std::max(0, angleDepth - static_cast<int>(tok.m_Text.size()));
            }
            else if (depth == 0 && angleDepth == 0 && tok.m_Text == ",")
            {
                k_ProcessParam(paramStart, i);
                paramStart = i + 1;
            }
            ++i;
        }
        if (paramStart < closeParenIdx)
        {
            k_ProcessParam(paramStart, closeParenIdx);
        }

        // Rewrite type projections in return type (after `):` up to `{`, `=>`, `;`, `from`, `fails`).
        if (closeParenIdx + 1 < limitIdx && m_Tokens[closeParenIdx + 1].m_Text == ":")
        {
            const size_t k_RetStart = closeParenIdx + 2;
            size_t retEnd = k_RetStart;
            int rDepth = 0;
            int rAngle = 0;
            while (retEnd < limitIdx && retEnd < m_Tokens.size())
            {
                const auto& tok = m_Tokens[retEnd];
                if (tok.m_Kind == Token::Kind::End)
                {
                    break;
                }
                if (rDepth == 0 && rAngle == 0 &&
                    (tok.m_Text == "{" || tok.m_Text == "=>" || tok.m_Text == ";" || tok.m_Text == "from"))
                {
                    break;
                }
                if (tok.m_Text == "(" || tok.m_Text == "[" || tok.m_Text == "{")
                {
                    ++rDepth;
                }
                else if (tok.m_Text == ")" || tok.m_Text == "]" || tok.m_Text == "}")
                {
                    if (rDepth > 0)
                    {
                        --rDepth;
                    }
                }
                else if (rDepth == 0 && tok.m_Text == "<")
                {
                    ++rAngle;
                }
                else if (rDepth == 0 && IsClosingAngle(tok.m_Text))
                {
                    rAngle = std::max(0, rAngle - static_cast<int>(tok.m_Text.size()));
                }
                ++retEnd;
            }
            RewriteDotsInTypeRange(k_RetStart, retEnd, "oo-syntax.type-projection");
        }
    }

    auto MigrateReceiverAndHeader(const Function& f, size_t fnIdx, size_t openParenIdx, size_t closeParenIdx) -> bool
    {
        const bool k_IsMember =
            f.m_MethodType.HasValue() ||
            (m_RawMode && (f.m_ReceiverPath.HasValue() ||
                           (f.m_Name.find('.') != std::string::npos && !f.m_Name.starts_with("$drop."))));
        if (!k_IsMember)
        {
            return false;
        }
        const bool k_HasSelf = f.m_Receiver || (m_RawMode && HasSelfParameter(f.m_Parameters));
        const bool k_IsException =
            k_HasSelf && (f.m_ReceiverViewWritten || (!f.m_Parameters.empty() && f.m_Parameters[0].m_Pinning));
        if (k_IsException)
        {
            const std::string k_Rule =
                f.m_ReceiverViewWritten ? "oo-syntax.exception.receiver-view" : "oo-syntax.exception.pin-self";
            const std::string k_Reason = f.m_ReceiverViewWritten ? "preserved explicit field-scoped receiver view"
                                                                 : "preserved `pin self` receiver";
            AddException(f.m_Span, k_Rule, k_Reason);
        }

        // Collect `.` tokens at angle depth 0 between `fn` and `(`.
        std::vector<size_t> headerDots;
        int angleDepth = 0;
        for (size_t i = fnIdx + 1; i < openParenIdx; ++i)
        {
            const auto& tok = m_Tokens[i];
            if (tok.m_Text == "<")
            {
                ++angleDepth;
            }
            else if (IsClosingAngle(tok.m_Text))
            {
                angleDepth = std::max(0, angleDepth - static_cast<int>(tok.m_Text.size()));
            }
            else if (angleDepth == 0 && tok.m_Text == ".")
            {
                headerDots.push_back(i);
            }
        }
        if (f.m_ConformanceQualifier.HasValue())
        {
            if (!headerDots.empty())
            {
                AddEdit(m_Tokens[headerDots[0]].m_Span, "::", "oo-syntax.conformance-qualifier");
            }
            if (!k_HasSelf && headerDots.size() >= 2)
            {
                AddEdit(m_Tokens[headerDots[1]].m_Span, "::", "oo-syntax.associated-fn-decl");
            }
        }
        else if (!k_HasSelf && !headerDots.empty())
        {
            AddEdit(m_Tokens[headerDots.back()].m_Span, "::", "oo-syntax.associated-fn-decl");
        }

        if (k_IsException || !k_HasSelf || f.m_Parameters.empty() || f.m_Parameters[0].m_Name != "self")
        {
            return false;
        }
        const auto k_ClassifySelf = [&](size_t openP, size_t closeP) -> Type::Form
        {
            for (size_t i = openP + 1; i < closeP; ++i)
            {
                if (m_Tokens[i].m_Text == ":")
                {
                    if (i + 1 < closeP && m_Tokens[i + 1].m_Text == "&")
                    {
                        if (i + 2 < closeP && m_Tokens[i + 2].m_Text == "mut")
                        {
                            return Type::Form::MutableReference;
                        }
                        return Type::Form::SharedReference;
                    }
                    return Type::Form::Named;
                }
            }
            return f.m_Parameters[0].m_Type.m_Form;
        };
        const auto k_Form = k_ClassifySelf(openParenIdx, closeParenIdx);
        if (k_Form == Type::Form::SharedReference)
        {
            // Keep `fn`, strip `self: &...`
        }
        else if (k_Form == Type::Form::MutableReference)
        {
            const Span k_Insert{m_Tokens[fnIdx].m_Span.m_Start, m_Tokens[fnIdx].m_Span.m_Start};
            AddEdit(k_Insert, "mut ", "oo-syntax.receiver-mut");
        }
        else
        {
            const Span k_Insert{m_Tokens[fnIdx].m_Span.m_Start, m_Tokens[fnIdx].m_Span.m_Start};
            AddEdit(k_Insert, "move ", "oo-syntax.receiver-move");
        }
        if (const auto k_RmSpan = ComputeSelfParamRemovalSpan(openParenIdx, closeParenIdx))
        {
            AddEdit(*k_RmSpan, "", "oo-syntax.receiver-strip-self");
        }
        return true;
    }

    auto MigrateConformances(const Module& mod, const std::set<SpanKey>* skipSpans) -> void
    {
        for (const auto& decl : mod.m_Conformances)
        {
            if (decl.m_Poisoned || (skipSpans && skipSpans->contains(MakeSpanKey(decl.m_Span))))
            {
                continue;
            }
            const bool k_AttachedStatement =
                !decl.m_Statement &&
                (decl.m_StatementSpan.m_End > decl.m_StatementSpan.m_Start || !decl.m_StatementGenerics.empty() ||
                 (decl.m_Owner && ((decl.m_OwnerEnumeration && *decl.m_Owner < mod.m_Enumerations.size() &&
                                    (decl.m_Span.m_Start < mod.m_Enumerations[*decl.m_Owner].m_Span.m_Start ||
                                     decl.m_Span.m_End > mod.m_Enumerations[*decl.m_Owner].m_Span.m_End)) ||
                                   (!decl.m_OwnerEnumeration && *decl.m_Owner < mod.m_Structures.size() &&
                                    (decl.m_Span.m_Start < mod.m_Structures[*decl.m_Owner].m_Span.m_Start ||
                                     decl.m_Span.m_End > mod.m_Structures[*decl.m_Owner].m_Span.m_End)))));
            if (decl.m_Statement || k_AttachedStatement)
            {
                // Standalone/conditional `T impl I;` stays untouched (including after
                // MarkerDeclarations attaches `m_Owner` and clears `m_Statement`).
                AddException(decl.m_StatementSpan.m_End > decl.m_StatementSpan.m_Start ? decl.m_StatementSpan
                                                                                       : decl.m_Span,
                             "oo-syntax.exception.standalone-conformance",
                             "preserved standalone `T impl I;` conformance statement");
                continue;
            }
            if (!decl.m_Owner)
            {
                continue;
            }
            bool skipImplKeyword = false;
            if (decl.m_OwnerEnumeration)
            {
                if (*decl.m_Owner < mod.m_Enumerations.size() && mod.m_Enumerations[*decl.m_Owner].HasBackingInt())
                {
                    skipImplKeyword = true;
                    AddException(decl.m_Span, "oo-syntax.exception.backed-enum-impl",
                                 "preserved `impl` on backed native enum");
                }
            }
            else
            {
                if (*decl.m_Owner < mod.m_Structures.size() && mod.m_Structures[*decl.m_Owner].m_CEnum)
                {
                    skipImplKeyword = true;
                    AddException(decl.m_Span, "oo-syntax.exception.c-enum-impl", "preserved `impl` on `c enum`");
                }
            }
            // Rewrite type projections in interface args (e.g., `I<T.Item>`).
            const auto [k_IfaceStart, k_IfaceEnd] = TokenRangeForSpan(decl.m_InterfaceSpan);
            RewriteDotsInTypeRange(k_IfaceStart, k_IfaceEnd, "oo-syntax.type-projection");

            if (skipImplKeyword)
            {
                continue;
            }
            const size_t k_DeclTok = FirstTokenAtOrAfter(decl.m_Span.m_Start);
            if (k_DeclTok == 0)
            {
                continue;
            }
            const Token& prevTok = m_Tokens[k_DeclTok - 1];
            if (prevTok.m_Kind == Token::Kind::Word && prevTok.m_Text == "impl")
            {
                size_t start = prevTok.m_Span.m_Start;
                if (k_DeclTok >= 2)
                {
                    const Token& beforeImpl = m_Tokens[k_DeclTok - 2];
                    if (beforeImpl.m_Span.m_End <= start)
                    {
                        bool onlyHorizSpace = true;
                        for (size_t p = beforeImpl.m_Span.m_End; p < start; ++p)
                        {
                            if (!IsHorizontalSpace(m_Text[p]))
                            {
                                onlyHorizSpace = false;
                                break;
                            }
                        }
                        if (onlyHorizSpace)
                        {
                            start = beforeImpl.m_Span.m_End;
                        }
                    }
                }
                AddEdit({start, prevTok.m_Span.m_End}, ":", "oo-syntax.direct-conformance");
            }
        }
    }

    auto MigrateAssociatedDefs(const Module& mod, const std::set<SpanKey>* skipSpans) -> void
    {
        for (const auto& def : mod.m_AssociatedDefinitions)
        {
            if (def.m_Poisoned || (skipSpans && skipSpans->contains(MakeSpanKey(def.m_Span))))
            {
                continue;
            }
            const auto [k_Start, k_End] = TokenRangeForSpan(def.m_Span);
            int angleDepth = 0;
            std::optional<size_t> eqIdx;
            for (size_t i = k_Start; i < k_End; ++i)
            {
                const auto& tok = m_Tokens[i];
                if (tok.m_Text == "<")
                {
                    ++angleDepth;
                }
                else if (IsClosingAngle(tok.m_Text))
                {
                    angleDepth = std::max(0, angleDepth - static_cast<int>(tok.m_Text.size()));
                }
                else if (angleDepth == 0 && tok.m_Text == "=")
                {
                    eqIdx = i;
                    break;
                }
                else if (angleDepth == 0 && tok.m_Text == ".")
                {
                    AddEdit(tok.m_Span, "::", "oo-syntax.associated-type-decl");
                }
            }
            if (eqIdx)
            {
                RewriteDotsInTypeRange(*eqIdx + 1, k_End, "oo-syntax.type-projection");
            }
            const size_t k_DefHeaderEnd = eqIdx ? *eqIdx : k_End;
            const size_t k_DefScanStart = FindKeyword(k_Start, k_DefHeaderEnd, "type").value_or(k_Start);
            RewriteGenericAngleGroups(k_DefScanStart, k_DefHeaderEnd);
        }
    }

    auto MigrateAssociatedConsts(const Module& mod, const std::set<SpanKey>* skipSpans) -> void
    {
        for (const auto& c : mod.m_Constants)
        {
            if (c.m_Poisoned || c.m_Placeholder || c.m_Name.starts_with('$') ||
                (skipSpans && skipSpans->contains(MakeSpanKey(c.m_Span))))
            {
                continue;
            }
            if (c.m_Name.find('.') == std::string::npos)
            {
                continue;
            }
            const auto [k_Start, k_End] = TokenRangeForSpan(c.m_Span);
            int angleDepth = 0;
            size_t headerEnd = k_End;
            for (size_t i = k_Start; i < k_End; ++i)
            {
                const auto& tok = m_Tokens[i];
                if (tok.m_Text == "<")
                {
                    ++angleDepth;
                }
                else if (IsClosingAngle(tok.m_Text))
                {
                    angleDepth = std::max(0, angleDepth - static_cast<int>(tok.m_Text.size()));
                }
                else if (angleDepth == 0 && (tok.m_Text == ":" || tok.m_Text == "="))
                {
                    headerEnd = i;
                    break;
                }
                else if (angleDepth == 0 && tok.m_Text == ".")
                {
                    AddEdit(tok.m_Span, "::", "oo-syntax.associated-const-decl");
                }
            }
            const size_t k_ConstScanStart = FindKeyword(k_Start, headerEnd, "const").value_or(k_Start);
            RewriteGenericAngleGroups(k_ConstScanStart, headerEnd);
        }
    }

    auto MigrateInterfaces(const Module& mod, const std::set<SpanKey>* skipSpans) -> void
    {
        for (const auto& iface : mod.m_Interfaces)
        {
            if (iface.m_Poisoned || iface.m_Placeholder)
            {
                continue;
            }
            const bool k_SkipHeader = skipSpans && skipSpans->contains(MakeSpanKey(iface.m_Span));
            if (k_SkipHeader && !(m_RawMode && HasInactiveSubspan(iface.m_Span)))
            {
                continue;
            }
            const auto k_SavedParams = m_ActiveTypeParams;
            m_ActiveTypeParams.insert("Self");
            for (const auto& gp : iface.m_Generics)
            {
                m_ActiveTypeParams.insert(gp.m_Name);
            }
            if (!k_SkipHeader)
            {
                const auto [k_IStart, k_IEnd] = TokenRangeForSpan(iface.m_Span);
                if (const auto k_KwOpt = FindKeyword(k_IStart, k_IEnd, "interface"))
                {
                    const size_t k_HdrEnd = FindDeclHeaderEnd(*k_KwOpt + 1, k_IEnd, true, false, false);
                    RewriteGenericAngleGroups(*k_KwOpt + 1, k_HdrEnd);
                }
            }
            for (const auto& req : iface.m_Requirements)
            {
                if (req.m_Poisoned || req.m_Placeholder)
                {
                    continue;
                }
                const bool k_ReqInactive = IsInInactiveSpan(req.m_Span);
                const bool k_ReqHasInactiveSub = m_RawMode && req.m_Body && HasInactiveSubspan(req.m_Span);
                if (k_SkipHeader && !k_ReqInactive && !k_ReqHasInactiveSub)
                {
                    continue;
                }
                const auto k_SavedReqParams = m_ActiveTypeParams;
                for (const auto& gp : req.m_Generics)
                {
                    m_ActiveTypeParams.insert(gp.m_Name);
                }
                for (const auto& gp : req.m_OwnerBounds)
                {
                    m_ActiveTypeParams.insert(gp.m_Name);
                }
                if (!k_SkipHeader || k_ReqInactive)
                {
                    const auto [k_Start, k_End] = TokenRangeForSpan(req.m_Span);
                    if (const auto k_FnOpt = FindFnKeyword(k_Start, k_End))
                    {
                        const size_t k_FnIdx = *k_FnOpt;
                        size_t openParenIdx = k_FnIdx + 1;
                        int angleDepth = 0;
                        while (openParenIdx < k_End)
                        {
                            const auto& tok = m_Tokens[openParenIdx];
                            if (tok.m_Text == "<")
                            {
                                ++angleDepth;
                            }
                            else if (IsClosingAngle(tok.m_Text))
                            {
                                angleDepth = std::max(0, angleDepth - static_cast<int>(tok.m_Text.size()));
                            }
                            else if (angleDepth == 0 && tok.m_Text == "(")
                            {
                                break;
                            }
                            ++openParenIdx;
                        }
                        if (openParenIdx < k_End)
                        {
                            if (const auto k_CloseOpt = FindMatchingClose(openParenIdx, k_End, "(", ")"))
                            {
                                const size_t k_CloseIdx = *k_CloseOpt;
                                RewriteGenericAngleGroups(k_FnIdx + 1, openParenIdx);
                                bool strippedSelf = false;
                                if (req.m_WrittenReceiverMode == Function::WrittenReceiverMode::None &&
                                    !req.m_AssociatedSyntax)
                                {
                                    const bool k_HasSelf = HasSelfParameter(req.m_Parameters);
                                    if (!k_HasSelf)
                                    {
                                        if (k_FnIdx + 1 < openParenIdx)
                                        {
                                            const auto& nameTok = m_Tokens[k_FnIdx + 1];
                                            if (nameTok.m_Kind == Token::Kind::Word)
                                            {
                                                AddEdit({nameTok.m_Span.m_Start, nameTok.m_Span.m_Start},
                                                        "Self::", "oo-syntax.interface-associated-req");
                                            }
                                        }
                                    }
                                    else if (req.m_ReceiverViewWritten || req.m_Parameters[0].m_Pinning)
                                    {
                                        AddException(
                                            req.m_Span,
                                            req.m_ReceiverViewWritten ? "oo-syntax.exception.receiver-view"
                                                                      : "oo-syntax.exception.pin-self",
                                            "preserved explicit receiver view or `pin self` on interface requirement");
                                    }
                                    else
                                    {
                                        auto form = req.m_Parameters[0].m_Type.m_Form;
                                        for (size_t ti = openParenIdx + 1; ti < k_CloseIdx; ++ti)
                                        {
                                            if (m_Tokens[ti].m_Text == ":")
                                            {
                                                if (ti + 1 < k_CloseIdx && m_Tokens[ti + 1].m_Text == "&")
                                                {
                                                    form = (ti + 2 < k_CloseIdx && m_Tokens[ti + 2].m_Text == "mut")
                                                               ? Type::Form::MutableReference
                                                               : Type::Form::SharedReference;
                                                }
                                                else
                                                {
                                                    form = Type::Form::Named;
                                                }
                                                break;
                                            }
                                        }
                                        if (form == Type::Form::MutableReference)
                                        {
                                            AddEdit(
                                                {m_Tokens[k_FnIdx].m_Span.m_Start, m_Tokens[k_FnIdx].m_Span.m_Start},
                                                "mut ", "oo-syntax.interface-receiver-mut");
                                        }
                                        else if (form != Type::Form::SharedReference)
                                        {
                                            AddEdit(
                                                {m_Tokens[k_FnIdx].m_Span.m_Start, m_Tokens[k_FnIdx].m_Span.m_Start},
                                                "move ", "oo-syntax.interface-receiver-move");
                                        }
                                        if (const auto k_RmSpan = ComputeSelfParamRemovalSpan(openParenIdx, k_CloseIdx))
                                        {
                                            AddEdit(*k_RmSpan, "", "oo-syntax.interface-strip-self");
                                            strippedSelf = true;
                                        }
                                    }
                                }
                                MigrateFunctionSignatureParamsAndResult(openParenIdx, k_CloseIdx, k_End, strippedSelf);
                            }
                        }
                    }
                }
                const Stmt* reqBody = req.m_Body ? req.m_Body.Get()
                                                 : (req.m_DefaultTemplate && req.m_DefaultTemplate->m_Body
                                                        ? req.m_DefaultTemplate->m_Body.Get()
                                                        : nullptr);
                if (reqBody && !req.m_PartialBody && !req.m_SummarySkipped)
                {
                    const bool k_SavedEmit = m_EmitOnlyInInactive;
                    const bool k_SavedRaw = m_RawMode;
                    m_RawMode = true; // Interface default bodies may contain unchecked const-for templates.
                    if (k_SkipHeader && !k_ReqInactive)
                    {
                        m_EmitOnlyInInactive = true;
                    }
                    PushScope();
                    for (const auto& p : req.m_Parameters)
                    {
                        BindLocal(p.m_Name);
                    }
                    for (const auto& cap : req.m_ClosureCaptures)
                    {
                        BindLocal(cap.m_Name);
                    }
                    for (const auto& outer : req.m_ClosureOuter)
                    {
                        BindLocal(outer);
                    }
                    VisitStmt(reqBody);
                    PopScope();
                    m_RawMode = k_SavedRaw;
                    m_EmitOnlyInInactive = k_SavedEmit;
                }
                m_ActiveTypeParams = k_SavedReqParams;
            }
            // Rewrite type projections in interface associated type bounds & const types.
            for (const auto& assoc : iface.m_Types)
            {
                if (k_SkipHeader && !IsInInactiveSpan(assoc.m_Span))
                {
                    continue;
                }
                const auto [k_Start, k_End] = TokenRangeForSpan(assoc.m_Span);
                RewriteDotsInTypeRange(k_Start, k_End, "oo-syntax.type-projection");
            }
            for (const auto& assocConst : iface.m_Constants)
            {
                if (k_SkipHeader && !IsInInactiveSpan(assocConst.m_Span))
                {
                    continue;
                }
                const auto [k_Start, k_End] = TokenRangeForSpan(assocConst.m_Span);
                RewriteDotsInTypeRange(k_Start, k_End, "oo-syntax.type-projection");
            }
            m_ActiveTypeParams = k_SavedParams;
        }
    }

    auto MigrateStructAndEnumTypes(const Module& mod, const std::set<SpanKey>* skipStructSpans,
                                   const std::set<SpanKey>* skipEnumSpans) -> void
    {
        for (const auto& st : mod.m_Structures)
        {
            if (st.m_Poisoned || st.m_Placeholder || st.m_Closure || st.m_Tuple)
            {
                continue;
            }
            const bool k_SkipStruct = skipStructSpans && skipStructSpans->contains(MakeSpanKey(st.m_Span));
            if (k_SkipStruct && !(m_RawMode && HasInactiveSubspan(st.m_Span)))
            {
                continue;
            }
            if (!k_SkipStruct)
            {
                const auto [k_SStart, k_SEnd] = TokenRangeForSpan(st.m_Span);
                if (const auto k_KwOpt = FindKeyword(k_SStart, k_SEnd, "struct"))
                {
                    const size_t k_HdrEnd = FindDeclHeaderEnd(*k_KwOpt + 1, k_SEnd, true, false, true);
                    RewriteGenericAngleGroups(*k_KwOpt + 1, k_HdrEnd);
                }
            }
            for (const auto& f : st.m_Fields)
            {
                if (k_SkipStruct && !IsInInactiveSpan(f.m_Span))
                {
                    continue;
                }
                const auto [k_Start, k_End] = TokenRangeForSpan(f.m_Span);
                for (size_t i = k_Start; i < k_End; ++i)
                {
                    if (m_Tokens[i].m_Text == ":")
                    {
                        size_t end = i + 1;
                        int depth = 0;
                        while (end < k_End &&
                               !(depth == 0 && (m_Tokens[end].m_Text == "=" || m_Tokens[end].m_Text == ";")))
                        {
                            if (m_Tokens[end].m_Text == "(" || m_Tokens[end].m_Text == "[" ||
                                m_Tokens[end].m_Text == "{")
                            {
                                ++depth;
                            }
                            else if (m_Tokens[end].m_Text == ")" || m_Tokens[end].m_Text == "]" ||
                                     m_Tokens[end].m_Text == "}")
                            {
                                depth = std::max(0, depth - 1);
                            }
                            ++end;
                        }
                        RewriteDotsInTypeRange(i + 1, end, "oo-syntax.type-projection");
                        break;
                    }
                }
            }
        }
        for (const auto& en : mod.m_Enumerations)
        {
            if (en.m_Poisoned || en.m_Placeholder)
            {
                continue;
            }
            const bool k_SkipEnum = skipEnumSpans && skipEnumSpans->contains(MakeSpanKey(en.m_Span));
            if (k_SkipEnum && !(m_RawMode && HasInactiveSubspan(en.m_Span)))
            {
                continue;
            }
            if (!k_SkipEnum)
            {
                const auto [k_EStart, k_EEnd] = TokenRangeForSpan(en.m_Span);
                if (const auto k_KwOpt = FindKeyword(k_EStart, k_EEnd, "enum"))
                {
                    const size_t k_HdrEnd = FindDeclHeaderEnd(*k_KwOpt + 1, k_EEnd, true, false, true);
                    RewriteGenericAngleGroups(*k_KwOpt + 1, k_HdrEnd);
                }
            }
            for (const auto& v : en.m_Variants)
            {
                if (k_SkipEnum && !IsInInactiveSpan(v.m_Span))
                {
                    continue;
                }
                for (const auto& f : v.m_Fields)
                {
                    const auto [k_Start, k_End] = TokenRangeForSpan(f.m_Span);
                    for (size_t i = k_Start; i < k_End; ++i)
                    {
                        if (m_Tokens[i].m_Text == ":")
                        {
                            size_t end = i + 1;
                            int depth = 0;
                            while (end < k_End &&
                                   !(depth == 0 && (m_Tokens[end].m_Text == "," || m_Tokens[end].m_Text == "}")))
                            {
                                if (m_Tokens[end].m_Text == "(" || m_Tokens[end].m_Text == "[" ||
                                    m_Tokens[end].m_Text == "{")
                                {
                                    ++depth;
                                }
                                else if (m_Tokens[end].m_Text == ")" || m_Tokens[end].m_Text == "]" ||
                                         m_Tokens[end].m_Text == "}")
                                {
                                    depth = std::max(0, depth - 1);
                                }
                                ++end;
                            }
                            RewriteDotsInTypeRange(i + 1, end, "oo-syntax.type-projection");
                            break;
                        }
                    }
                }
            }
        }
    }

    auto MigrateAliases(const Module& mod, const std::set<SpanKey>* skipSpans) -> void
    {
        for (const auto& a : mod.m_Aliases)
        {
            if (a.m_Poisoned || a.m_Placeholder || (skipSpans && skipSpans->contains(MakeSpanKey(a.m_Span))))
            {
                continue;
            }
            const auto [k_Start, k_End] = TokenRangeForSpan(a.m_Span);
            const size_t k_TypeStart = FindKeyword(k_Start, k_End, "type").value_or(k_Start);
            int angleDepth = 0;
            for (size_t i = k_TypeStart; i < k_End; ++i)
            {
                const auto& tok = m_Tokens[i];
                if (tok.m_Text == "<")
                {
                    ++angleDepth;
                }
                else if (IsClosingAngle(tok.m_Text))
                {
                    angleDepth = std::max(0, angleDepth - static_cast<int>(tok.m_Text.size()));
                }
                else if (angleDepth == 0 && tok.m_Text == "=")
                {
                    RewriteGenericAngleGroups(k_TypeStart, i);
                    RewriteDotsInTypeRange(i + 1, k_End, "oo-syntax.type-projection");
                    break;
                }
            }
        }
    }

    auto MigrateGlobals(const Module& mod, const std::set<SpanKey>* skipSpans) -> void
    {
        for (const auto& g : mod.m_Globals)
        {
            if (g.m_Poisoned)
            {
                continue;
            }
            const bool k_SkipGlobal = skipSpans && skipSpans->contains(MakeSpanKey(g.m_Span));
            if (k_SkipGlobal)
            {
                if (m_RawMode && g.m_Initializer && HasInactiveSubspan(g.m_Span))
                {
                    const bool k_SavedEmit = m_EmitOnlyInInactive;
                    m_EmitOnlyInInactive = true;
                    PushScope();
                    VisitExpr(g.m_Initializer.Get());
                    PopScope();
                    m_EmitOnlyInInactive = k_SavedEmit;
                }
                continue;
            }
            const auto [k_Start, k_End] = TokenRangeForSpan(g.m_Span);
            int depth = 0;
            for (size_t i = k_Start; i < k_End; ++i)
            {
                const auto& tok = m_Tokens[i];
                if (tok.m_Text == "(" || tok.m_Text == "[" || tok.m_Text == "{")
                {
                    ++depth;
                }
                else if (tok.m_Text == ")" || tok.m_Text == "]" || tok.m_Text == "}")
                {
                    depth = std::max(0, depth - 1);
                }
                else if (depth == 0 && tok.m_Text == ":")
                {
                    size_t end = i + 1;
                    int tDepth = 0;
                    while (end < k_End &&
                           !(tDepth == 0 && (m_Tokens[end].m_Text == "=" || m_Tokens[end].m_Text == ";")))
                    {
                        if (m_Tokens[end].m_Text == "(" || m_Tokens[end].m_Text == "[" || m_Tokens[end].m_Text == "{")
                        {
                            ++tDepth;
                        }
                        else if (m_Tokens[end].m_Text == ")" || m_Tokens[end].m_Text == "]" ||
                                 m_Tokens[end].m_Text == "}")
                        {
                            tDepth = std::max(0, tDepth - 1);
                        }
                        ++end;
                    }
                    RewriteDotsInTypeRange(i + 1, end, "oo-syntax.type-projection");
                    break;
                }
                else if (depth == 0 && tok.m_Text == "=")
                {
                    break;
                }
            }
            if (g.m_Initializer)
            {
                PushScope();
                VisitExpr(g.m_Initializer.Get());
                PopScope();
            }
        }
    }

    auto MigrateConstants(const Module& mod, const std::set<SpanKey>* skipSpans) -> void
    {
        for (const auto& c : mod.m_Constants)
        {
            if (c.m_Poisoned || c.m_Placeholder || c.m_Name.starts_with('$'))
            {
                continue;
            }
            const bool k_SkipConst = skipSpans && skipSpans->contains(MakeSpanKey(c.m_Span));
            if (k_SkipConst)
            {
                if (m_RawMode && c.m_Expr && HasInactiveSubspan(c.m_Span))
                {
                    const bool k_SavedEmit = m_EmitOnlyInInactive;
                    m_EmitOnlyInInactive = true;
                    PushScope();
                    VisitExpr(c.m_Expr.Get());
                    PopScope();
                    m_EmitOnlyInInactive = k_SavedEmit;
                }
                continue;
            }
            const auto [k_Start, k_End] = TokenRangeForSpan(c.m_Span);
            int depth = 0;
            for (size_t i = k_Start; i < k_End; ++i)
            {
                const auto& tok = m_Tokens[i];
                if (tok.m_Text == "(" || tok.m_Text == "[" || tok.m_Text == "{")
                {
                    ++depth;
                }
                else if (tok.m_Text == ")" || tok.m_Text == "]" || tok.m_Text == "}")
                {
                    depth = std::max(0, depth - 1);
                }
                else if (depth == 0 && tok.m_Text == ":")
                {
                    size_t end = i + 1;
                    int tDepth = 0;
                    while (end < k_End &&
                           !(tDepth == 0 && (m_Tokens[end].m_Text == "=" || m_Tokens[end].m_Text == ";")))
                    {
                        if (m_Tokens[end].m_Text == "(" || m_Tokens[end].m_Text == "[" || m_Tokens[end].m_Text == "{")
                        {
                            ++tDepth;
                        }
                        else if (m_Tokens[end].m_Text == ")" || m_Tokens[end].m_Text == "]" ||
                                 m_Tokens[end].m_Text == "}")
                        {
                            tDepth = std::max(0, tDepth - 1);
                        }
                        ++end;
                    }
                    RewriteDotsInTypeRange(i + 1, end, "oo-syntax.type-projection");
                    break;
                }
                else if (depth == 0 && tok.m_Text == "=")
                {
                    break;
                }
            }
            if (c.m_Expr)
            {
                PushScope();
                VisitExpr(c.m_Expr.Get());
                PopScope();
            }
        }
    }

    auto MigrateStaticAsserts(const Module& mod, const std::set<SpanKey>* skipSpans) -> void
    {
        for (const auto& sa : mod.m_StaticAsserts)
        {
            if (skipSpans && skipSpans->contains(MakeSpanKey(sa.m_Span)))
            {
                continue;
            }
            if (sa.m_Expr)
            {
                PushScope();
                VisitExpr(sa.m_Expr.Get());
                PopScope();
            }
        }
    }

    auto MigrateFunctions(const Module& mod, const std::set<SpanKey>* skipSpans) -> void
    {
        for (const auto& f : mod.m_Functions)
        {
            if (f.m_Poisoned || f.m_Placeholder || f.m_Instance || f.m_DefaultBodyTemplate ||
                f.m_AsyncBody != nullptr || f.m_DynInterface != nullptr)
            {
                continue;
            }
            const bool k_SkipFn = skipSpans && skipSpans->contains(MakeSpanKey(f.m_Span));
            if (k_SkipFn && !(m_RawMode && f.m_Body && HasInactiveSubspan(f.m_Span)))
            {
                continue;
            }
            const bool k_IsExcludedDecl = f.m_Closure || f.m_Name.starts_with("$closure") ||
                                          !f.m_DestructorTarget.empty() || f.m_Name.starts_with("$drop.") || f.m_Test ||
                                          f.m_Bench || f.m_CAbi == Function::CAbi::Extern ||
                                          f.m_CAbi == Function::CAbi::Export;

            const auto k_SavedTypeParams = m_ActiveTypeParams;
            for (const auto& gp : f.m_Generics)
            {
                m_ActiveTypeParams.insert(gp.m_Name);
            }
            for (const auto& gp : f.m_OwnerBounds)
            {
                m_ActiveTypeParams.insert(gp.m_Name);
            }
            const bool k_IsMember =
                f.m_MethodType.HasValue() ||
                (m_RawMode && (f.m_ReceiverPath.HasValue() ||
                               (f.m_Name.find('.') != std::string::npos && !f.m_Name.starts_with("$drop."))));
            if (k_IsMember)
            {
                m_ActiveTypeParams.insert("Self");
            }

            if (!k_SkipFn && !k_IsExcludedDecl)
            {
                const size_t k_SigLimitByte = (f.m_Body && f.m_Body->m_Span.m_Start > f.m_Span.m_Start &&
                                               f.m_Body->m_Span.m_Start <= f.m_Span.m_End)
                                                  ? f.m_Body->m_Span.m_Start
                                                  : f.m_Span.m_End;
                const auto [k_Start, k_End] = TokenRangeForSpan({f.m_Span.m_Start, k_SigLimitByte});
                if (const auto k_FnOpt = FindFnKeyword(k_Start, k_End))
                {
                    const size_t k_FnIdx = *k_FnOpt;
                    size_t openParenIdx = k_FnIdx + 1;
                    int angleDepth = 0;
                    while (openParenIdx < k_End)
                    {
                        const auto& tok = m_Tokens[openParenIdx];
                        if (tok.m_Text == "<")
                        {
                            ++angleDepth;
                        }
                        else if (IsClosingAngle(tok.m_Text))
                        {
                            angleDepth = std::max(0, angleDepth - static_cast<int>(tok.m_Text.size()));
                        }
                        else if (angleDepth == 0 && tok.m_Text == "(")
                        {
                            break;
                        }
                        ++openParenIdx;
                    }
                    if (openParenIdx < k_End)
                    {
                        if (const auto k_CloseOpt = FindMatchingClose(openParenIdx, k_End, "(", ")"))
                        {
                            RewriteGenericAngleGroups(k_FnIdx + 1, openParenIdx);
                            bool strippedSelf = false;
                            if (f.m_WrittenReceiverMode == Function::WrittenReceiverMode::None && !f.m_AssociatedSyntax)
                            {
                                strippedSelf = MigrateReceiverAndHeader(f, k_FnIdx, openParenIdx, *k_CloseOpt);
                            }
                            MigrateFunctionSignatureParamsAndResult(openParenIdx, *k_CloseOpt, k_End, strippedSelf);
                        }
                    }
                }
            }

            if (f.m_Body && !f.m_PartialBody && !f.m_SummarySkipped)
            {
                const bool k_SavedEmit = m_EmitOnlyInInactive;
                if (k_SkipFn)
                {
                    m_EmitOnlyInInactive = true;
                }
                PushScope();
                for (const auto& p : f.m_Parameters)
                {
                    BindLocal(p.m_Name);
                }
                for (const auto& cap : f.m_ClosureCaptures)
                {
                    BindLocal(cap.m_Name);
                }
                for (const auto& outer : f.m_ClosureOuter)
                {
                    BindLocal(outer);
                }
                VisitStmt(f.m_Body.Get());
                PopScope();
                m_EmitOnlyInInactive = k_SavedEmit;
            }
            m_ActiveTypeParams = k_SavedTypeParams;
        }
    }

    // Attempts to parse a type-level prefix `<[mod::]*Type[<args>]>` followed by one or more `.member` segments
    // inside token range `[startIdx, endIdx)`. Returns indices of `.` tokens that belong to the type-level path.
    auto FindTypeLevelDots(size_t startIdx, size_t endIdx, bool requireMemberAfterDot) -> std::vector<size_t>
    {
        std::vector<size_t> dots;
        if (startIdx >= endIdx || startIdx >= m_Tokens.size())
        {
            return dots;
        }
        size_t pos = startIdx;
        if (m_Tokens[pos].m_Kind != Token::Kind::Word)
        {
            return dots;
        }

        // Parse optional `mod::...::` prefix.
        std::vector<std::string> modSegments;
        while (pos + 2 < endIdx && m_Tokens[pos].m_Kind == Token::Kind::Word && m_Tokens[pos + 1].m_Text == "::" &&
               m_Tokens[pos + 2].m_Kind == Token::Kind::Word)
        {
            modSegments.push_back(m_Tokens[pos].m_Text);
            pos += 2;
        }
        if (pos >= endIdx || m_Tokens[pos].m_Kind != Token::Kind::Word)
        {
            return dots;
        }

        const std::string_view k_HeadName = m_Tokens[pos].m_Text;
        const bool k_HeadIsType = modSegments.empty()
                                      ? IsResolvedTypeHead(k_HeadName)
                                      : (IsQualifiedModuleTypePath(m_Program, m_Unit, modSegments, k_HeadName) ||
                                         IsRawQualifiedModuleType(modSegments, k_HeadName));
        if (!k_HeadIsType)
        {
            return dots;
        }
        ++pos;

        // Optional generic arguments `<...>` on owner type.
        if (pos < endIdx && m_Tokens[pos].m_Text == "<")
        {
            if (const auto k_After = AdvanceAngleGroup(pos, endIdx))
            {
                RewriteDotsInTypeRange(pos + 1, *k_After - 1, "oo-syntax.type-projection");
                pos = *k_After;
            }
            else
            {
                return dots;
            }
        }

        // Collect `.member` segments, stopping `::` rewriting once we cross from
        // a type/interface qualifier into a value member (e.g. `Color.Red.f()` ->
        // `Color::Red.f()`, never `Color::Red::f()`).
        bool stillTypeLevel = true;
        while (pos < endIdx && m_Tokens[pos].m_Text == ".")
        {
            if (pos + 1 >= endIdx || m_Tokens[pos + 1].m_Kind != Token::Kind::Word)
            {
                break;
            }
            const size_t k_DotIdx = pos;
            const std::string_view k_MemberName = m_Tokens[pos + 1].m_Text;
            pos += 2;
            bool hadAngleArgs = false;
            // Optional member/qualifier generic args `<...>`.
            if (pos < endIdx && m_Tokens[pos].m_Text == "<")
            {
                if (const auto k_After = AdvanceAngleGroup(pos, endIdx))
                {
                    if (stillTypeLevel)
                    {
                        RewriteDotsInTypeRange(pos + 1, *k_After - 1, "oo-syntax.type-projection");
                    }
                    pos = *k_After;
                    hadAngleArgs = true;
                }
                else
                {
                    break;
                }
            }
            if (stillTypeLevel)
            {
                dots.push_back(k_DotIdx);
                const bool k_MoreDots = pos < endIdx && m_Tokens[pos].m_Text == ".";
                if (k_MoreDots && !(IsKnownInterfaceSegment(k_MemberName) || hadAngleArgs))
                {
                    stillTypeLevel = false;
                }
            }
        }

        if (requireMemberAfterDot && dots.empty())
        {
            return {};
        }
        // Reject if trailing unexpected tokens remain before the delimiter (`(`, `{`, or end).
        if (pos != endIdx)
        {
            return {};
        }
        return dots;
    }

    auto VisitPatternHeader(size_t startIdx, size_t endIdx) -> void
    {
        size_t pos = startIdx;
        while (pos < endIdx)
        {
            const auto& tok = m_Tokens[pos];
            if (tok.m_Kind == Token::Kind::End)
            {
                break;
            }
            if (tok.m_Text == ".")
            {
                // Contextual shorthand `.A` / `.B { ... }`.
                ++pos;
                if (pos < endIdx && m_Tokens[pos].m_Kind == Token::Kind::Word)
                {
                    ++pos;
                }
                continue;
            }
            if (tok.m_Kind == Token::Kind::Word)
            {
                size_t segEnd = pos;
                int angleDepth = 0;
                while (segEnd < endIdx)
                {
                    const auto& st = m_Tokens[segEnd];
                    if (st.m_Text == "<")
                    {
                        ++angleDepth;
                        ++segEnd;
                    }
                    else if (IsClosingAngle(st.m_Text))
                    {
                        angleDepth = std::max(0, angleDepth - static_cast<int>(st.m_Text.size()));
                        ++segEnd;
                    }
                    else if (st.m_Kind != Token::Kind::End && (angleDepth > 0 || st.m_Kind == Token::Kind::Word ||
                                                               st.m_Text == "::" || st.m_Text == "."))
                    {
                        ++segEnd;
                    }
                    else
                    {
                        break;
                    }
                }
                if (segEnd > pos + 1)
                {
                    const auto k_Dots = FindTypeLevelDots(pos, segEnd, true);
                    for (const size_t k_DotIdx : k_Dots)
                    {
                        AddEdit(m_Tokens[k_DotIdx].m_Span, "::", "oo-syntax.pattern-variant");
                    }
                }
                pos = segEnd;
                continue;
            }
            ++pos;
        }
    }

    auto BindPatternNames(const MatchPattern* pat) -> void
    {
        if (!pat)
        {
            return;
        }
        switch (pat->m_Kind)
        {
        case MatchPattern::Kind::Binding:
            BindLocal(pat->m_Name);
            break;
        case MatchPattern::Kind::Tuple:
        case MatchPattern::Kind::Struct:
        case MatchPattern::Kind::Variant:
            for (const auto& entry : pat->m_Entries)
            {
                BindPatternNames(entry.m_Sub.get());
            }
            break;
        case MatchPattern::Kind::Wildcard:
        case MatchPattern::Kind::Value:
        case MatchPattern::Kind::Bool:
            break;
        }
    }

    auto VisitStmt(const Stmt* stmt) -> void
    {
        if (!stmt)
        {
            return;
        }
        switch (stmt->m_Kind)
        {
        case Stmt::Kind::Block:
            PushScope();
            for (const auto& child : stmt->m_Statements)
            {
                VisitStmt(child.Get());
            }
            PopScope();
            break;
        case Stmt::Kind::Binding:
        {
            if (stmt->m_Annotation.HasValue())
            {
                const auto [k_Start, k_End] = TokenRangeForSpan(stmt->m_Span);
                int depth = 0;
                for (size_t i = k_Start; i < k_End; ++i)
                {
                    const auto& tok = m_Tokens[i];
                    if (tok.m_Text == "(" || tok.m_Text == "[" || tok.m_Text == "{")
                    {
                        ++depth;
                    }
                    else if (tok.m_Text == ")" || tok.m_Text == "]" || tok.m_Text == "}")
                    {
                        depth = std::max(0, depth - 1);
                    }
                    else if (depth == 0 && tok.m_Text == ":")
                    {
                        size_t end = i + 1;
                        int tDepth = 0;
                        while (end < k_End &&
                               !(tDepth == 0 && (m_Tokens[end].m_Text == "=" || m_Tokens[end].m_Text == ";")))
                        {
                            if (m_Tokens[end].m_Text == "(" || m_Tokens[end].m_Text == "[" ||
                                m_Tokens[end].m_Text == "{")
                            {
                                ++tDepth;
                            }
                            else if (m_Tokens[end].m_Text == ")" || m_Tokens[end].m_Text == "]" ||
                                     m_Tokens[end].m_Text == "}")
                            {
                                tDepth = std::max(0, tDepth - 1);
                            }
                            ++end;
                        }
                        RewriteDotsInTypeRange(i + 1, end, "oo-syntax.type-projection");
                        break;
                    }
                    else if (depth == 0 && tok.m_Text == "=")
                    {
                        break;
                    }
                }
            }
            VisitExpr(stmt->m_Expr.Get());
            if (stmt->m_Destructure)
            {
                for (const auto& name : stmt->m_Destructure->m_Names)
                {
                    BindLocal(name);
                }
            }
            else
            {
                BindLocal(stmt->m_Name.Str());
            }
            break;
        }
        case Stmt::Kind::Expression:
        case Stmt::Kind::Return:
        case Stmt::Kind::Discard:
            VisitExpr(stmt->m_Expr.Get());
            break;
        case Stmt::Kind::Assign:
            VisitExpr(stmt->m_Place.Get());
            VisitExpr(stmt->m_Expr.Get());
            break;
        case Stmt::Kind::If:
            VisitExpr(stmt->m_Condition.Get());
            VisitStmt(stmt->m_Body.Get());
            VisitStmt(stmt->m_Otherwise.Get());
            break;
        case Stmt::Kind::IfLet:
        {
            const auto [k_Start, k_End] = TokenRangeForSpan(stmt->m_Span);
            for (size_t i = k_Start; i < k_End; ++i)
            {
                if (m_Tokens[i].m_Text == "=")
                {
                    VisitPatternHeader(k_Start, i);
                    break;
                }
            }
            VisitExpr(stmt->m_Condition.Get());
            VisitExpr(stmt->m_Expr.Get());
            PushScope();
            BindLocal(stmt->m_Name.Str());
            VisitStmt(stmt->m_Body.Get());
            PopScope();
            VisitStmt(stmt->m_Otherwise.Get());
            break;
        }
        case Stmt::Kind::While:
        case Stmt::Kind::For:
            PushScope();
            VisitStmt(stmt->m_Init.Get());
            VisitExpr(stmt->m_Condition.Get());
            VisitStmt(stmt->m_Increment.Get());
            VisitExpr(stmt->m_Expr.Get());
            VisitStmt(stmt->m_Body.Get());
            PopScope();
            break;
        case Stmt::Kind::Defer:
            VisitStmt(stmt->m_Body.Get());
            VisitExpr(stmt->m_Expr.Get());
            break;
        case Stmt::Kind::Match:
            VisitExpr(stmt->m_Expr.Get());
            VisitStmt(stmt->m_Body.Get());
            break;
        case Stmt::Kind::ConstFor:
        {
            const auto [k_CfStart, k_CfEnd] = TokenRangeForSpan(stmt->m_Span);
            const size_t k_CfScanEnd =
                (stmt->m_Body && stmt->m_Body->m_Span.m_Start > stmt->m_Span.m_Start &&
                 stmt->m_Body->m_Span.m_Start <= stmt->m_Span.m_End)
                    ? TokenRangeForSpan({stmt->m_Span.m_Start, stmt->m_Body->m_Span.m_Start}).second
                    : k_CfEnd;
            RewriteGenericAngleGroups(k_CfStart, k_CfScanEnd);
            const auto k_SavedTypeParams = m_ActiveTypeParams;
            PushScope();
            if (stmt->m_ConstFor)
            {
                BindLocal(stmt->m_ConstFor->m_VarName);
                if (!stmt->m_ConstFor->m_ParamName.empty())
                {
                    m_ActiveTypeParams.insert(stmt->m_ConstFor->m_ParamName);
                }
                for (const auto& gp : stmt->m_ConstFor->m_Bounds)
                {
                    m_ActiveTypeParams.insert(gp.m_Name);
                }
            }
            VisitExpr(stmt->m_Condition.Get());
            VisitExpr(stmt->m_Expr.Get());
            VisitStmt(stmt->m_Body.Get());
            PopScope();
            m_ActiveTypeParams = k_SavedTypeParams;
            break;
        }
        case Stmt::Kind::Break:
        case Stmt::Kind::Continue:
            break;
        }
    }

    auto VisitExpr(const Expr* expr) -> void
    {
        if (!expr)
        {
            return;
        }
        const auto [k_Start, k_End] = TokenRangeForSpan(expr->m_Span);

        switch (expr->m_Kind)
        {
        case Expr::Kind::Member:
        case Expr::Kind::MethodCall:
        {
            // In checked code, sema already lowered type-level paths out of Member/MethodCall.
            // In raw/template mode (unchecked interface default bodies & inactive @target branches),
            // the parser leaves `Ordering.less` as Member and `FieldMask.new(...)` as MethodCall.
            if (m_RawMode && !expr->m_Args.empty() && expr->m_Args[0] && expr->m_Args[0]->m_Kind == Expr::Kind::Name &&
                !HasValueBinding(expr->m_Args[0]->m_Text))
            {
                size_t headEnd = k_End;
                if (expr->m_Kind == Expr::Kind::MethodCall)
                {
                    int angleDepth = 0;
                    for (size_t i = k_Start; i < k_End; ++i)
                    {
                        if (m_Tokens[i].m_Text == "<")
                        {
                            ++angleDepth;
                        }
                        else if (IsClosingAngle(m_Tokens[i].m_Text))
                        {
                            angleDepth = std::max(0, angleDepth - static_cast<int>(m_Tokens[i].m_Text.size()));
                        }
                        else if (angleDepth == 0 && m_Tokens[i].m_Text == "(")
                        {
                            headEnd = i;
                            break;
                        }
                    }
                }
                const auto k_Dots = FindTypeLevelDots(k_Start, headEnd, true);
                for (const size_t k_DotIdx : k_Dots)
                {
                    AddEdit(m_Tokens[k_DotIdx].m_Span, "::",
                            expr->m_Kind == Expr::Kind::MethodCall ? "oo-syntax.type-level-call"
                                                                   : "oo-syntax.enum-variant");
                }
            }
            break;
        }
        case Expr::Kind::Variant:
        {
            if (k_Start < k_End && m_Tokens[k_Start].m_Text != ".")
            {
                size_t headEnd = k_End;
                int angleDepth = 0;
                for (size_t i = k_Start; i < k_End; ++i)
                {
                    if (m_Tokens[i].m_Text == "<")
                    {
                        ++angleDepth;
                    }
                    else if (IsClosingAngle(m_Tokens[i].m_Text))
                    {
                        angleDepth = std::max(0, angleDepth - static_cast<int>(m_Tokens[i].m_Text.size()));
                    }
                    else if (angleDepth == 0 && (m_Tokens[i].m_Text == "{" || m_Tokens[i].m_Text == "("))
                    {
                        headEnd = i;
                        break;
                    }
                }
                const auto k_Dots = FindTypeLevelDots(k_Start, headEnd, true);
                for (const size_t k_DotIdx : k_Dots)
                {
                    AddEdit(m_Tokens[k_DotIdx].m_Span, "::", "oo-syntax.enum-variant");
                }
            }
            break;
        }
        case Expr::Kind::Initializer:
        {
            size_t headEnd = k_End;
            int angleDepth = 0;
            for (size_t i = k_Start; i < k_End; ++i)
            {
                if (m_Tokens[i].m_Text == "<")
                {
                    ++angleDepth;
                }
                else if (IsClosingAngle(m_Tokens[i].m_Text))
                {
                    angleDepth = std::max(0, angleDepth - static_cast<int>(m_Tokens[i].m_Text.size()));
                }
                else if (angleDepth == 0 && m_Tokens[i].m_Text == "{")
                {
                    headEnd = i;
                    break;
                }
            }
            const auto k_Dots = FindTypeLevelDots(k_Start, headEnd, true);
            for (const size_t k_DotIdx : k_Dots)
            {
                AddEdit(m_Tokens[k_DotIdx].m_Span, "::", "oo-syntax.enum-variant-init");
            }
            break;
        }
        case Expr::Kind::Call:
        case Expr::Kind::PointerMethod:
        {
            // Find the call's top-level `(` (after optional `<...>` type args).
            size_t parenIdx = k_End;
            int angleDepth = 0;
            for (size_t i = k_Start; i < k_End; ++i)
            {
                const auto& tok = m_Tokens[i];
                if (tok.m_Text == "<")
                {
                    ++angleDepth;
                }
                else if (IsClosingAngle(tok.m_Text))
                {
                    angleDepth = std::max(0, angleDepth - static_cast<int>(tok.m_Text.size()));
                }
                else if (angleDepth == 0 && tok.m_Text == "(")
                {
                    parenIdx = i;
                    break;
                }
            }
            if (parenIdx < k_End)
            {
                // Verify the first argument is NOT an autoref / bound receiver whose span equals the prefix.
                bool boundReceiverPrefix = false;
                if (!expr->m_Args.empty() && expr->m_Args[0])
                {
                    if (expr->m_Args[0]->m_Autoref)
                    {
                        boundReceiverPrefix = true;
                    }
                    else
                    {
                        const Span k_Arg0Span = expr->m_Args[0]->m_Span;
                        if (k_Arg0Span.m_Start == expr->m_Span.m_Start && k_Arg0Span.m_End > k_Arg0Span.m_Start &&
                            k_Arg0Span.m_End < m_Tokens[parenIdx].m_Span.m_Start)
                        {
                            boundReceiverPrefix = true;
                        }
                    }
                }
                if (!boundReceiverPrefix)
                {
                    const auto k_Dots = FindTypeLevelDots(k_Start, parenIdx, true);
                    for (const size_t k_DotIdx : k_Dots)
                    {
                        AddEdit(m_Tokens[k_DotIdx].m_Span, "::", "oo-syntax.type-level-call");
                    }
                }
            }
            break;
        }
        case Expr::Kind::Cast:
        {
            // Look for top-level `as` keyword; if present, rewrite type projections after `as`.
            bool sawAs = false;
            int depth = 0;
            for (size_t i = k_Start; i < k_End; ++i)
            {
                const auto& tok = m_Tokens[i];
                if (tok.m_Text == "(" || tok.m_Text == "[" || tok.m_Text == "{")
                {
                    ++depth;
                }
                else if (tok.m_Text == ")" || tok.m_Text == "]" || tok.m_Text == "}")
                {
                    depth = std::max(0, depth - 1);
                }
                else if (depth == 0 && tok.m_Kind == Token::Kind::Word && tok.m_Text == "as")
                {
                    RewriteDotsInTypeRange(i + 1, k_End, "oo-syntax.type-projection");
                    sawAs = true;
                    break;
                }
            }
            if (!sawAs && k_Start < k_End)
            {
                // Checker-lowered C enum / backed enum constant (`C.One`, `B.One`) or
                // retype/conversion call (`StringView.from_utf8_unchecked(bytes)`, `char.from_u32(x)`).
                size_t headEnd = k_End;
                int angleDepth = 0;
                for (size_t i = k_Start; i < k_End; ++i)
                {
                    if (m_Tokens[i].m_Text == "<")
                    {
                        ++angleDepth;
                    }
                    else if (IsClosingAngle(m_Tokens[i].m_Text))
                    {
                        angleDepth = std::max(0, angleDepth - static_cast<int>(m_Tokens[i].m_Text.size()));
                    }
                    else if (angleDepth == 0 && (m_Tokens[i].m_Text == "(" || m_Tokens[i].m_Text == "{"))
                    {
                        headEnd = i;
                        break;
                    }
                }
                bool boundReceiverPrefix = false;
                if (headEnd < k_End && !expr->m_Args.empty() && expr->m_Args[0])
                {
                    if (expr->m_Args[0]->m_Autoref)
                    {
                        boundReceiverPrefix = true;
                    }
                    else
                    {
                        const Span k_Arg0Span = expr->m_Args[0]->m_Span;
                        if (k_Arg0Span.m_Start == expr->m_Span.m_Start && k_Arg0Span.m_End > k_Arg0Span.m_Start &&
                            k_Arg0Span.m_End < m_Tokens[headEnd].m_Span.m_Start)
                        {
                            boundReceiverPrefix = true;
                        }
                    }
                }
                if (!boundReceiverPrefix)
                {
                    const auto k_Dots = FindTypeLevelDots(k_Start, headEnd, true);
                    const char* rule = headEnd < k_End ? "oo-syntax.type-level-call" : "oo-syntax.type-level-const";
                    for (const size_t k_DotIdx : k_Dots)
                    {
                        AddEdit(m_Tokens[k_DotIdx].m_Span, "::", rule);
                    }
                }
            }
            break;
        }
        case Expr::Kind::Integer:
        case Expr::Kind::Float:
        case Expr::Kind::Boolean:
        case Expr::Kind::Name:
        {
            if (k_Start + 2 < k_End)
            {
                // Handle constant-folded `u32.from_le_bytes(...)`, `Pair.N`, `C.One`, `B.One`, `Player.create`.
                size_t headEnd = k_End;
                int angleDepth = 0;
                for (size_t i = k_Start; i < k_End; ++i)
                {
                    if (m_Tokens[i].m_Text == "<")
                    {
                        ++angleDepth;
                    }
                    else if (IsClosingAngle(m_Tokens[i].m_Text))
                    {
                        angleDepth = std::max(0, angleDepth - static_cast<int>(m_Tokens[i].m_Text.size()));
                    }
                    else if (angleDepth == 0 && (m_Tokens[i].m_Text == "(" || m_Tokens[i].m_Text == "{"))
                    {
                        headEnd = i;
                        break;
                    }
                }
                const auto k_Dots = FindTypeLevelDots(k_Start, headEnd, true);
                const char* rule = expr->m_DynSlot == Expr::k_FnPointerSlot ? "oo-syntax.type-level-fn-ptr"
                                   : headEnd < k_End                        ? "oo-syntax.type-level-call"
                                                                            : "oo-syntax.type-level-const";
                for (const size_t k_DotIdx : k_Dots)
                {
                    AddEdit(m_Tokens[k_DotIdx].m_Span, "::", rule);
                }
            }
            break;
        }
        case Expr::Kind::Match:
        {
            for (const auto& arm : expr->m_Arms)
            {
                if (!arm)
                {
                    continue;
                }
                const auto [k_ArmStart, k_ArmEnd] = TokenRangeForSpan(arm->m_Span);
                size_t headerEnd = k_ArmEnd;
                int depth = 0;
                for (size_t i = k_ArmStart; i < k_ArmEnd; ++i)
                {
                    const auto& tok = m_Tokens[i];
                    if (tok.m_Text == "(" || tok.m_Text == "[" || tok.m_Text == "{")
                    {
                        ++depth;
                    }
                    else if (tok.m_Text == ")" || tok.m_Text == "]" || tok.m_Text == "}")
                    {
                        depth = std::max(0, depth - 1);
                    }
                    else if (depth == 0 &&
                             (tok.m_Text == "=>" || (tok.m_Kind == Token::Kind::Word && tok.m_Text == "if")))
                    {
                        headerEnd = i;
                        break;
                    }
                }
                VisitPatternHeader(k_ArmStart, headerEnd);
                PushScope();
                for (const auto& b : arm->m_Bindings)
                {
                    BindLocal(b);
                }
                for (const auto& alt : arm->m_Alternatives)
                {
                    for (const auto& b : alt.m_Bindings)
                    {
                        BindLocal(b);
                    }
                    for (const auto& sub : alt.m_PayloadPatterns)
                    {
                        BindPatternNames(sub.get());
                    }
                }
                BindPatternNames(arm->m_Pattern.get());
                for (const auto& sub : arm->m_PayloadPatterns)
                {
                    BindPatternNames(sub.get());
                }
                for (const auto& vp : arm->m_Values)
                {
                    VisitExpr(vp.m_Low.Get());
                    VisitExpr(vp.m_High.Get());
                }
                VisitExpr(arm->m_Guard.Get());
                VisitExpr(arm->m_Expr.Get());
                VisitStmt(arm->m_Body.Get());
                PopScope();
            }
            break;
        }
        case Expr::Kind::Unary:
        case Expr::Kind::Binary:
        case Expr::Kind::Null:
        case Expr::Kind::Present:
        case Expr::Kind::OptionalTest:
        case Expr::Kind::Borrow:
        case Expr::Kind::Dereference:
        case Expr::Kind::Move:
        case Expr::Kind::Temporary:
        case Expr::Kind::PlaceValue:
        case Expr::Kind::New:
        case Expr::Kind::Try:
        case Expr::Kind::Await:
        case Expr::Kind::ArrayLiteral:
        case Expr::Kind::ArrayRepeat:
        case Expr::Kind::Index:
        case Expr::Kind::Length:
        case Expr::Kind::Subslice:
        case Expr::Kind::RawAddress:
            break;
        }

        for (const auto& arg : expr->m_Args)
        {
            VisitExpr(arg.Get());
        }
        if (expr->m_Count)
        {
            VisitExpr(expr->m_Count.get());
        }
    }

    auto Finalize() -> OoSyntaxMigrationResult
    {
        OoSyntaxMigrationResult out;
        std::sort(m_Edits.begin(), m_Edits.end(),
                  [](const MigrationEdit& a, const MigrationEdit& b)
                  {
                      return std::tie(a.m_Span.m_Start, a.m_Span.m_End, a.m_Replacement) <
                             std::tie(b.m_Span.m_Start, b.m_Span.m_End, b.m_Replacement);
                  });
        m_Edits.erase(std::unique(m_Edits.begin(), m_Edits.end(),
                                  [](const MigrationEdit& a, const MigrationEdit& b)
                                  {
                                      return a.m_Span.m_Start == b.m_Span.m_Start && a.m_Span.m_End == b.m_Span.m_End &&
                                             a.m_Replacement == b.m_Replacement;
                                  }),
                      m_Edits.end());
        for (size_t i = 1; i < m_Edits.size(); ++i)
        {
            const auto& prev = m_Edits[i - 1];
            const auto& curr = m_Edits[i];
            const bool k_Overlaps = curr.m_Span.m_Start < prev.m_Span.m_End;
            const bool k_SameInsert = prev.m_Span.m_Start == prev.m_Span.m_End &&
                                      curr.m_Span.m_Start == curr.m_Span.m_End &&
                                      prev.m_Span.m_Start == curr.m_Span.m_Start;
            if (k_Overlaps || k_SameInsert)
            {
                out.m_Error = "overlapping oo-syntax migration edits in " + m_Unit.m_Source->m_Path + " between " +
                              prev.m_Rule + "@" + std::to_string(prev.m_Span.m_Start) + ".." +
                              std::to_string(prev.m_Span.m_End) + " and " + curr.m_Rule + "@" +
                              std::to_string(curr.m_Span.m_Start) + ".." + std::to_string(curr.m_Span.m_End);
                return out;
            }
        }
        std::sort(m_Exceptions.begin(), m_Exceptions.end(),
                  [](const MigrationException& a, const MigrationException& b)
                  {
                      return std::tie(a.m_Span.m_Start, a.m_Span.m_End, a.m_Rule) <
                             std::tie(b.m_Span.m_Start, b.m_Span.m_End, b.m_Rule);
                  });
        m_Exceptions.erase(std::unique(m_Exceptions.begin(), m_Exceptions.end(),
                                       [](const MigrationException& a, const MigrationException& b)
                                       {
                                           return a.m_Span.m_Start == b.m_Span.m_Start &&
                                                  a.m_Span.m_End == b.m_Span.m_End && a.m_Rule == b.m_Rule;
                                       }),
                           m_Exceptions.end());
        out.m_Edits = std::move(m_Edits);
        out.m_Exceptions = std::move(m_Exceptions);
        return out;
    }
};

} // namespace

auto CollectOoSyntaxMigrationResult(const Program& program, const Unit& unit) -> OoSyntaxMigrationResult
{
    if (!unit.m_Source)
    {
        return {};
    }
    bool probeInactiveMode = false;
    if (unit.m_Module.m_LanguageMode == LanguageMode::Beta2026)
    {
        if (!unit.m_Module.m_Inactive)
        {
            return {};
        }
        // `SelectTarget` constructs a fresh `Module` when gating a whole-file
        // `@target` module without copying `m_LanguageMode`, leaving it at the
        // default (`Beta2026`). Infer the effective mode from active units in
        // the program; if none exist, probe Beta2026 parse before migrating.
        bool anyActiveLegacy = false;
        bool anyActiveBeta = false;
        for (const auto& uPtr : program.m_Units)
        {
            if (uPtr && !uPtr->m_Module.m_Inactive && !uPtr->m_ShippedStd)
            {
                if (uPtr->m_Module.m_LanguageMode == LanguageMode::Legacy)
                {
                    anyActiveLegacy = true;
                }
                else
                {
                    anyActiveBeta = true;
                }
            }
        }
        if (anyActiveBeta && !anyActiveLegacy)
        {
            return {};
        }
        probeInactiveMode = !anyActiveLegacy;
    }
    Source srcCopy{unit.m_Source->m_Path, unit.m_Source->m_Text, {}};
    std::vector<Token> tokens;
    if (!TryLex(srcCopy, tokens))
    {
        OoSyntaxMigrationResult failed;
        failed.m_Error = "failed to lex source for oo-syntax migration: " + unit.m_Source->m_Path;
        return failed;
    }
    if (probeInactiveMode)
    {
        Source betaSrc{unit.m_Source->m_Path, unit.m_Source->m_Text, {}};
        Module betaMod;
        if (TryParse(
                betaSrc, tokens, betaMod,
                ParseOptions{.m_Layout = nullptr, .m_ScanReport = nullptr, .m_LanguageMode = LanguageMode::Beta2026}))
        {
            return {};
        }
    }
    Source rawSrc{unit.m_Source->m_Path, unit.m_Source->m_Text, {}};
    Module rawMod;
    const bool k_HasRaw =
        TryParse(rawSrc, tokens, rawMod,
                 ParseOptions{.m_Layout = nullptr, .m_ScanReport = nullptr, .m_LanguageMode = LanguageMode::Legacy});
    std::string sha = Sha256Hex(unit.m_Source->m_Text);
    OoSyntaxMigrator migrator(program, unit, k_HasRaw ? &rawMod : nullptr, std::move(tokens), std::move(sha));
    return migrator.Run();
}

auto CollectOoSyntaxMigrationEdits(const Program& program, const Unit& unit) -> std::vector<MigrationEdit>
{
    return CollectOoSyntaxMigrationResult(program, unit).m_Edits;
}

} // namespace Agni
