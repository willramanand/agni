#include "query/SymbolExtract.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <iomanip>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "DiagnosticRender.hpp"
#include "Target.hpp"
#include "doc/DocComment.hpp"
#include "doc/Model.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Display.hpp"
#include "model/Function.hpp"
#include "model/GenericParam.hpp"
#include "model/LanguageMode.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/QualifiedMember.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "model/WideDecimal.hpp"
#include "modules/Load.hpp"
#include "modules/SourceProvider.hpp"
#include "platform/Environment.hpp"
#include "platform/Files.hpp"
#include "query/SymbolModel.hpp"
#include "sema/CheckProgram.hpp"
#include "source/ShippedStd.hpp"
#include "source/SourceFile.hpp"
#include "source/SourceLimits.hpp"
#include "source/Span.hpp"
#include "syntax/Lexer.hpp"
#include "syntax/Parser.hpp"
#include "syntax/Selection.hpp"
#include "syntax/Token.hpp"
#include "syntax/Trivia.hpp"

namespace Agni::Query
{
namespace
{

namespace Fs = std::filesystem;

inline constexpr std::string_view k_DriverModuleName = "agni_symbol_index_driver";
inline constexpr std::string_view k_DriverVirtualPath = "<agni-stdlib-index>";

struct NullSourceProvider final : SourceProvider
{
    [[nodiscard]]
    auto Text(const Fs::path& /*path*/) const -> const std::string* override
    {
        return nullptr;
    }
};

auto IsHiddenName(std::string_view name) -> bool
{
    return name.empty() || name.find('$') != std::string_view::npos;
}

auto NormalizeSlashPath(std::string path) -> std::string
{
    std::replace(path.begin(), path.end(), '\\', '/');
    return path;
}

auto RelativeSourcePath(const Unit& unit, const Fs::path& packageRoot) -> std::string
{
    if (unit.m_Source != nullptr && !unit.m_Source->m_Path.empty())
    {
        if (!packageRoot.empty())
        {
            std::error_code ec;
            const Fs::path k_Root = Fs::weakly_canonical(packageRoot, ec);
            if (!ec)
            {
                ec.clear();
                const Fs::path k_File = Fs::weakly_canonical(Fs::path(unit.m_Source->m_Path), ec);
                if (!ec)
                {
                    const Fs::path k_Rel = k_File.lexically_relative(k_Root);
                    if (!k_Rel.empty() && *k_Rel.begin() != "..")
                    {
                        return NormalizeSlashPath(k_Rel.generic_string());
                    }
                }
            }
        }
    }
    if (!unit.m_RuntimePath.empty())
    {
        return NormalizeSlashPath(unit.m_RuntimePath);
    }
    if (unit.m_Source != nullptr)
    {
        return NormalizeSlashPath(unit.m_Source->m_Path);
    }
    return {};
}

auto SegmentCount(std::string_view path) -> size_t
{
    if (path.empty())
    {
        return 0;
    }
    size_t count = 1;
    size_t pos = 0;
    while ((pos = path.find("::", pos)) != std::string_view::npos)
    {
        ++count;
        pos += 2;
    }
    return count;
}

auto PublicPathLess(const std::string& a, const std::string& b) -> bool
{
    const size_t k_SegA = SegmentCount(a);
    const size_t k_SegB = SegmentCount(b);
    if (k_SegA != k_SegB)
    {
        return k_SegA < k_SegB;
    }
    return a < b;
}

auto SortAndDedupePaths(std::vector<std::string>& paths) -> void
{
    std::sort(paths.begin(), paths.end(), PublicPathLess);
    paths.erase(std::unique(paths.begin(), paths.end()), paths.end());
}

auto DottedFromColon(std::string_view path) -> std::string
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

auto CleanDefaultSpelling(std::string_view sourceText, const Parameter& p) -> std::string
{
    if (p.m_DefaultSpan.m_End > p.m_DefaultSpan.m_Start && p.m_DefaultSpan.m_End <= sourceText.size())
    {
        const auto k_IsWs = [](char c) -> bool
        {
            return c == ' ' || c == '\t' || c == '\r' || c == '\n';
        };
        size_t at = p.m_DefaultSpan.m_Start;
        while (at < p.m_DefaultSpan.m_End && k_IsWs(sourceText[at]))
        {
            ++at;
        }
        if (at < p.m_DefaultSpan.m_End && sourceText[at] == '=')
        {
            ++at;
            while (at < p.m_DefaultSpan.m_End && k_IsWs(sourceText[at]))
            {
                ++at;
            }
        }
        std::string out;
        bool space = false;
        char quote = '\0';
        bool escaped = false;
        for (; at < p.m_DefaultSpan.m_End; ++at)
        {
            const char k_C = sourceText[at];
            if (quote != '\0')
            {
                out += k_C;
                if (escaped)
                {
                    escaped = false;
                }
                else if (k_C == '\\')
                {
                    escaped = true;
                }
                else if (k_C == quote)
                {
                    quote = '\0';
                }
                continue;
            }
            if (k_IsWs(k_C))
            {
                space = !out.empty();
                continue;
            }
            if (space)
            {
                out += ' ';
                space = false;
            }
            out += k_C;
            if (k_C == '"' || k_C == '\'')
            {
                quote = k_C;
                escaped = false;
            }
        }
        if (!out.empty())
        {
            return out;
        }
    }
    if (p.m_DefaultExpr != nullptr)
    {
        return p.m_DefaultExpr->m_Text;
    }
    return {};
}

auto FormatFloatExact(double value) -> std::string
{
    std::ostringstream out;
    out << std::setprecision(std::numeric_limits<double>::max_digits10) << value;
    return out.str();
}

auto ExtractDefaultFact(std::string_view sourceText, const Parameter& p, const std::string& targetName)
    -> DefaultValueFact
{
    DefaultValueFact def;
    def.m_Spelling = CleanDefaultSpelling(sourceText, p);
    def.m_Type = DisplayType(p.m_Type);
    def.m_Target = targetName;

    if (p.m_DefaultExpr == nullptr)
    {
        def.m_ValueKind = "unavailable";
        return def;
    }
    const Expr& expr = *p.m_DefaultExpr;
    if (expr.m_Kind == Expr::Kind::Null)
    {
        def.m_ValueKind = "null";
        def.m_ValueText = "null";
        return def;
    }
    if (expr.m_Kind == Expr::Kind::Boolean)
    {
        def.m_ValueKind = "bool";
        if (expr.m_Constant)
        {
            def.m_ValueText = (*expr.m_Constant != 0) ? "true" : "false";
        }
        else if (expr.m_Text == "true" || expr.m_Text == "false")
        {
            def.m_ValueText = expr.m_Text;
        }
        else
        {
            def.m_ValueText = def.m_Spelling;
        }
        return def;
    }
    if (expr.m_Literal == Expr::Literal::Text || expr.m_Literal == Expr::Literal::CText ||
        expr.m_Literal == Expr::Literal::WText)
    {
        def.m_ValueKind = "string";
        def.m_ValueText = expr.m_Text;
        return def;
    }
    if (expr.m_FloatingConstant.has_value())
    {
        def.m_ValueKind = "float";
        def.m_ValueText = FormatFloatExact(*expr.m_FloatingConstant);
        return def;
    }
    if (expr.m_Constant)
    {
        if (p.m_Type.m_Name == "bool")
        {
            def.m_ValueKind = "bool";
            def.m_ValueText = (*expr.m_Constant != 0) ? "true" : "false";
            return def;
        }
        if (p.m_Type.Character() || expr.m_Literal == Expr::Literal::Char)
        {
            def.m_ValueKind = "char";
            def.m_ValueText = WideDecimal(*expr.m_Constant);
            return def;
        }
        const bool k_Signed = p.m_Type.SignedInt() || (*expr.m_Constant < 0);
        def.m_ValueKind = k_Signed ? "int" : "uint";
        def.m_ValueText = WideDecimal(*expr.m_Constant);
        return def;
    }
    if (!expr.m_Text.empty())
    {
        def.m_ValueKind = "expr";
        def.m_ValueText = expr.m_Text;
        return def;
    }
    def.m_ValueKind = def.m_Spelling.empty() ? "unavailable" : "expr";
    def.m_ValueText = def.m_Spelling;
    return def;
}

auto ContainsGenericParam(const Type& type, std::unordered_set<const Type*>& visited) -> bool
{
    if (!visited.insert(&type).second)
    {
        return false;
    }
    if (type.m_Form == Type::Form::Parameter)
    {
        return true;
    }
    if (type.m_Element != nullptr && ContainsGenericParam(*type.m_Element, visited))
    {
        return true;
    }
    if (type.m_Error != nullptr && ContainsGenericParam(*type.m_Error, visited))
    {
        return true;
    }
    if (type.m_Params != nullptr)
    {
        for (const auto& param : *type.m_Params)
        {
            if (ContainsGenericParam(param, visited))
            {
                return true;
            }
        }
    }
    if (type.m_Args != nullptr)
    {
        for (const auto& arg : *type.m_Args)
        {
            if (!arg.m_Value && ContainsGenericParam(arg.m_Type, visited))
            {
                return true;
            }
        }
    }
    return false;
}

auto IsPrimitiveCopyName(std::string_view name) -> bool
{
    static constexpr std::array<std::string_view, 35> k_Names = {
        "bool",   "char",   "void",    "never",      "i8",          "i16",     "i32",      "i64",      "i128",
        "isize",  "u8",     "u16",     "u32",        "u64",         "u128",    "usize",    "f16",      "bf16",
        "f32",    "f64",    "c_bool",  "c_char",     "c_schar",     "c_uchar", "c_short",  "c_ushort", "c_int",
        "c_uint", "c_long", "c_ulong", "c_longlong", "c_ulonglong", "c_float", "c_double", "c_size",
    };
    if (name == "c_ssize" || name == "c_ptrdiff")
    {
        return true;
    }
    return std::find(k_Names.begin(), k_Names.end(), name) != k_Names.end();
}

auto ClassifyParamMode(const Type& type) -> std::string
{
    if (type.m_Form == Type::Form::SharedReference)
    {
        return "shared_borrow";
    }
    if (type.m_Form == Type::Form::MutableReference)
    {
        return "exclusive_borrow";
    }
    if (type.Pointer())
    {
        return "raw_pointer";
    }
    return "by_value";
}

auto ClassifyParamTransfer(const Type& type) -> std::string
{
    if (type.Slice() && type.m_Form == Type::Form::SharedReference)
    {
        return "copy";
    }
    if (type.Reference())
    {
        return "borrow";
    }
    if (type.Pointer() || type.FnPointer())
    {
        return "copy";
    }
    if (type.m_Form == Type::Form::Owner)
    {
        return "move";
    }
    std::unordered_set<const Type*> visited;
    if (ContainsGenericParam(type, visited))
    {
        return "depends_on_type";
    }
    if (type.m_Form == Type::Form::Named)
    {
        if (IsPrimitiveCopyName(type.m_Name.Str()) || type.StringView() || type.CString() || type.Simd())
        {
            return "copy";
        }
        if (type.m_Traits != nullptr && type.m_Traits->m_Copyable)
        {
            return "copy";
        }
        return "move";
    }
    if (type.Copyable())
    {
        return "copy";
    }
    return "move";
}

auto FormatGenericParam(const GenericParam& gp) -> std::string
{
    std::string out;
    if (gp.m_ConstType.HasValue())
    {
        out = "const " + gp.m_Name + ": " + DisplayType(*gp.m_ConstType);
        return out;
    }
    if (gp.m_Linear)
    {
        out += "linear ";
    }
    if (gp.m_Ref)
    {
        out += "ref ";
    }
    out += gp.m_Name;
    if (!gp.m_Bounds.empty())
    {
        out += ": ";
        for (size_t i = 0; i < gp.m_Bounds.size(); ++i)
        {
            if (i > 0)
            {
                out += " + ";
            }
            out += gp.m_Bounds[i];
        }
    }
    if (gp.m_DefaultType.HasValue())
    {
        out += " = " + DisplayType(*gp.m_DefaultType);
    }
    return out;
}

auto FormatGenericsList(const std::vector<GenericParam>& generics) -> std::vector<std::string>
{
    std::vector<std::string> out;
    out.reserve(generics.size());
    for (const auto& gp : generics)
    {
        out.push_back(FormatGenericParam(gp));
    }
    return out;
}

auto FormatGenericsSuffix(const std::vector<std::string>& generics) -> std::string
{
    if (generics.empty())
    {
        return {};
    }
    std::string out = "<";
    for (size_t i = 0; i < generics.size(); ++i)
    {
        if (i > 0)
        {
            out += ", ";
        }
        out += generics[i];
    }
    out += '>';
    return out;
}

auto FormatTargets(const std::vector<TargetPredicate>& predicates) -> std::vector<std::string>
{
    std::vector<std::string> out;
    out.reserve(predicates.size());
    for (const auto& pred : predicates)
    {
        out.push_back(TargetConditionText(pred));
    }
    return out;
}

auto ApplyDoc(std::string_view sourceText, Span docSpan, SymbolRecord& rec) -> void
{
    if (docSpan.m_End <= docSpan.m_Start || docSpan.m_End > sourceText.size())
    {
        return;
    }
    const auto k_Comment = Doc::ParseDocComment(sourceText, docSpan);
    rec.m_Summary = k_Comment.m_Summary;
    rec.m_Doc = k_Comment.m_Body;
}

auto ExtractContractFact(const Program& program, const Unit& unit, const Function& fn, Doc::ContractIndex& contracts,
                         bool signatureOnly) -> ContractFact
{
    const bool k_UseSignature = signatureOnly || fn.m_Builtin || fn.m_CAbi == Function::CAbi::Extern;
    const Doc::ContractCard k_Card =
        k_UseSignature ? Doc::DeriveSignatureContract(program, fn) : Doc::DeriveContract(program, unit, fn, &contracts);
    ContractFact fact;
    fact.m_Provenance = k_UseSignature ? "signature" : "body";
    fact.m_Alloc = Doc::ContractLevelName(k_Card.m_Alloc);
    fact.m_Panics = Doc::ContractLevelName(k_Card.m_Panics);
    fact.m_Blocks = Doc::ContractLevelName(k_Card.m_Blocks);
    fact.m_Thread = Doc::ThreadContractName(k_Card.m_Thread);
    return fact;
}

auto BuildFunctionSignature(const SymbolRecord& rec, const Function& fn, bool isPublic) -> std::string
{
    std::string sig;
    if (isPublic)
    {
        sig += "pub ";
    }
    if (fn.m_CAbi == Function::CAbi::Extern)
    {
        sig += "extern C ";
    }
    else if (fn.m_CAbi == Function::CAbi::Export)
    {
        sig += "export C ";
    }
    if (rec.m_Unsafe && fn.m_CAbi != Function::CAbi::Extern)
    {
        sig += "unsafe ";
    }
    if (rec.m_Const)
    {
        sig += "const ";
    }
    if (rec.m_Async)
    {
        sig += "async ";
    }
    if (rec.m_Kind == "destructor")
    {
        sig += "drop fn ";
        sig += rec.m_Owner.value_or(rec.m_Name);
    }
    else
    {
        sig += "fn ";
        if (rec.m_Owner.has_value())
        {
            sig += *rec.m_Owner;
            sig += rec.m_Associated ? "::" : ".";
        }
        sig += rec.m_Name;
    }
    sig += FormatGenericsSuffix(rec.m_Generics);
    sig += '(';
    bool first = true;
    if (rec.m_Receiver.has_value())
    {
        if (rec.m_Receiver->m_Pinned)
        {
            sig += "pin ";
        }
        sig += "self: ";
        sig += rec.m_Receiver->m_Type;
        first = false;
    }
    for (const auto& param : rec.m_Parameters)
    {
        if (!first)
        {
            sig += ", ";
        }
        first = false;
        if (param.m_Pinned)
        {
            sig += "pin ";
        }
        if (param.m_Params)
        {
            sig += "params ";
        }
        sig += param.m_Name;
        sig += ": ";
        sig += param.m_Type;
        if (param.m_Default.has_value() && !param.m_Default->m_Spelling.empty())
        {
            sig += " = ";
            sig += param.m_Default->m_Spelling;
        }
    }
    if (fn.m_CVariadic)
    {
        if (!first)
        {
            sig += ", ";
        }
        sig += "...";
    }
    sig += ')';
    if (rec.m_ReturnType.has_value())
    {
        sig += ": ";
        sig += *rec.m_ReturnType;
    }
    if (rec.m_Fails.has_value())
    {
        sig += " fails ";
        sig += *rec.m_Fails;
    }
    return sig;
}

auto ShouldIndexUnit(const Unit& unit, const ExtractOptions& opts, bool anyShippedStd,
                     std::optional<std::string_view> entryPackageId) -> bool
{
    if (unit.m_Module.m_Inactive || unit.m_Source == nullptr)
    {
        return false;
    }
    if (unit.m_Module.m_Name == k_DriverModuleName || unit.m_Source->m_Path == k_DriverVirtualPath)
    {
        return false;
    }
    if (opts.m_StdMode)
    {
        if (anyShippedStd)
        {
            return unit.m_ShippedStd;
        }
        return unit.m_Module.m_Name == "std" || unit.m_Module.m_Name.starts_with("std.");
    }
    if (unit.m_ShippedStd)
    {
        return false;
    }
    if (entryPackageId.has_value() && unit.m_PackageId != *entryPackageId)
    {
        return false;
    }
    return true;
}

auto SourceTextForUnit(const Unit& unit) -> std::string_view
{
    return unit.m_Source != nullptr ? std::string_view(unit.m_Source->m_Text) : std::string_view{};
}

auto IsPublicOwnerInModule(const Module& mod, const std::string& ownerName) -> std::optional<bool>
{
    for (const auto& s : mod.m_Structures)
    {
        if (s.m_Name == ownerName)
        {
            return s.m_PublicSymbol && !mod.IsStdOnly(s.m_Name) && !mod.IsPkgOnly(s.m_Name) &&
                   s.m_InstanceOf == nullptr && s.m_Closure == nullptr && s.m_AsyncFn == nullptr && !s.m_Tuple &&
                   !s.m_Poisoned && !s.m_Placeholder && !IsHiddenName(s.m_Name);
        }
    }
    for (const auto& e : mod.m_Enumerations)
    {
        if (e.m_Name == ownerName)
        {
            return e.m_PublicSymbol && !mod.IsStdOnly(e.m_Name) && !mod.IsPkgOnly(e.m_Name) &&
                   e.m_InstanceOf == nullptr && !e.m_Poisoned && !e.m_Placeholder && !IsHiddenName(e.m_Name);
        }
    }
    for (const auto& i : mod.m_Interfaces)
    {
        if (i.m_Name == ownerName)
        {
            return i.m_PublicSymbol && !mod.IsStdOnly(i.m_Name) && !mod.IsPkgOnly(i.m_Name) && !i.m_Poisoned &&
                   !i.m_Placeholder && !IsHiddenName(i.m_Name);
        }
    }
    return std::nullopt;
}

auto FindUnitIndexByModuleName(const Program& program, std::string_view moduleName) -> std::optional<size_t>
{
    if (moduleName.empty())
    {
        return std::nullopt;
    }
    for (size_t i = 0; i < program.m_Units.size(); ++i)
    {
        if (program.m_Units[i] != nullptr && program.m_Units[i]->m_Module.m_Name == moduleName)
        {
            return i;
        }
    }
    return std::nullopt;
}

auto FindModuleByName(const Program& program, std::string_view moduleName) -> const Module*
{
    const auto k_Idx = FindUnitIndexByModuleName(program, moduleName);
    if (!k_Idx.has_value())
    {
        return nullptr;
    }
    return &program.m_Units[*k_Idx]->m_Module;
}

auto IsDeclaredNamePublic(const Module& mod, std::string_view name) -> bool
{
    return !mod.IsStdOnly(name) && !mod.IsPkgOnly(name);
}

auto IsStructurePublic(const Program& program, const Structure& s) -> bool
{
    if (!s.m_PublicSymbol || s.m_InstanceOf != nullptr || s.m_Closure != nullptr || s.m_AsyncFn != nullptr ||
        s.m_Tuple || s.m_Poisoned || s.m_Placeholder || IsHiddenName(s.m_Name))
    {
        return false;
    }
    if (const Module* defMod = FindModuleByName(program, s.m_ModuleName))
    {
        return IsDeclaredNamePublic(*defMod, s.m_Name);
    }
    return true;
}

auto IsEnumerationPublic(const Program& program, const Enumeration& e) -> bool
{
    if (!e.m_PublicSymbol || e.m_InstanceOf != nullptr || e.m_Poisoned || e.m_Placeholder || IsHiddenName(e.m_Name))
    {
        return false;
    }
    if (const Module* defMod = FindModuleByName(program, e.m_ModuleName))
    {
        return IsDeclaredNamePublic(*defMod, e.m_Name);
    }
    return true;
}

auto IsInterfacePublicInProgram(const Program& program, const Interface* iface) -> bool
{
    if (iface == nullptr || !iface->m_PublicSymbol || iface->m_Poisoned || iface->m_Placeholder ||
        IsHiddenName(iface->m_Name))
    {
        return false;
    }
    if (const Module* ifaceMod = FindModuleByName(program, iface->m_ModuleName))
    {
        return IsDeclaredNamePublic(*ifaceMod, iface->m_Name);
    }
    return true;
}

auto ResolveInterfaceInProgram(const Program& program, const Unit& localUnit, const Type& qualifier) -> const Interface*
{
    const std::string& raw = qualifier.m_Name.Str();
    if (raw.empty())
    {
        return nullptr;
    }
    for (const auto& iface : localUnit.m_Module.m_Interfaces)
    {
        if (iface.m_Name == raw)
        {
            return &iface;
        }
    }
    if (const auto k_SymIt = localUnit.m_ImportedSymbols.find(raw);
        k_SymIt != localUnit.m_ImportedSymbols.end() &&
        k_SymIt->second.m_Kind == Unit::ImportedSymbol::Kind::Interface &&
        k_SymIt->second.m_Unit < program.m_Units.size() && program.m_Units[k_SymIt->second.m_Unit] != nullptr)
    {
        const Module& targetMod = program.m_Units[k_SymIt->second.m_Unit]->m_Module;
        for (const auto& iface : targetMod.m_Interfaces)
        {
            if (iface.m_Name == k_SymIt->second.m_Name)
            {
                return &iface;
            }
        }
    }
    const size_t k_Dot = raw.rfind('.');
    if (k_Dot != std::string::npos)
    {
        const std::string_view k_ModName(raw.data(), k_Dot);
        const std::string_view k_IfaceName(raw.data() + k_Dot + 1, raw.size() - k_Dot - 1);
        if (const Module* mod = FindModuleByName(program, k_ModName))
        {
            for (const auto& iface : mod->m_Interfaces)
            {
                if (iface.m_Name == k_IfaceName)
                {
                    return &iface;
                }
            }
        }
        if (const auto k_ImpIt = localUnit.m_Imports.find(std::string(k_ModName));
            k_ImpIt != localUnit.m_Imports.end() && k_ImpIt->second < program.m_Units.size() &&
            program.m_Units[k_ImpIt->second] != nullptr)
        {
            const Module& mod = program.m_Units[k_ImpIt->second]->m_Module;
            for (const auto& iface : mod.m_Interfaces)
            {
                if (iface.m_Name == k_IfaceName)
                {
                    return &iface;
                }
            }
        }
    }
    return nullptr;
}

auto PublicInterfaceQualifierText(const Program& program, const Unit& localUnit, const Type& qualifier)
    -> std::optional<std::string>
{
    const Interface* iface = ResolveInterfaceInProgram(program, localUnit, qualifier);
    if (!IsInterfacePublicInProgram(program, iface))
    {
        return std::nullopt;
    }
    return QualifierText(qualifier);
}

auto FindOwnerUnitIndex(const Program& program, const Unit& currentUnit, size_t currentUnitIdx, const Function* fn,
                        const std::string& ownerName) -> std::optional<size_t>
{
    if (IsPublicOwnerInModule(currentUnit.m_Module, ownerName).has_value())
    {
        return currentUnitIdx;
    }
    if (fn != nullptr && fn->m_ReceiverPath.HasValue())
    {
        const std::string& rpath = fn->m_ReceiverPath->m_Name.Str();
        const size_t k_Dot = rpath.rfind('.');
        if (k_Dot != std::string::npos)
        {
            const std::string_view k_ModName(rpath.data(), k_Dot);
            if (const auto k_Idx = FindUnitIndexByModuleName(program, k_ModName))
            {
                return k_Idx;
            }
            if (const auto k_ImpIt = currentUnit.m_Imports.find(std::string(k_ModName));
                k_ImpIt != currentUnit.m_Imports.end() && k_ImpIt->second < program.m_Units.size())
            {
                return k_ImpIt->second;
            }
        }
    }
    if (const auto k_SymIt = currentUnit.m_ImportedSymbols.find(ownerName);
        k_SymIt != currentUnit.m_ImportedSymbols.end())
    {
        const auto k_Kind = k_SymIt->second.m_Kind;
        if ((k_Kind == Unit::ImportedSymbol::Kind::Structure || k_Kind == Unit::ImportedSymbol::Kind::Enumeration ||
             k_Kind == Unit::ImportedSymbol::Kind::Interface || k_Kind == Unit::ImportedSymbol::Kind::Alias) &&
            k_SymIt->second.m_Unit < program.m_Units.size())
        {
            return k_SymIt->second.m_Unit;
        }
    }
    if (fn != nullptr && fn->m_MethodType.HasValue())
    {
        const Type* cur = &(*fn->m_MethodType);
        while (cur != nullptr && cur->Reference())
        {
            cur = cur->m_Element.get();
        }
        if (cur != nullptr && cur->m_Form == Type::Form::Named)
        {
            const std::string& tname = cur->m_Name.Str();
            if (const size_t k_Dot = tname.rfind('.'); k_Dot != std::string::npos)
            {
                if (const auto k_Idx = FindUnitIndexByModuleName(program, std::string_view(tname.data(), k_Dot)))
                {
                    return k_Idx;
                }
            }
        }
    }
    if (program.m_Structures != nullptr)
    {
        const std::string k_LocalKey = currentUnit.m_Module.m_Name + "." + ownerName;
        if (const auto k_It = program.m_Structures->find(k_LocalKey);
            k_It != program.m_Structures->end() && k_It->second != nullptr)
        {
            if (const auto k_Idx = FindUnitIndexByModuleName(program, k_It->second->m_ModuleName))
            {
                return k_Idx;
            }
        }
    }
    if (program.m_Enumerations != nullptr)
    {
        const std::string k_LocalKey = currentUnit.m_Module.m_Name + "." + ownerName;
        if (const auto k_It = program.m_Enumerations->find(k_LocalKey);
            k_It != program.m_Enumerations->end() && k_It->second != nullptr)
        {
            if (const auto k_Idx = FindUnitIndexByModuleName(program, k_It->second->m_ModuleName))
            {
                return k_Idx;
            }
        }
    }
    for (const auto& [k_Alias, k_UnitIdx] : currentUnit.m_Imports)
    {
        if (k_UnitIdx < program.m_Units.size() && program.m_Units[k_UnitIdx] != nullptr &&
            IsPublicOwnerInModule(program.m_Units[k_UnitIdx]->m_Module, ownerName).has_value())
        {
            return k_UnitIdx;
        }
    }
    return std::nullopt;
}

auto FindOwnerStructure(const Program& program, const Module& localMod, const std::string& ownerName)
    -> const Structure*
{
    for (const auto& s : localMod.m_Structures)
    {
        if (s.m_Name == ownerName)
        {
            return &s;
        }
    }
    if (program.m_Structures != nullptr)
    {
        const std::string k_LocalKey = localMod.m_Name + "." + ownerName;
        if (const auto k_It = program.m_Structures->find(k_LocalKey); k_It != program.m_Structures->end())
        {
            return k_It->second;
        }
        if (const auto k_It = program.m_Structures->find(ownerName); k_It != program.m_Structures->end())
        {
            return k_It->second;
        }
    }
    return nullptr;
}

auto IsPublicOwnerInProgram(const Program& program, const Module& localMod, const std::string& ownerName) -> bool
{
    if (const auto k_Local = IsPublicOwnerInModule(localMod, ownerName); k_Local.has_value())
    {
        return *k_Local;
    }
    if (const Structure* ownerStruct = FindOwnerStructure(program, localMod, ownerName))
    {
        return IsStructurePublic(program, *ownerStruct);
    }
    if (program.m_Enumerations != nullptr)
    {
        const std::string k_LocalKey = localMod.m_Name + "." + ownerName;
        auto it = program.m_Enumerations->find(k_LocalKey);
        if (it == program.m_Enumerations->end())
        {
            it = program.m_Enumerations->find(ownerName);
        }
        if (it != program.m_Enumerations->end() && it->second != nullptr)
        {
            return IsEnumerationPublic(program, *it->second);
        }
    }
    return false;
}

auto IsFieldPublicOnOwner(const Structure* owner, const std::string& fieldName) -> bool
{
    if (owner == nullptr || fieldName.empty())
    {
        return false;
    }
    for (const auto& field : owner->m_Fields)
    {
        if (field.m_Name == fieldName)
        {
            return field.m_PublicSymbol && !field.m_PackageOnly;
        }
    }
    return false;
}

auto IsFunctionSkipped(const Program& program, const Unit& unit, size_t unitIdx, const Function& f,
                       bool requirePublicOwner) -> bool
{
    const Module& mod = unit.m_Module;
    if (f.m_Test || f.m_Bench || f.m_Closure || f.m_Instance || f.m_DefaultBodyTemplate || f.m_Poisoned ||
        f.m_Placeholder || f.m_AsyncBody != nullptr || f.m_DynInterface != nullptr)
    {
        return true;
    }
    if (!f.m_DestructorTarget.empty())
    {
        const std::string& owner = f.m_DestructorTarget;
        if (f.m_PackageOnly || mod.IsStdOnly(f.m_Name) || mod.IsPkgOnly(f.m_Name) || mod.IsStdOnly(owner) ||
            mod.IsPkgOnly(owner) || IsHiddenName(owner))
        {
            return true;
        }
        if (requirePublicOwner)
        {
            if (const auto k_OwnerUnit = FindOwnerUnitIndex(program, unit, unitIdx, &f, owner))
            {
                const auto k_Pub = IsPublicOwnerInModule(program.m_Units[*k_OwnerUnit]->m_Module, owner);
                return !k_Pub.has_value() || !*k_Pub;
            }
            return !IsPublicOwnerInProgram(program, mod, owner);
        }
        return false;
    }
    if (!f.m_PublicSymbol || f.m_PackageOnly)
    {
        return true;
    }
    if (mod.IsStdOnly(f.m_Name) || mod.IsPkgOnly(f.m_Name))
    {
        return true;
    }
    if (IsHiddenName(f.m_Name))
    {
        return true;
    }
    if (const size_t k_Dot = f.m_Name.find('.'); k_Dot != std::string::npos)
    {
        const std::string k_Owner = f.m_Name.substr(0, k_Dot);
        if (mod.IsStdOnly(k_Owner) || mod.IsPkgOnly(k_Owner) || IsHiddenName(k_Owner))
        {
            return true;
        }
        if (requirePublicOwner && !f.m_SealedBuiltin)
        {
            if (const auto k_OwnerUnit = FindOwnerUnitIndex(program, unit, unitIdx, &f, k_Owner))
            {
                const auto k_Pub = IsPublicOwnerInModule(program.m_Units[*k_OwnerUnit]->m_Module, k_Owner);
                if (!k_Pub.has_value() || !*k_Pub)
                {
                    return true;
                }
            }
            else if (!IsPublicOwnerInProgram(program, mod, k_Owner))
            {
                return true;
            }
        }
    }
    return false;
}

using ItemKey = std::tuple<size_t, std::string, std::string>; // (defUnitIdx, itemGroup, itemName)

struct PublicAlias
{
    std::string m_ModulePath;
    std::string m_ExportedName;

    [[nodiscard]]
    auto FullPath() const -> std::string
    {
        std::string out = m_ModulePath;
        out.append("::");
        out.append(m_ExportedName);
        return out;
    }
};

auto SortAndDedupeAliases(std::vector<PublicAlias>& aliases) -> void
{
    std::sort(aliases.begin(), aliases.end(),
              [](const PublicAlias& a, const PublicAlias& b)
              {
                  const std::string k_Fa = a.FullPath();
                  const std::string k_Fb = b.FullPath();
                  if (k_Fa != k_Fb)
                  {
                      return PublicPathLess(k_Fa, k_Fb);
                  }
                  return a.m_ModulePath < b.m_ModulePath;
              });
    aliases.erase(std::unique(aliases.begin(), aliases.end(),
                              [](const PublicAlias& a, const PublicAlias& b)
                              {
                                  return a.m_ModulePath == b.m_ModulePath && a.m_ExportedName == b.m_ExportedName;
                              }),
                  aliases.end());
}

auto ImportedKindToGroup(Unit::ImportedSymbol::Kind kind) -> std::string
{
    switch (kind)
    {
    case Unit::ImportedSymbol::Kind::Structure:
    case Unit::ImportedSymbol::Kind::Enumeration:
    case Unit::ImportedSymbol::Kind::Interface:
    case Unit::ImportedSymbol::Kind::Alias:
        return "type";
    case Unit::ImportedSymbol::Kind::Function:
        return "fn";
    case Unit::ImportedSymbol::Kind::Constant:
        return "const";
    case Unit::ImportedSymbol::Kind::Static:
        return "global";
    }
    return "type";
}

auto IsExportedItemPublic(const Module& mod, Unit::ImportedSymbol::Kind kind, std::string_view name) -> bool
{
    if (IsHiddenName(name) || !IsDeclaredNamePublic(mod, name))
    {
        return false;
    }
    switch (kind)
    {
    case Unit::ImportedSymbol::Kind::Structure:
        return std::any_of(mod.m_Structures.begin(), mod.m_Structures.end(),
                           [&](const Structure& s)
                           {
                               return s.m_Name == name && s.m_PublicSymbol && s.m_InstanceOf == nullptr &&
                                      s.m_Closure == nullptr && s.m_AsyncFn == nullptr && !s.m_Tuple && !s.m_Poisoned &&
                                      !s.m_Placeholder;
                           });
    case Unit::ImportedSymbol::Kind::Enumeration:
        return std::any_of(mod.m_Enumerations.begin(), mod.m_Enumerations.end(),
                           [&](const Enumeration& e)
                           {
                               return e.m_Name == name && e.m_PublicSymbol && e.m_InstanceOf == nullptr &&
                                      !e.m_Poisoned && !e.m_Placeholder;
                           });
    case Unit::ImportedSymbol::Kind::Interface:
        return std::any_of(mod.m_Interfaces.begin(), mod.m_Interfaces.end(),
                           [&](const Interface& i)
                           {
                               return i.m_Name == name && i.m_PublicSymbol && !i.m_Poisoned && !i.m_Placeholder;
                           });
    case Unit::ImportedSymbol::Kind::Alias:
        return std::any_of(mod.m_Aliases.begin(), mod.m_Aliases.end(),
                           [&](const TypeAlias& a)
                           {
                               return a.m_Name == name && a.m_PublicSymbol && !a.m_Poisoned && !a.m_Placeholder;
                           });
    case Unit::ImportedSymbol::Kind::Function:
        return std::any_of(mod.m_Functions.begin(), mod.m_Functions.end(),
                           [&](const Function& f)
                           {
                               return f.m_Name == name && f.m_PublicSymbol && !f.m_PackageOnly && !f.m_Test &&
                                      !f.m_Bench && !f.m_Closure && !f.m_Instance && !f.m_DefaultBodyTemplate &&
                                      !f.m_Poisoned && !f.m_Placeholder;
                           });
    case Unit::ImportedSymbol::Kind::Constant:
        return std::any_of(mod.m_Constants.begin(), mod.m_Constants.end(),
                           [&](const Constant& c)
                           {
                               return c.m_Name == name && c.m_PublicSymbol && !c.m_Poisoned && !c.m_Placeholder;
                           });
    case Unit::ImportedSymbol::Kind::Static:
        return std::any_of(mod.m_Globals.begin(), mod.m_Globals.end(),
                           [&](const GlobalDeclaration& g)
                           {
                               return g.m_Name == name && g.m_PublicSymbol && !g.m_Poisoned;
                           });
    }
    return false;
}

struct ReexportGraph
{
    std::map<ItemKey, std::vector<PublicAlias>> m_ItemAliases;
    std::map<size_t, std::vector<std::string>> m_ModuleAliases;

    void AddItemAlias(size_t defUnit, const std::string& group, const std::string& name, const std::string& modPath,
                      const std::string& exportedName)
    {
        auto& vec = m_ItemAliases[ItemKey{defUnit, group, name}];
        const bool k_Exists = std::any_of(vec.begin(), vec.end(),
                                          [&](const PublicAlias& a)
                                          {
                                              return a.m_ModulePath == modPath && a.m_ExportedName == exportedName;
                                          });
        if (!k_Exists)
        {
            vec.push_back(PublicAlias{modPath, exportedName});
        }
    }

    [[nodiscard]]
    auto AliasesForItem(size_t defUnit, const std::string& defModPath, const std::string& group,
                        const std::string& name) const -> std::vector<PublicAlias>
    {
        std::vector<PublicAlias> aliases;
        aliases.push_back(PublicAlias{defModPath, name});
        if (const auto k_It = m_ItemAliases.find(ItemKey{defUnit, group, name}); k_It != m_ItemAliases.end())
        {
            aliases.insert(aliases.end(), k_It->second.begin(), k_It->second.end());
        }
        SortAndDedupeAliases(aliases);
        return aliases;
    }

    [[nodiscard]]
    auto AliasesForOwner(size_t defUnit, const std::string& defModPath, const std::string& ownerName) const
        -> std::vector<PublicAlias>
    {
        return AliasesForItem(defUnit, defModPath, "type", ownerName);
    }
};

auto BuildReexportGraph(const Program& program, const std::vector<size_t>& indexedUnits) -> ReexportGraph
{
    ReexportGraph graph;
    const std::unordered_set<size_t> k_IndexedSet(indexedUnits.begin(), indexedUnits.end());
    std::map<std::string, size_t> unitByDotted;
    for (const size_t k_Idx : indexedUnits)
    {
        const Unit& unit = *program.m_Units[k_Idx];
        unitByDotted.emplace(unit.m_Module.m_Name, k_Idx);
        graph.m_ModuleAliases[k_Idx].push_back(Doc::SpellModule(unit.m_Module.m_Name));
    }

    // Collect direct `pub import` symbol re-exports from `m_ImportedSymbols`.
    for (const size_t k_Idx : indexedUnits)
    {
        const Unit& unit = *program.m_Units[k_Idx];
        const std::string k_ModPath = Doc::SpellModule(unit.m_Module.m_Name);
        for (const auto& [k_LocalName, k_Sym] : unit.m_ImportedSymbols)
        {
            if (!k_Sym.m_Reexported || k_Sym.m_Unit >= program.m_Units.size())
            {
                continue;
            }
            if (!k_IndexedSet.contains(k_Sym.m_Unit))
            {
                continue;
            }
            const Module& targetMod = program.m_Units[k_Sym.m_Unit]->m_Module;
            if (!IsExportedItemPublic(targetMod, k_Sym.m_Kind, k_Sym.m_Name))
            {
                continue;
            }
            const std::string& exportedName = k_LocalName.empty() ? k_Sym.m_Name : k_LocalName;
            graph.AddItemAlias(k_Sym.m_Unit, ImportedKindToGroup(k_Sym.m_Kind), k_Sym.m_Name, k_ModPath, exportedName);
        }
    }

    // Inspect `m_Imports` where `m_PublicSymbol == true` for module/symbol re-exports
    // not already captured in `m_ImportedSymbols`.
    for (const size_t k_Idx : indexedUnits)
    {
        const Unit& unit = *program.m_Units[k_Idx];
        const std::string k_ModPath = Doc::SpellModule(unit.m_Module.m_Name);
        for (const auto& imp : unit.m_Module.m_Imports)
        {
            if (!imp.m_PublicSymbol || imp.m_Path.empty())
            {
                continue;
            }
            const std::string k_Dotted = DottedFromColon(imp.m_Path);
            if (const auto k_ModIt = unitByDotted.find(k_Dotted); k_ModIt != unitByDotted.end())
            {
                if (!program.m_Units[k_ModIt->second]->m_Module.m_Inactive)
                {
                    auto& aliases = graph.m_ModuleAliases[k_ModIt->second];
                    if (std::find(aliases.begin(), aliases.end(), k_ModPath) == aliases.end())
                    {
                        aliases.push_back(k_ModPath);
                    }
                }
                continue;
            }
            const size_t k_Dot = k_Dotted.rfind('.');
            if (k_Dot == std::string::npos)
            {
                continue;
            }
            const std::string k_ParentMod = k_Dotted.substr(0, k_Dot);
            const std::string k_ItemName = k_Dotted.substr(k_Dot + 1);
            const auto k_ParentIt = unitByDotted.find(k_ParentMod);
            if (k_ParentIt == unitByDotted.end())
            {
                continue;
            }
            const size_t k_TargetUnit = k_ParentIt->second;
            const Module& targetMod = program.m_Units[k_TargetUnit]->m_Module;
            const std::string& exportedName = imp.m_Alias.empty() ? k_ItemName : imp.m_Alias;
            if (IsExportedItemPublic(targetMod, Unit::ImportedSymbol::Kind::Structure, k_ItemName) ||
                IsExportedItemPublic(targetMod, Unit::ImportedSymbol::Kind::Enumeration, k_ItemName) ||
                IsExportedItemPublic(targetMod, Unit::ImportedSymbol::Kind::Interface, k_ItemName) ||
                IsExportedItemPublic(targetMod, Unit::ImportedSymbol::Kind::Alias, k_ItemName))
            {
                graph.AddItemAlias(k_TargetUnit, "type", k_ItemName, k_ModPath, exportedName);
            }
            if (IsExportedItemPublic(targetMod, Unit::ImportedSymbol::Kind::Function, k_ItemName))
            {
                graph.AddItemAlias(k_TargetUnit, "fn", k_ItemName, k_ModPath, exportedName);
            }
            if (IsExportedItemPublic(targetMod, Unit::ImportedSymbol::Kind::Constant, k_ItemName))
            {
                graph.AddItemAlias(k_TargetUnit, "const", k_ItemName, k_ModPath, exportedName);
            }
            if (IsExportedItemPublic(targetMod, Unit::ImportedSymbol::Kind::Static, k_ItemName))
            {
                graph.AddItemAlias(k_TargetUnit, "global", k_ItemName, k_ModPath, exportedName);
            }
        }
    }

    for (auto& [k_Key, vec] : graph.m_ItemAliases)
    {
        SortAndDedupeAliases(vec);
    }
    for (auto& [k_Key, vec] : graph.m_ModuleAliases)
    {
        SortAndDedupePaths(vec);
    }
    return graph;
}

auto FindConformanceInterfaceMap(const Program& program) -> std::unordered_map<const Function*, std::string>
{
    std::unordered_map<const Function*, std::string> out;
    for (const auto& [k_Key, k_Val] : program.m_ConformanceMethods)
    {
        const Interface* iface = std::get<0>(k_Key);
        const Function* method = k_Val.first;
        if (!IsInterfacePublicInProgram(program, iface) || method == nullptr)
        {
            continue;
        }
        if (out.find(method) == out.end())
        {
            out.emplace(method, iface->m_Name);
        }
    }
    return out;
}

auto FindDelegatedMap(const Module& mod) -> std::unordered_map<const Function*, const Module::DelegatedForwarder*>
{
    std::unordered_map<const Function*, const Module::DelegatedForwarder*> out;
    for (const auto& deleg : mod.m_DelegatedForwarders)
    {
        if (deleg.m_Method != nullptr)
        {
            out.emplace(deleg.m_Method, &deleg);
        }
    }
    return out;
}

auto AttachDocsToProgram(const Program& program) -> void
{
    for (const auto& unit : program.m_Units)
    {
        if (!unit || unit->m_Source == nullptr || unit->m_Module.m_Inactive)
        {
            continue;
        }
        if (unit->m_Module.m_Name == k_DriverModuleName || unit->m_Source->m_Path == k_DriverVirtualPath)
        {
            continue;
        }
        Source lexCopy;
        lexCopy.m_Path = unit->m_Source->m_Path;
        lexCopy.m_Text = unit->m_Source->m_Text;
        std::vector<Trivia> trivia;
        std::vector<Token> tokens;
        if (!TryLex(lexCopy, tokens, &trivia))
        {
            continue;
        }
        (void)Doc::AttachDocComments(lexCopy, tokens, trivia, unit->m_Module);
    }
}

auto PopulateFunctionFacts(const Program& program, const Unit& unit, const Function& fn, bool isRequirement,
                           std::string_view ownerName, const ExtractOptions& opts, Doc::ContractIndex& contracts,
                           SymbolRecord& rec) -> void
{
    const std::string_view k_SourceText = SourceTextForUnit(unit);
    const bool k_HasDot = fn.m_Name.find('.') != std::string::npos;
    const bool k_HasSelf = !fn.m_AssociatedSyntax && !fn.m_Parameters.empty() && fn.m_Parameters[0].m_Name == "self" &&
                           (isRequirement || k_HasDot || fn.m_Receiver);
    const size_t k_Offset = k_HasSelf ? 1 : 0;

    if (k_HasSelf)
    {
        const Parameter& selfParam = fn.m_Parameters[0];
        ReceiverFact recv;
        const bool k_Explicit = fn.m_WrittenReceiverMode == Function::WrittenReceiverMode::None ||
                                fn.m_WrittenReceiverMode == Function::WrittenReceiverMode::FieldView ||
                                selfParam.m_Pinning;
        recv.m_Origin = k_Explicit ? "explicit" : "implicit";
        recv.m_Type = DisplayType(selfParam.m_Type);
        if (fn.m_WrittenReceiverMode == Function::WrittenReceiverMode::FieldView || !fn.m_ReceiverViewEntries.empty())
        {
            recv.m_Mode = "field_view";
        }
        else if (selfParam.m_Type.m_Form == Type::Form::SharedReference)
        {
            recv.m_Mode = "shared_borrow";
        }
        else if (selfParam.m_Type.m_Form == Type::Form::MutableReference)
        {
            recv.m_Mode = "exclusive_borrow";
        }
        else
        {
            recv.m_Mode = "by_value";
        }
        recv.m_Pinned = selfParam.m_Pinning;
        recv.m_FieldView = fn.m_ReceiverViewEntries;
        rec.m_Receiver = std::move(recv);
    }

    ArityFact arity;
    size_t requiredDirect = 0;
    bool countingRequired = true;
    for (size_t pi = k_Offset; pi < fn.m_Parameters.size(); ++pi)
    {
        const Parameter& p = fn.m_Parameters[pi];
        ParameterFact pf;
        pf.m_Position = pi - k_Offset;
        pf.m_Name = p.m_Name;
        pf.m_Type = DisplayType(p.m_Type);
        pf.m_Mode = ClassifyParamMode(p.m_Type);
        pf.m_Transfer = ClassifyParamTransfer(p.m_Type);
        pf.m_Pinned = p.m_Pinning;
        pf.m_Params = p.m_Params;
        if (!isRequirement && p.m_HasDefault)
        {
            pf.m_Default = ExtractDefaultFact(k_SourceText, p, opts.m_TargetName);
            countingRequired = false;
        }
        if (p.m_Params)
        {
            arity.m_ParamsVariadic = true;
            arity.m_ParamsPosition = pf.m_Position;
            if (p.m_Type.m_Element != nullptr && p.m_Type.m_Element->m_Element != nullptr)
            {
                arity.m_ParamsElementType = DisplayType(*p.m_Type.m_Element->m_Element);
            }
            countingRequired = false;
        }
        if (countingRequired)
        {
            ++requiredDirect;
        }
        rec.m_Parameters.push_back(std::move(pf));
    }

    arity.m_Full = rec.m_Parameters.size();
    arity.m_RequiredDirect = requiredDirect;
    arity.m_CVariadic = fn.m_CVariadic;
    rec.m_Arity = std::move(arity);

    if (fn.m_Result.m_Form == Type::Form::Result)
    {
        if (fn.m_Result.m_Element != nullptr && fn.m_Result.m_Element->m_Name != "void" &&
            !fn.m_Result.m_Element->m_Name.Str().empty())
        {
            rec.m_ReturnType = DisplayType(*fn.m_Result.m_Element);
        }
        if (fn.m_Result.m_Error != nullptr)
        {
            rec.m_Fails = DisplayType(*fn.m_Result.m_Error);
        }
    }
    else if (fn.m_NeverResult)
    {
        rec.m_ReturnType = "never";
    }
    else if (fn.m_Result.m_Name != "void" && !fn.m_Result.m_Name.Str().empty())
    {
        rec.m_ReturnType = DisplayType(fn.m_Result);
    }
    rec.m_FailsKnown = true;

    if (!fn.m_BorrowFrom.empty())
    {
        std::string fromSpec = fn.m_BorrowFrom;
        for (const auto& field : fn.m_BorrowFromFields)
        {
            fromSpec.push_back('.');
            fromSpec += field;
        }
        rec.m_From.push_back(std::move(fromSpec));
    }
    for (const auto& more : fn.m_BorrowFromMore)
    {
        rec.m_From.push_back(more);
    }

    rec.m_Generics = FormatGenericsList(fn.m_Generics);
    rec.m_Unsafe = fn.m_UnsafeFunction || fn.m_CAbi == Function::CAbi::Extern;
    rec.m_Async = fn.m_AsyncFunction;
    rec.m_Const = fn.m_ConstFn;
    rec.m_LinearConsumer = fn.m_LinearConsumer;
    rec.m_Builtin = fn.m_Builtin || fn.m_SealedBuiltin;
    rec.m_Associated =
        !isRequirement && !ownerName.empty() && fn.m_DestructorTarget.empty() && (fn.m_AssociatedSyntax || !k_HasSelf);
    rec.m_Contract = ExtractContractFact(program, unit, fn, contracts, opts.m_SignatureContractsOnly || isRequirement);
    rec.m_Targets = FormatTargets(fn.m_TargetConditions);
    rec.m_Signature = BuildFunctionSignature(rec, fn, fn.m_DestructorTarget.empty());
}

auto MakeSourceLoc(const Unit& unit, Span span, const Fs::path& packageRoot) -> SourceLocFact
{
    SourceLocFact loc;
    loc.m_Path = RelativeSourcePath(unit, packageRoot);
    if (unit.m_Source != nullptr)
    {
        loc.m_Line = static_cast<uint32_t>(unit.m_Source->Locate(span).m_Start.first);
    }
    return loc;
}

auto MakeStableId(const std::string& pkg, const std::string& defMod, const std::string& kind,
                  const std::optional<std::string>& owner, const std::string& name, const std::string& disambig)
    -> std::string
{
    return pkg + "|" + defMod + "|" + kind + "|" + owner.value_or("") + "|" + name + "|" + disambig;
}

auto MakeMemberPath(const std::string& ownerPath, const std::string& memberName, bool associated) -> std::string
{
    return ownerPath + (associated ? "::" : ".") + memberName;
}

auto ExtractTargetFileConditions(const Fs::path& absPath, LanguageMode mode, const BuildConfig& build,
                                 std::string& outStatus, std::string& outReason) -> bool
{
    const BoundedRead k_Read = ReadBounded(absPath, SourceSizeLimit());
    if (k_Read.m_Status != BoundedRead::Status::Ok)
    {
        outStatus = "unsupported";
        outReason = "unreadable or oversized source file";
        return false;
    }
    Source src;
    src.m_Path = absPath.string();
    src.m_Text = k_Read.m_Text;
    Module mod;
    ParseOptions parseOpts;
    parseOpts.m_LanguageMode = mode;
    if (!TryValidateLexParse(src, nullptr, parseOpts, mod))
    {
        outStatus = "unsupported";
        outReason = src.m_Diagnostics.empty() ? "parse failed" : src.m_Diagnostics.front().m_Message;
        return false;
    }
    if (!mod.m_TargetConditions.empty() && !EvaluateTarget(mod.m_TargetConditions, build))
    {
        outStatus = "conditionally_unavailable";
        std::string reason;
        for (size_t i = 0; i < mod.m_TargetConditions.size(); ++i)
        {
            if (i > 0)
            {
                reason += " && ";
            }
            reason += TargetConditionText(mod.m_TargetConditions[i]);
        }
        outReason = std::move(reason);
        return false;
    }
    outStatus = "active";
    outReason.clear();
    return true;
}

auto RelPathToModuleName(const std::string& relPosix) -> std::string
{
    std::string mod = relPosix;
    if (mod.size() > 5 && mod.ends_with(".agni"))
    {
        mod.resize(mod.size() - 5);
    }
    std::replace(mod.begin(), mod.end(), '/', '.');
    return mod;
}

auto BuildDriverSourceText(const std::vector<std::string>& modules) -> std::string
{
    std::string text;
    text.reserve(modules.size() * 40 + 64);
    text += "module ";
    text += k_DriverModuleName;
    text += ";\n";
    for (size_t i = 0; i < modules.size(); ++i)
    {
        text += "import ";
        text += Doc::SpellModule(modules[i]);
        text += " as m_";
        text += std::to_string(i);
        text += ";\n";
    }
    return text;
}

struct SyntheticProgram
{
    std::unique_ptr<Source> m_Driver;
    Program m_Program;
};

auto RunSyntheticLoadAndCheck(const std::vector<std::string>& modules, const Fs::path& stdRoot,
                              const BuildConfig& build, bool partial) -> SyntheticProgram
{
    SyntheticProgram result;
    result.m_Driver = std::make_unique<Source>();
    result.m_Driver->m_Path = std::string(k_DriverVirtualPath);
    result.m_Driver->m_Text = BuildDriverSourceText(modules);
    Module driverMod;
    ParseOptions parseOpts;
    parseOpts.m_LanguageMode = LanguageMode::Beta2026;
    if (!TryValidateLexParse(*result.m_Driver, nullptr, parseOpts, driverMod))
    {
        return result;
    }
    const NullSourceProvider k_NullSources;
    result.m_Program =
        partial ? LoadProgramPartial(*result.m_Driver, std::move(driverMod), stdRoot, nullptr, build, k_NullSources)
                : LoadProgram(*result.m_Driver, std::move(driverMod), stdRoot, nullptr, build);
    Check(result.m_Program, false);
    AttachDocsToProgram(result.m_Program);
    return result;
}

auto UnitHasFatalDiagnostics(const Unit& unit) -> bool
{
    return unit.m_Source != nullptr && !unit.m_Source->m_Diagnostics.empty();
}

} // namespace

auto LocateStdlibRoot() -> std::optional<Fs::path>
{
    std::error_code ec;
    const auto& shipped = ShippedStdRoot();
    if (!shipped.empty() && Fs::is_directory(shipped / "std", ec) && !ec)
    {
        return shipped;
    }

    for (const char* envName : {"AGNI_STDLIB_ROOT", "AGNI_STDLIB_DIR"})
    {
        const auto k_Env = TryEnvironmentValue(envName);
        if (k_Env && k_Env->has_value() && !(*k_Env)->empty())
        {
            const Fs::path k_Cand{**k_Env};
            ec.clear();
            if (Fs::is_directory(k_Cand / "std", ec) && !ec)
            {
                ec.clear();
                const Fs::path k_Canon = Fs::canonical(k_Cand, ec);
                return ec ? k_Cand.lexically_normal() : k_Canon;
            }
            return std::nullopt;
        }
    }

    const auto k_Exe = TryExecutablePath();
    if (!k_Exe.has_value())
    {
        return std::nullopt;
    }
    const Fs::path k_ExeDir = k_Exe->parent_path();
    const std::array<Fs::path, 4> k_Candidates = {
        k_ExeDir / ".." / "share" / "agni" / "stdlib",
        k_ExeDir / ".." / "stdlib",
        k_ExeDir / ".." / ".." / "stdlib",
        k_ExeDir / ".." / ".." / ".." / "stdlib",
    };
    for (const auto& cand : k_Candidates)
    {
        ec.clear();
        if (Fs::is_directory(cand / "std", ec) && !ec)
        {
            ec.clear();
            const Fs::path k_Canon = Fs::canonical(cand, ec);
            return ec ? cand.lexically_normal() : k_Canon;
        }
    }
    return std::nullopt;
}

auto ExtractProgramSymbols(const Program& program, const ExtractOptions& opts) -> SymbolIndex
{
    SymbolIndex index;
    index.m_SchemaVersion = "1.0";
    index.m_Target = opts.m_TargetName.empty() && program.m_Target != nullptr && program.m_Target->m_Name != nullptr
                         ? std::string(program.m_Target->m_Name)
                         : opts.m_TargetName;
    index.m_LanguageMode = std::string(LanguageModeName(opts.m_LanguageMode));

    bool anyShippedStd = false;
    for (const auto& unitPtr : program.m_Units)
    {
        if (unitPtr != nullptr && unitPtr->m_ShippedStd)
        {
            anyShippedStd = true;
            break;
        }
    }

    std::optional<std::string_view> entryPackageId;
    if (!opts.m_StdMode && !program.m_Units.empty() && program.m_Units[0] != nullptr)
    {
        entryPackageId = std::string_view(program.m_Units[0]->m_PackageId);
    }

    std::vector<size_t> indexedUnits;
    indexedUnits.reserve(program.m_Units.size());
    for (size_t i = 0; i < program.m_Units.size(); ++i)
    {
        if (program.m_Units[i] != nullptr && ShouldIndexUnit(*program.m_Units[i], opts, anyShippedStd, entryPackageId))
        {
            indexedUnits.push_back(i);
        }
    }

    const ReexportGraph k_Reexports = BuildReexportGraph(program, indexedUnits);
    const auto k_ConformanceIfaces = FindConformanceInterfaceMap(program);
    Doc::ContractIndex contracts = Doc::BuildContractIndex(program);

    std::set<std::string> usedIds;
    const auto k_UniqueId = [&](const std::string& pkg, const std::string& defMod, const std::string& kind,
                                const std::optional<std::string>& owner, const std::string& name,
                                const std::string& disambig) -> std::string
    {
        std::string id = MakeStableId(pkg, defMod, kind, owner, name, disambig);
        if (usedIds.insert(id).second)
        {
            return id;
        }
        size_t n = 2;
        for (;;)
        {
            const std::string k_Next = disambig.empty() ? std::to_string(n) : (disambig + "#" + std::to_string(n));
            id = MakeStableId(pkg, defMod, kind, owner, name, k_Next);
            if (usedIds.insert(id).second)
            {
                return id;
            }
            ++n;
        }
    };

    const auto k_AppendRecord = [&](SymbolRecord rec)
    {
        index.m_Records.push_back(std::move(rec));
    };

    for (const size_t k_UnitIdx : indexedUnits)
    {
        const Unit& unit = *program.m_Units[k_UnitIdx];
        const Module& mod = unit.m_Module;
        const std::string k_DefModPath = Doc::SpellModule(mod.m_Name);
        const std::string_view k_SourceText = SourceTextForUnit(unit);
        const auto k_ModAliasesIt = k_Reexports.m_ModuleAliases.find(k_UnitIdx);
        const std::vector<std::string> k_ModAliases = k_ModAliasesIt != k_Reexports.m_ModuleAliases.end()
                                                          ? k_ModAliasesIt->second
                                                          : std::vector<std::string>{k_DefModPath};
        const std::string k_PrefModPath = k_ModAliases.empty() ? k_DefModPath : k_ModAliases.front();

        // Module record.
        {
            SymbolRecord modRec;
            modRec.m_Id = k_UniqueId(opts.m_PackageName, k_DefModPath, "module", std::nullopt, k_DefModPath, "");
            modRec.m_Package = opts.m_PackageName;
            modRec.m_Module = k_PrefModPath;
            modRec.m_Name = k_DefModPath;
            modRec.m_Kind = "module";
            modRec.m_Path = k_PrefModPath;
            modRec.m_Definition = k_DefModPath;
            modRec.m_PublicPaths = k_ModAliases;
            modRec.m_Imports = {"import " + k_PrefModPath + ";"};
            modRec.m_Signature = "module " + k_PrefModPath + ";";
            modRec.m_Targets = FormatTargets(mod.m_TargetConditions);
            ApplyDoc(k_SourceText, mod.m_Doc, modRec);
            if (!modRec.m_Targets.empty() || (unit.m_Source != nullptr && !unit.m_Source->m_Path.empty()))
            {
                modRec.m_Source = SourceLocFact{RelativeSourcePath(unit, opts.m_PackageRoot), 1};
            }
            k_AppendRecord(std::move(modRec));
        }

        // Structures and their public fields.
        for (const auto& s : mod.m_Structures)
        {
            if (!s.m_PublicSymbol || mod.IsStdOnly(s.m_Name) || mod.IsPkgOnly(s.m_Name) || s.m_InstanceOf != nullptr ||
                s.m_Closure != nullptr || s.m_AsyncFn != nullptr || s.m_Tuple || s.m_Poisoned || s.m_Placeholder ||
                IsHiddenName(s.m_Name))
            {
                continue;
            }
            const auto k_Aliases = k_Reexports.AliasesForOwner(k_UnitIdx, k_DefModPath, s.m_Name);
            const PublicAlias& prefAlias = k_Aliases.front();
            const std::string& prefMod = prefAlias.m_ModulePath;
            const std::string k_PrefPath = prefAlias.FullPath();
            const std::string k_DefPath = k_DefModPath + "::" + s.m_Name;
            std::vector<std::string> pubPaths;
            pubPaths.reserve(k_Aliases.size());
            for (const auto& alias : k_Aliases)
            {
                pubPaths.push_back(alias.FullPath());
            }
            SortAndDedupePaths(pubPaths);

            SymbolRecord sRec;
            sRec.m_Id = k_UniqueId(opts.m_PackageName, k_DefModPath, "struct", std::nullopt, s.m_Name, "");
            sRec.m_Package = opts.m_PackageName;
            sRec.m_Module = prefMod;
            sRec.m_Name = s.m_Name;
            sRec.m_Kind = "struct";
            sRec.m_Path = k_PrefPath;
            sRec.m_Definition = k_DefPath;
            sRec.m_PublicPaths = std::move(pubPaths);
            sRec.m_Imports = {"import " + k_PrefPath + ";"};
            sRec.m_Generics = FormatGenericsList(s.m_Generics);
            sRec.m_LinearType = s.m_Linear;
            sRec.m_Targets = FormatTargets(s.m_TargetConditions);
            sRec.m_Source = MakeSourceLoc(unit, s.m_Span, opts.m_PackageRoot);
            ApplyDoc(k_SourceText, s.m_Doc, sRec);
            std::string prefix = "pub ";
            if (s.m_Linear)
            {
                prefix += "linear ";
            }
            if (s.m_RefStruct)
            {
                prefix += "ref ";
            }
            if (s.m_CUnion)
            {
                prefix += "c union ";
            }
            else if (s.m_CEnum)
            {
                prefix += "c enum ";
            }
            else if (s.m_COpaque)
            {
                prefix += "c opaque ";
            }
            else if (s.m_CLayout)
            {
                prefix += "c struct ";
            }
            else if (s.m_Distinct)
            {
                prefix += "distinct ";
            }
            else
            {
                prefix += "struct ";
            }
            sRec.m_Signature = prefix + s.m_Name + FormatGenericsSuffix(sRec.m_Generics);
            k_AppendRecord(std::move(sRec));

            for (const auto& field : s.m_Fields)
            {
                if (!field.m_PublicSymbol || field.m_PackageOnly || mod.IsPkgOnly(s.m_Name + "." + field.m_Name) ||
                    mod.IsStdOnly(s.m_Name + "." + field.m_Name) || IsHiddenName(field.m_Name))
                {
                    continue;
                }
                std::vector<std::string> fieldPaths;
                fieldPaths.reserve(k_Aliases.size());
                for (const auto& alias : k_Aliases)
                {
                    std::string path = alias.FullPath();
                    path.push_back('.');
                    path.append(field.m_Name);
                    fieldPaths.push_back(std::move(path));
                }
                SortAndDedupePaths(fieldPaths);

                SymbolRecord fRec;
                fRec.m_Id = k_UniqueId(opts.m_PackageName, k_DefModPath, "field", s.m_Name, field.m_Name, "");
                fRec.m_Package = opts.m_PackageName;
                fRec.m_Module = prefMod;
                fRec.m_Owner = s.m_Name;
                fRec.m_Name = field.m_Name;
                fRec.m_Kind = "field";
                fRec.m_Path = k_PrefPath + "." + field.m_Name;
                fRec.m_Definition = k_DefPath + "." + field.m_Name;
                fRec.m_PublicPaths = std::move(fieldPaths);
                fRec.m_Imports = {"import " + k_PrefPath + ";"};
                fRec.m_ReturnType = DisplayType(field.m_Type);
                fRec.m_Signature = "pub " + field.m_Name + ": " + DisplayType(field.m_Type);
                fRec.m_Source = MakeSourceLoc(unit, field.m_Span, opts.m_PackageRoot);
                ApplyDoc(k_SourceText, field.m_Doc, fRec);
                k_AppendRecord(std::move(fRec));
            }
        }

        // Enums and their variants.
        for (const auto& e : mod.m_Enumerations)
        {
            if (!e.m_PublicSymbol || mod.IsStdOnly(e.m_Name) || mod.IsPkgOnly(e.m_Name) || e.m_InstanceOf != nullptr ||
                e.m_Poisoned || e.m_Placeholder || IsHiddenName(e.m_Name))
            {
                continue;
            }
            const auto k_Aliases = k_Reexports.AliasesForOwner(k_UnitIdx, k_DefModPath, e.m_Name);
            const PublicAlias& prefAlias = k_Aliases.front();
            const std::string& prefMod = prefAlias.m_ModulePath;
            const std::string k_PrefPath = prefAlias.FullPath();
            const std::string k_DefPath = k_DefModPath + "::" + e.m_Name;
            std::vector<std::string> pubPaths;
            pubPaths.reserve(k_Aliases.size());
            for (const auto& alias : k_Aliases)
            {
                pubPaths.push_back(alias.FullPath());
            }
            SortAndDedupePaths(pubPaths);

            SymbolRecord eRec;
            eRec.m_Id = k_UniqueId(opts.m_PackageName, k_DefModPath, "enum", std::nullopt, e.m_Name, "");
            eRec.m_Package = opts.m_PackageName;
            eRec.m_Module = prefMod;
            eRec.m_Name = e.m_Name;
            eRec.m_Kind = "enum";
            eRec.m_Path = k_PrefPath;
            eRec.m_Definition = k_DefPath;
            eRec.m_PublicPaths = std::move(pubPaths);
            eRec.m_Imports = {"import " + k_PrefPath + ";"};
            eRec.m_Generics = FormatGenericsList(e.m_Generics);
            eRec.m_LinearType = e.m_Linear;
            eRec.m_Targets = FormatTargets(e.m_TargetConditions);
            eRec.m_Source = MakeSourceLoc(unit, e.m_Span, opts.m_PackageRoot);
            ApplyDoc(k_SourceText, e.m_Doc, eRec);
            std::string sig = "pub ";
            if (e.m_Linear)
            {
                sig += "linear ";
            }
            if (e.m_RefEnum)
            {
                sig += "ref ";
            }
            sig += "enum " + e.m_Name + FormatGenericsSuffix(eRec.m_Generics);
            if (e.m_ReprType.HasValue())
            {
                sig += ": " + DisplayType(*e.m_ReprType);
            }
            eRec.m_Signature = std::move(sig);
            k_AppendRecord(std::move(eRec));

            for (const auto& variant : e.m_Variants)
            {
                if (variant.m_Inactive || IsHiddenName(variant.m_Name))
                {
                    continue;
                }
                std::vector<std::string> varPaths;
                varPaths.reserve(k_Aliases.size());
                for (const auto& alias : k_Aliases)
                {
                    std::string path = alias.FullPath();
                    path.append("::");
                    path.append(variant.m_Name);
                    varPaths.push_back(std::move(path));
                }
                SortAndDedupePaths(varPaths);

                SymbolRecord vRec;
                vRec.m_Id = k_UniqueId(opts.m_PackageName, k_DefModPath, "variant", e.m_Name, variant.m_Name, "");
                vRec.m_Package = opts.m_PackageName;
                vRec.m_Module = prefMod;
                vRec.m_Owner = e.m_Name;
                vRec.m_Name = variant.m_Name;
                vRec.m_Kind = "variant";
                vRec.m_Path = k_PrefPath + "::" + variant.m_Name;
                vRec.m_Definition = k_DefPath + "::" + variant.m_Name;
                vRec.m_PublicPaths = std::move(varPaths);
                vRec.m_Imports = {"import " + k_PrefPath + ";"};
                vRec.m_Associated = true;
                vRec.m_Targets = FormatTargets(variant.m_TargetConditions);
                vRec.m_Source = MakeSourceLoc(unit, variant.m_Span, opts.m_PackageRoot);
                ApplyDoc(k_SourceText, variant.m_Doc, vRec);
                std::string vsig = e.m_Name + "::" + variant.m_Name;
                if (!variant.m_Fields.empty())
                {
                    vsig += " { ";
                    for (size_t fi = 0; fi < variant.m_Fields.size(); ++fi)
                    {
                        if (fi > 0)
                        {
                            vsig += ", ";
                        }
                        vsig.append(variant.m_Fields[fi].m_Name);
                        vsig.append(": ");
                        vsig.append(DisplayType(variant.m_Fields[fi].m_Type));
                    }
                    vsig += " }";
                }
                if (variant.m_HasDiscriminant)
                {
                    vsig += " = " + WideDecimal(variant.m_DiscriminantValue);
                }
                vRec.m_Signature = std::move(vsig);
                k_AppendRecord(std::move(vRec));
            }
        }

        // Interfaces and their requirements.
        for (const auto& iface : mod.m_Interfaces)
        {
            if (!iface.m_PublicSymbol || mod.IsStdOnly(iface.m_Name) || mod.IsPkgOnly(iface.m_Name) ||
                iface.m_Poisoned || iface.m_Placeholder || IsHiddenName(iface.m_Name))
            {
                continue;
            }
            const auto k_Aliases = k_Reexports.AliasesForOwner(k_UnitIdx, k_DefModPath, iface.m_Name);
            const PublicAlias& prefAlias = k_Aliases.front();
            const std::string& prefMod = prefAlias.m_ModulePath;
            const std::string k_PrefPath = prefAlias.FullPath();
            const std::string k_DefPath = k_DefModPath + "::" + iface.m_Name;
            std::vector<std::string> pubPaths;
            pubPaths.reserve(k_Aliases.size());
            for (const auto& alias : k_Aliases)
            {
                pubPaths.push_back(alias.FullPath());
            }
            SortAndDedupePaths(pubPaths);

            SymbolRecord iRec;
            iRec.m_Id = k_UniqueId(opts.m_PackageName, k_DefModPath, "interface", std::nullopt, iface.m_Name, "");
            iRec.m_Package = opts.m_PackageName;
            iRec.m_Module = prefMod;
            iRec.m_Name = iface.m_Name;
            iRec.m_Kind = "interface";
            iRec.m_Path = k_PrefPath;
            iRec.m_Definition = k_DefPath;
            iRec.m_PublicPaths = std::move(pubPaths);
            iRec.m_Imports = {"import " + k_PrefPath + ";"};
            iRec.m_Generics = FormatGenericsList(iface.m_Generics);
            iRec.m_Unsafe = iface.m_UnsafeInterface;
            iRec.m_Targets = FormatTargets(iface.m_TargetConditions);
            iRec.m_Source = MakeSourceLoc(unit, iface.m_Span, opts.m_PackageRoot);
            ApplyDoc(k_SourceText, iface.m_Doc, iRec);
            std::string isig = std::string("pub ") + (iface.m_UnsafeInterface ? "unsafe " : "") + "interface " +
                               iface.m_Name + FormatGenericsSuffix(iRec.m_Generics);
            if (!iface.m_Parents.empty())
            {
                isig += ": ";
                for (size_t pi = 0; pi < iface.m_Parents.size(); ++pi)
                {
                    if (pi > 0)
                    {
                        isig += ", ";
                    }
                    isig += QualifierText(iface.m_Parents[pi].m_Type);
                }
            }
            iRec.m_Signature = std::move(isig);
            k_AppendRecord(std::move(iRec));

            for (const auto& req : iface.m_Requirements)
            {
                if (IsHiddenName(req.m_Name))
                {
                    continue;
                }
                SymbolRecord rRec;
                rRec.m_Id = k_UniqueId(opts.m_PackageName, k_DefModPath, "requirement", iface.m_Name, req.m_Name, "");
                rRec.m_Package = opts.m_PackageName;
                rRec.m_Module = prefMod;
                rRec.m_Owner = iface.m_Name;
                rRec.m_Name = req.m_Name;
                rRec.m_Kind = "requirement";
                PopulateFunctionFacts(program, unit, req, true, iface.m_Name, opts, contracts, rRec);
                const bool k_Assoc = req.m_AssociatedSyntax || !rRec.m_Receiver.has_value();
                rRec.m_Associated = k_Assoc;
                rRec.m_Path = MakeMemberPath(k_PrefPath, req.m_Name, k_Assoc);
                rRec.m_Definition = MakeMemberPath(k_DefPath, req.m_Name, k_Assoc);
                std::vector<std::string> reqPaths;
                reqPaths.reserve(k_Aliases.size());
                for (const auto& alias : k_Aliases)
                {
                    reqPaths.push_back(MakeMemberPath(alias.FullPath(), req.m_Name, k_Assoc));
                }
                SortAndDedupePaths(reqPaths);
                rRec.m_PublicPaths = std::move(reqPaths);
                rRec.m_Imports = {"import " + k_PrefPath + ";"};
                rRec.m_Dispatch = DispatchFact{"interface_default", iface.m_Name, std::nullopt};
                if (!req.m_HasDefaultBody)
                {
                    rRec.m_Dispatch->m_Origin = "interface_impl";
                }
                rRec.m_Signature = BuildFunctionSignature(rRec, req, true);
                rRec.m_Source = MakeSourceLoc(unit, req.m_Span, opts.m_PackageRoot);
                ApplyDoc(k_SourceText, req.m_Doc, rRec);
                k_AppendRecord(std::move(rRec));
            }
        }

        // Constants.
        for (const auto& c : mod.m_Constants)
        {
            if (!c.m_PublicSymbol || mod.IsStdOnly(c.m_Name) || mod.IsPkgOnly(c.m_Name) || c.m_Poisoned ||
                c.m_Placeholder || IsHiddenName(c.m_Name))
            {
                continue;
            }
            const auto k_Aliases = k_Reexports.AliasesForItem(k_UnitIdx, k_DefModPath, "const", c.m_Name);
            const PublicAlias& prefAlias = k_Aliases.front();
            const std::string& prefMod = prefAlias.m_ModulePath;
            const std::string k_PrefPath = prefAlias.FullPath();
            std::vector<std::string> pubPaths;
            pubPaths.reserve(k_Aliases.size());
            for (const auto& alias : k_Aliases)
            {
                pubPaths.push_back(alias.FullPath());
            }
            SortAndDedupePaths(pubPaths);

            SymbolRecord cRec;
            cRec.m_Id = k_UniqueId(opts.m_PackageName, k_DefModPath, "const", std::nullopt, c.m_Name, "");
            cRec.m_Package = opts.m_PackageName;
            cRec.m_Module = prefMod;
            cRec.m_Name = c.m_Name;
            cRec.m_Kind = "const";
            cRec.m_Path = k_PrefPath;
            cRec.m_Definition = k_DefModPath + "::" + c.m_Name;
            cRec.m_PublicPaths = std::move(pubPaths);
            cRec.m_Imports = {"import " + k_PrefPath + ";"};
            cRec.m_ReturnType = DisplayType(c.m_Type);
            cRec.m_Const = true;
            cRec.m_Signature = "pub const " + c.m_Name + ": " + DisplayType(c.m_Type);
            cRec.m_Targets = FormatTargets(c.m_TargetConditions);
            cRec.m_Source = MakeSourceLoc(unit, c.m_Span, opts.m_PackageRoot);
            ApplyDoc(k_SourceText, c.m_Doc, cRec);
            k_AppendRecord(std::move(cRec));
        }

        // Type aliases.
        for (const auto& a : mod.m_Aliases)
        {
            if (!a.m_PublicSymbol || mod.IsStdOnly(a.m_Name) || mod.IsPkgOnly(a.m_Name) || a.m_Poisoned ||
                a.m_Placeholder || IsHiddenName(a.m_Name))
            {
                continue;
            }
            const auto k_Aliases = k_Reexports.AliasesForItem(k_UnitIdx, k_DefModPath, "type", a.m_Name);
            const PublicAlias& prefAlias = k_Aliases.front();
            const std::string& prefMod = prefAlias.m_ModulePath;
            const std::string k_PrefPath = prefAlias.FullPath();
            std::vector<std::string> pubPaths;
            pubPaths.reserve(k_Aliases.size());
            for (const auto& alias : k_Aliases)
            {
                pubPaths.push_back(alias.FullPath());
            }
            SortAndDedupePaths(pubPaths);

            SymbolRecord aRec;
            aRec.m_Id = k_UniqueId(opts.m_PackageName, k_DefModPath, "type", std::nullopt, a.m_Name, "");
            aRec.m_Package = opts.m_PackageName;
            aRec.m_Module = prefMod;
            aRec.m_Name = a.m_Name;
            aRec.m_Kind = "type";
            aRec.m_Path = k_PrefPath;
            aRec.m_Definition = k_DefModPath + "::" + a.m_Name;
            aRec.m_PublicPaths = std::move(pubPaths);
            aRec.m_Imports = {"import " + k_PrefPath + ";"};
            aRec.m_Generics = FormatGenericsList(a.m_Generics);
            const std::string k_Target = a.m_Resolved.HasValue() ? DisplayType(*a.m_Resolved) : DisplayType(a.m_Target);
            aRec.m_ReturnType = k_Target;
            aRec.m_Signature = "pub type " + a.m_Name + FormatGenericsSuffix(aRec.m_Generics) + " = " + k_Target;
            aRec.m_Targets = FormatTargets(a.m_TargetConditions);
            aRec.m_Source = MakeSourceLoc(unit, a.m_Span, opts.m_PackageRoot);
            ApplyDoc(k_SourceText, a.m_Doc, aRec);
            k_AppendRecord(std::move(aRec));
        }

        // Globals / statics.
        for (const auto& g : mod.m_Globals)
        {
            if (!g.m_PublicSymbol || mod.IsStdOnly(g.m_Name) || mod.IsPkgOnly(g.m_Name) || g.m_Poisoned ||
                IsHiddenName(g.m_Name))
            {
                continue;
            }
            const auto k_Aliases = k_Reexports.AliasesForItem(k_UnitIdx, k_DefModPath, "global", g.m_Name);
            const PublicAlias& prefAlias = k_Aliases.front();
            const std::string& prefMod = prefAlias.m_ModulePath;
            const std::string k_PrefPath = prefAlias.FullPath();
            std::vector<std::string> pubPaths;
            pubPaths.reserve(k_Aliases.size());
            for (const auto& alias : k_Aliases)
            {
                pubPaths.push_back(alias.FullPath());
            }
            SortAndDedupePaths(pubPaths);

            SymbolRecord gRec;
            gRec.m_Id = k_UniqueId(opts.m_PackageName, k_DefModPath, "global", std::nullopt, g.m_Name, "");
            gRec.m_Package = opts.m_PackageName;
            gRec.m_Module = prefMod;
            gRec.m_Name = g.m_Name;
            gRec.m_Kind = "global";
            gRec.m_Path = k_PrefPath;
            gRec.m_Definition = k_DefModPath + "::" + g.m_Name;
            gRec.m_PublicPaths = std::move(pubPaths);
            gRec.m_Imports = {"import " + k_PrefPath + ";"};
            const std::string k_Type = g.m_Annotation.HasValue() ? DisplayType(*g.m_Annotation) : DisplayType(g.m_Type);
            gRec.m_ReturnType = k_Type;
            gRec.m_Signature = std::string("pub ") + (g.m_PerThread ? "thread_local " : "") +
                               (g.m_IsStatic ? "static " : (g.m_MutableBinding ? "var " : "let ")) + g.m_Name + ": " +
                               k_Type;
            gRec.m_Targets = FormatTargets(g.m_TargetConditions);
            gRec.m_Source = MakeSourceLoc(unit, g.m_Span, opts.m_PackageRoot);
            ApplyDoc(k_SourceText, g.m_Doc, gRec);
            k_AppendRecord(std::move(gRec));
        }

        // Helper for emitting functions, methods, associated fns, destructors, builtins, and synthesized methods.
        const auto k_EmitFunction = [&](const Function& fn, const Module::DelegatedForwarder* deleg, bool synthesized)
        {
            if (IsFunctionSkipped(program, unit, k_UnitIdx, fn, true))
            {
                return;
            }
            SymbolRecord fRec;
            fRec.m_Package = opts.m_PackageName;

            std::string disambig;
            if (!fn.m_DestructorTarget.empty())
            {
                const std::string& owner = fn.m_DestructorTarget;
                const auto k_OwnerUnitIdx = FindOwnerUnitIndex(program, unit, k_UnitIdx, &fn, owner);
                const size_t k_DefOwnerIdx = k_OwnerUnitIdx.value_or(k_UnitIdx);
                const std::string k_OwnerDefMod =
                    k_OwnerUnitIdx.has_value() ? Doc::SpellModule(program.m_Units[*k_OwnerUnitIdx]->m_Module.m_Name)
                                               : k_DefModPath;
                const auto k_Aliases = k_Reexports.AliasesForOwner(k_DefOwnerIdx, k_OwnerDefMod, owner);
                const PublicAlias& prefAlias = k_Aliases.front();
                const std::string& prefMod = prefAlias.m_ModulePath;
                const std::string k_OwnerPath = prefAlias.FullPath();
                fRec.m_Module = prefMod;
                fRec.m_Owner = owner;
                fRec.m_Name = "drop";
                fRec.m_Kind = "destructor";
                PopulateFunctionFacts(program, unit, fn, false, owner, opts, contracts, fRec);
                fRec.m_Associated = false;
                fRec.m_Path = k_OwnerPath;
                fRec.m_Path.append(".drop");
                fRec.m_Definition = k_OwnerDefMod;
                fRec.m_Definition.append("::");
                fRec.m_Definition.append(owner);
                fRec.m_Definition.append(".drop");
                std::vector<std::string> paths;
                paths.reserve(k_Aliases.size());
                for (const auto& alias : k_Aliases)
                {
                    std::string path = alias.FullPath();
                    path.append(".drop");
                    paths.push_back(std::move(path));
                }
                SortAndDedupePaths(paths);
                fRec.m_PublicPaths = std::move(paths);
                std::string imp = "import ";
                imp.append(k_OwnerPath);
                imp.push_back(';');
                fRec.m_Imports = {std::move(imp)};
                fRec.m_Dispatch = DispatchFact{"inherent", std::nullopt, std::nullopt};
            }
            else if (const size_t k_Dot = fn.m_Name.find('.'); k_Dot != std::string::npos)
            {
                const std::string k_Owner = fn.m_Name.substr(0, k_Dot);
                const std::string k_Member = fn.m_Name.substr(k_Dot + 1);
                if (IsHiddenName(k_Member))
                {
                    return;
                }
                const auto k_OwnerUnitIdx =
                    fn.m_SealedBuiltin ? std::nullopt : FindOwnerUnitIndex(program, unit, k_UnitIdx, &fn, k_Owner);
                const size_t k_DefOwnerIdx = k_OwnerUnitIdx.value_or(k_UnitIdx);
                const std::string k_OwnerDefMod =
                    k_OwnerUnitIdx.has_value() ? Doc::SpellModule(program.m_Units[*k_OwnerUnitIdx]->m_Module.m_Name)
                                               : k_DefModPath;
                const auto k_Aliases = fn.m_SealedBuiltin
                                           ? std::vector<PublicAlias>{PublicAlias{k_PrefModPath, k_Owner}}
                                           : k_Reexports.AliasesForOwner(k_DefOwnerIdx, k_OwnerDefMod, k_Owner);
                const PublicAlias& prefAlias = k_Aliases.front();
                const std::string& prefMod = prefAlias.m_ModulePath;
                const std::string k_OwnerPath = prefAlias.FullPath();

                fRec.m_Module = prefMod;
                fRec.m_Owner = k_Owner;
                fRec.m_Name = k_Member;
                PopulateFunctionFacts(program, unit, fn, false, k_Owner, opts, contracts, fRec);
                fRec.m_Kind = fRec.m_Associated ? "associated_fn" : "method";
                fRec.m_Path = MakeMemberPath(k_OwnerPath, k_Member, fRec.m_Associated);
                std::string defOwnerPath = k_DefModPath;
                defOwnerPath.append("::");
                defOwnerPath.append(k_Owner);
                fRec.m_Definition = MakeMemberPath(defOwnerPath, k_Member, fRec.m_Associated);

                std::vector<std::string> paths;
                paths.reserve(k_Aliases.size());
                for (const auto& alias : k_Aliases)
                {
                    paths.push_back(MakeMemberPath(alias.FullPath(), k_Member, fRec.m_Associated));
                }
                SortAndDedupePaths(paths);
                fRec.m_PublicPaths = std::move(paths);

                if (fn.m_SealedBuiltin)
                {
                    std::string imp = "import ";
                    imp.append(prefMod);
                    imp.push_back(';');
                    fRec.m_Imports = {std::move(imp)};
                }
                else
                {
                    std::string imp = "import ";
                    imp.append(k_OwnerPath);
                    imp.push_back(';');
                    fRec.m_Imports = {std::move(imp)};
                }

                DispatchFact dispatch;
                if (deleg != nullptr)
                {
                    dispatch.m_Origin = "delegated";
                    if (IsInterfacePublicInProgram(program, deleg->m_Interface))
                    {
                        dispatch.m_Interface = deleg->m_Interface->m_Name;
                        disambig = deleg->m_Interface->m_Name;
                    }
                    const Module& ownerMod =
                        k_OwnerUnitIdx.has_value() ? program.m_Units[*k_OwnerUnitIdx]->m_Module : mod;
                    const Structure* ownerStruct = FindOwnerStructure(program, ownerMod, deleg->m_OwnerType);
                    if (ownerStruct == nullptr)
                    {
                        ownerStruct = FindOwnerStructure(program, ownerMod, k_Owner);
                    }
                    if (IsFieldPublicOnOwner(ownerStruct, deleg->m_FieldName))
                    {
                        dispatch.m_DelegatedVia = deleg->m_FieldName;
                    }
                    else
                    {
                        // NEVER leak private delegated field names.
                        dispatch.m_DelegatedVia = std::nullopt;
                    }
                }
                else if (synthesized)
                {
                    dispatch.m_Origin = "interface_default";
                    if (fn.m_ConformanceQualifier.HasValue())
                    {
                        if (auto pubIface = PublicInterfaceQualifierText(program, unit, *fn.m_ConformanceQualifier))
                        {
                            dispatch.m_Interface = *pubIface;
                            disambig = std::move(*pubIface);
                        }
                    }
                    else if (const auto k_It = k_ConformanceIfaces.find(&fn); k_It != k_ConformanceIfaces.end())
                    {
                        dispatch.m_Interface = k_It->second;
                        disambig = k_It->second;
                    }
                }
                else if (fn.m_Builtin || fn.m_SealedBuiltin)
                {
                    dispatch.m_Origin = "builtin";
                }
                else if (fn.m_ConformanceQualifier.HasValue())
                {
                    dispatch.m_Origin = "interface_impl";
                    if (auto pubIface = PublicInterfaceQualifierText(program, unit, *fn.m_ConformanceQualifier))
                    {
                        dispatch.m_Interface = *pubIface;
                        disambig = std::move(*pubIface);
                    }
                }
                else if (const auto k_It = k_ConformanceIfaces.find(&fn); k_It != k_ConformanceIfaces.end())
                {
                    dispatch.m_Origin = "interface_impl";
                    dispatch.m_Interface = k_It->second;
                    disambig = k_It->second;
                }
                else
                {
                    dispatch.m_Origin = "inherent";
                }
                fRec.m_Dispatch = std::move(dispatch);
            }
            else
            {
                const auto k_Aliases = k_Reexports.AliasesForItem(k_UnitIdx, k_DefModPath, "fn", fn.m_Name);
                const PublicAlias& prefAlias = k_Aliases.front();
                const std::string& prefMod = prefAlias.m_ModulePath;
                const std::string k_PrefPath = prefAlias.FullPath();
                fRec.m_Module = prefMod;
                fRec.m_Name = fn.m_Name;
                fRec.m_Kind = fn.m_Builtin ? "builtin" : "fn";
                PopulateFunctionFacts(program, unit, fn, false, "", opts, contracts, fRec);
                fRec.m_Path = k_PrefPath;
                fRec.m_Definition = k_DefModPath;
                fRec.m_Definition.append("::");
                fRec.m_Definition.append(fn.m_Name);
                std::vector<std::string> paths;
                paths.reserve(k_Aliases.size());
                for (const auto& alias : k_Aliases)
                {
                    paths.push_back(alias.FullPath());
                }
                SortAndDedupePaths(paths);
                fRec.m_PublicPaths = std::move(paths);
                std::string imp = "import ";
                imp.append(k_PrefPath);
                imp.push_back(';');
                fRec.m_Imports = {std::move(imp)};
                fRec.m_Dispatch = DispatchFact{fn.m_Builtin ? "builtin" : "inherent", std::nullopt, std::nullopt};
            }

            fRec.m_Signature = BuildFunctionSignature(fRec, fn, fRec.m_Kind != "destructor");
            fRec.m_Source = MakeSourceLoc(unit, fn.m_Span, opts.m_PackageRoot);
            ApplyDoc(k_SourceText, fn.m_Doc, fRec);
            fRec.m_Id = k_UniqueId(opts.m_PackageName, k_DefModPath, fRec.m_Kind, fRec.m_Owner, fRec.m_Name, disambig);
            k_AppendRecord(std::move(fRec));
        };

        for (const auto& fn : mod.m_Functions)
        {
            k_EmitFunction(fn, nullptr, false);
        }

        const auto k_DelegMap = FindDelegatedMap(mod);
        for (const auto& synthPtr : mod.m_SynthesizedMethods)
        {
            if (synthPtr == nullptr)
            {
                continue;
            }
            const auto k_DelegIt = k_DelegMap.find(synthPtr.get());
            const Module::DelegatedForwarder* deleg = k_DelegIt != k_DelegMap.end() ? k_DelegIt->second : nullptr;
            k_EmitFunction(*synthPtr, deleg, true);
        }
    }

    // Link `try_<name>` <-> `<name>` pairs on the same owner (or same module for free functions).
    std::map<std::pair<std::string, std::string>, std::vector<size_t>> byOwnerAndName;
    for (size_t i = 0; i < index.m_Records.size(); ++i)
    {
        const auto& rec = index.m_Records[i];
        if (rec.m_Kind != "fn" && rec.m_Kind != "method" && rec.m_Kind != "associated_fn" && rec.m_Kind != "builtin")
        {
            continue;
        }
        const std::string k_Scope =
            rec.m_Owner.has_value() ? ("owner:" + rec.m_Module + "::" + *rec.m_Owner) : ("mod:" + rec.m_Module);
        byOwnerAndName[{k_Scope, rec.m_Name}].push_back(i);
    }
    for (size_t i = 0; i < index.m_Records.size(); ++i)
    {
        auto& rec = index.m_Records[i];
        if (rec.m_Kind != "fn" && rec.m_Kind != "method" && rec.m_Kind != "associated_fn" && rec.m_Kind != "builtin")
        {
            continue;
        }
        const std::string k_Scope =
            rec.m_Owner.has_value() ? ("owner:" + rec.m_Module + "::" + *rec.m_Owner) : ("mod:" + rec.m_Module);
        const auto k_LinkPartner = [&](const std::string& partnerName)
        {
            const auto k_It = byOwnerAndName.find({k_Scope, partnerName});
            if (k_It == byOwnerAndName.end())
            {
                return;
            }
            for (const size_t k_Idx : k_It->second)
            {
                if (k_Idx == i)
                {
                    continue;
                }
                rec.m_Related.push_back(index.m_Records[k_Idx].m_Path);
            }
        };
        if (rec.m_Name.starts_with("try_") && rec.m_Name.size() > 4)
        {
            k_LinkPartner(rec.m_Name.substr(4));
        }
        else
        {
            k_LinkPartner("try_" + rec.m_Name);
        }
        if (!rec.m_Related.empty())
        {
            std::sort(rec.m_Related.begin(), rec.m_Related.end());
            rec.m_Related.erase(std::unique(rec.m_Related.begin(), rec.m_Related.end()), rec.m_Related.end());
        }
    }

    // Populate `m_Members` on structs, enums, interfaces, and modules.
    std::map<std::string, size_t> ownerRecordIdx;
    std::map<std::string, size_t> moduleRecordIdx;
    for (size_t i = 0; i < index.m_Records.size(); ++i)
    {
        const auto& rec = index.m_Records[i];
        if (rec.m_Kind == "module")
        {
            moduleRecordIdx.emplace(rec.m_Path, i);
        }
        else if (rec.m_Kind == "struct" || rec.m_Kind == "enum" || rec.m_Kind == "interface")
        {
            ownerRecordIdx.emplace(rec.m_Path, i);
        }
    }
    for (const auto& rec : index.m_Records)
    {
        if (rec.m_Kind == "module")
        {
            continue;
        }
        MemberSummary summary{rec.m_Name, rec.m_Kind, rec.m_Path, rec.m_Signature, rec.m_Associated};
        if (rec.m_Owner.has_value())
        {
            const std::string k_OwnerPath = rec.m_Module + "::" + *rec.m_Owner;
            if (const auto k_It = ownerRecordIdx.find(k_OwnerPath); k_It != ownerRecordIdx.end())
            {
                index.m_Records[k_It->second].m_Members.push_back(std::move(summary));
            }
        }
        else
        {
            if (const auto k_It = moduleRecordIdx.find(rec.m_Module); k_It != moduleRecordIdx.end())
            {
                index.m_Records[k_It->second].m_Members.push_back(std::move(summary));
            }
        }
    }
    for (auto& rec : index.m_Records)
    {
        if (!rec.m_Members.empty())
        {
            std::sort(rec.m_Members.begin(), rec.m_Members.end(),
                      [](const MemberSummary& a, const MemberSummary& b)
                      {
                          if (a.m_Name != b.m_Name)
                          {
                              return a.m_Name < b.m_Name;
                          }
                          if (a.m_Kind != b.m_Kind)
                          {
                              return a.m_Kind < b.m_Kind;
                          }
                          return a.m_Path < b.m_Path;
                      });
        }
    }

    std::sort(index.m_Records.begin(), index.m_Records.end(),
              [](const SymbolRecord& a, const SymbolRecord& b)
              {
                  if (a.m_Path != b.m_Path)
                  {
                      return a.m_Path < b.m_Path;
                  }
                  if (a.m_Kind != b.m_Kind)
                  {
                      return a.m_Kind < b.m_Kind;
                  }
                  return a.m_Id < b.m_Id;
              });

    return index;
}

auto BuildStdlibIndex(const TargetDescription& target, LanguageMode mode, const Fs::path& stdRoot,
                      SymbolIndex& outIndex, std::string& outError) -> bool
{
    outIndex = SymbolIndex{};
    outError.clear();

    std::error_code ec;
    const Fs::path k_StdDir = stdRoot / "std";
    if (!Fs::is_directory(k_StdDir, ec) || ec)
    {
        outError = "stdlib directory not found: " + k_StdDir.string();
        return false;
    }

    struct DiscoveredFile
    {
        std::string m_RelFile;
        std::string m_ModuleDotted;
        std::string m_ModulePath;
        Fs::path m_AbsPath;
    };
    std::vector<DiscoveredFile> files;
    for (Fs::recursive_directory_iterator it(k_StdDir, Fs::directory_options::skip_permission_denied, ec), end;
         !ec && it != end; it.increment(ec))
    {
        std::error_code entryEc;
        if (!it->is_regular_file(entryEc) || entryEc)
        {
            continue;
        }
        const Fs::path k_Abs = it->path();
        if (k_Abs.extension() != ".agni")
        {
            continue;
        }
        const Fs::path k_Rel = k_Abs.lexically_relative(stdRoot);
        if (k_Rel.empty() || *k_Rel.begin() == "..")
        {
            continue;
        }
        std::string relStr = NormalizeSlashPath(k_Rel.generic_string());
        const std::string k_Dotted = RelPathToModuleName(relStr);
        files.push_back(DiscoveredFile{std::move(relStr), k_Dotted, Doc::SpellModule(k_Dotted), k_Abs});
    }
    if (ec)
    {
        outError = "failed to enumerate stdlib directory: " + ec.message();
        return false;
    }
    std::sort(files.begin(), files.end(),
              [](const DiscoveredFile& a, const DiscoveredFile& b)
              {
                  return a.m_RelFile < b.m_RelFile;
              });

    std::string digestInput;
    digestInput += target.m_Name != nullptr ? target.m_Name : "";
    digestInput.push_back('\0');
    digestInput += LanguageModeName(mode);
    digestInput.push_back('\0');

    const BuildConfig k_Build = MakeBuildConfig(target, "dev", false, {}, {});
    std::vector<std::string> activeModules;
    std::map<std::string, StdCoverageEntry> coverageByFile;

    for (const auto& file : files)
    {
        const BoundedRead k_Read = ReadBounded(file.m_AbsPath, SourceSizeLimit());
        digestInput += file.m_RelFile;
        digestInput.push_back('\0');
        if (k_Read.m_Status == BoundedRead::Status::Ok)
        {
            digestInput += std::to_string(k_Read.m_Text.size());
            digestInput.push_back('\0');
            digestInput += k_Read.m_Text;
        }
        else
        {
            digestInput += "ERR";
        }
        digestInput.push_back('\0');

        StdCoverageEntry cov;
        cov.m_Module = file.m_ModulePath;
        cov.m_File = file.m_RelFile;

        std::string status;
        std::string reason;
        if (ExtractTargetFileConditions(file.m_AbsPath, LanguageMode::Beta2026, k_Build, status, reason))
        {
            cov.m_Status = "indexed";
            activeModules.push_back(file.m_ModuleDotted);
        }
        else
        {
            cov.m_Status = std::move(status);
            cov.m_Reason = std::move(reason);
        }
        coverageByFile.emplace(file.m_RelFile, std::move(cov));
    }

    const std::string k_InputDigest = Sha256Hex(digestInput);
    const std::string k_TargetName = target.m_Name != nullptr ? std::string(target.m_Name) : std::string{};

    ExtractOptions opts;
    opts.m_PackageName = "std";
    opts.m_PackageRoot = stdRoot;
    opts.m_TargetName = k_TargetName;
    opts.m_LanguageMode = mode;
    opts.m_StdMode = true;

    const SyntheticProgram k_CombinedRun = RunSyntheticLoadAndCheck(activeModules, stdRoot, k_Build, true);
    const Program& combined = k_CombinedRun.m_Program;
    SymbolIndex extracted = ExtractProgramSymbols(combined, opts);

    std::unordered_set<std::string> loadedModules;
    for (const auto& unitPtr : combined.m_Units)
    {
        if (unitPtr != nullptr && !unitPtr->m_Module.m_Inactive && !UnitHasFatalDiagnostics(*unitPtr))
        {
            loadedModules.insert(unitPtr->m_Module.m_Name);
        }
    }

    // If any active module failed to load or check in the combined run, retry individually
    // so one unsupported module never suppresses valid stdlib modules.
    std::map<std::string, SymbolRecord> mergedById;
    for (auto& rec : extracted.m_Records)
    {
        mergedById.emplace(rec.m_Id, std::move(rec));
    }
    for (const auto& modName : activeModules)
    {
        if (loadedModules.contains(modName) && combined.m_PhasesComplete)
        {
            continue;
        }
        const SyntheticProgram k_SliceRun = RunSyntheticLoadAndCheck({modName}, stdRoot, k_Build, false);
        const Program& slice = k_SliceRun.m_Program;
        bool sliceOk = false;
        std::string sliceReason;
        for (const auto& unitPtr : slice.m_Units)
        {
            if (unitPtr != nullptr && unitPtr->m_Module.m_Name == modName)
            {
                if (!unitPtr->m_Module.m_Inactive && !UnitHasFatalDiagnostics(*unitPtr))
                {
                    sliceOk = true;
                }
                else if (unitPtr->m_Source != nullptr && !unitPtr->m_Source->m_Diagnostics.empty())
                {
                    sliceReason = unitPtr->m_Source->m_Diagnostics.front().m_Message;
                }
            }
        }
        if (sliceOk)
        {
            SymbolIndex sliceIdx = ExtractProgramSymbols(slice, opts);
            for (auto& rec : sliceIdx.m_Records)
            {
                mergedById.emplace(rec.m_Id, std::move(rec));
            }
            loadedModules.insert(modName);
        }
        else if (!loadedModules.contains(modName))
        {
            std::string rel = modName;
            std::replace(rel.begin(), rel.end(), '.', '/');
            rel += ".agni";
            if (const auto k_It = coverageByFile.find(rel); k_It != coverageByFile.end())
            {
                k_It->second.m_Status = "unsupported";
                k_It->second.m_Reason = sliceReason.empty() ? "module failed to load or check" : sliceReason;
            }
        }
    }

    outIndex.m_SchemaVersion = "1.0";
    outIndex.m_Target = k_TargetName;
    outIndex.m_LanguageMode = std::string(LanguageModeName(mode));
    outIndex.m_InputDigest = k_InputDigest;
    outIndex.m_Records.reserve(mergedById.size());
    for (auto& [k_Id, rec] : mergedById)
    {
        outIndex.m_Records.push_back(std::move(rec));
    }
    std::sort(outIndex.m_Records.begin(), outIndex.m_Records.end(),
              [](const SymbolRecord& a, const SymbolRecord& b)
              {
                  if (a.m_Path != b.m_Path)
                  {
                      return a.m_Path < b.m_Path;
                  }
                  if (a.m_Kind != b.m_Kind)
                  {
                      return a.m_Kind < b.m_Kind;
                  }
                  return a.m_Id < b.m_Id;
              });

    std::unordered_map<std::string, size_t> countByRelFile;
    for (const auto& rec : outIndex.m_Records)
    {
        if (rec.m_Source.has_value() && !rec.m_Source->m_Path.empty())
        {
            ++countByRelFile[rec.m_Source->m_Path];
        }
    }
    outIndex.m_Coverage.reserve(coverageByFile.size());
    for (auto& [k_Rel, entry] : coverageByFile)
    {
        if (const auto k_It = countByRelFile.find(k_Rel); k_It != countByRelFile.end())
        {
            entry.m_SymbolCount = k_It->second;
        }
        outIndex.m_Coverage.push_back(std::move(entry));
    }
    return true;
}

auto ExtractSourceFileSymbols(const Fs::path& filePath, const TargetDescription& target, LanguageMode mode,
                              SymbolIndex& outIndex, std::string& outError) -> bool
{
    outIndex = SymbolIndex{};
    outError.clear();

    const BoundedRead k_Read = ReadBounded(filePath, SourceSizeLimit());
    if (k_Read.m_Status != BoundedRead::Status::Ok)
    {
        outError = "cannot read source file: " + filePath.string();
        return false;
    }

    Source src;
    src.m_Path = filePath.string();
    src.m_Text = k_Read.m_Text;
    Module mod;
    ParseOptions parseOpts;
    parseOpts.m_LanguageMode = mode;
    if (!TryValidateLexParse(src, nullptr, parseOpts, mod))
    {
        outError = src.m_Diagnostics.empty() ? ("failed to parse source file: " + filePath.string())
                                             : src.m_Diagnostics.front().m_Message;
        return false;
    }

    const BuildConfig k_Build = MakeBuildConfig(target, "dev", false, {}, {});
    Program program = LoadProgram(src, std::move(mod), filePath.parent_path(), nullptr, k_Build);
    Check(program, false);
    AttachDocsToProgram(program);

    ExtractOptions opts;
    opts.m_PackageName = program.m_Units.empty() ? "local" : Doc::SpellModule(program.m_Units[0]->m_Module.m_Name);
    opts.m_PackageRoot = filePath.parent_path();
    opts.m_TargetName = target.m_Name != nullptr ? std::string(target.m_Name) : std::string{};
    opts.m_LanguageMode = mode;
    opts.m_StdMode = false;

    outIndex = ExtractProgramSymbols(program, opts);
    const std::string k_DigestInput = opts.m_TargetName + '\0' + std::string(LanguageModeName(mode)) + '\0' +
                                      NormalizeSlashPath(filePath.generic_string()) + '\0' + k_Read.m_Text;
    outIndex.m_InputDigest = Sha256Hex(k_DigestInput);
    return true;
}

} // namespace Agni::Query
