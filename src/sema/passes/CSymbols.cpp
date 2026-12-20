#include "sema/passes/CSymbols.hpp"

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <string>
#include <vector>

#include "diagnostics/Recovery.hpp"
#include "model/Annotation.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/Module.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"
#include "target.hpp"

namespace Agni
{

namespace
{
auto HasLinkVendor(const std::vector<BuiltinAnnotation>& annotations) -> bool
{
    return std::ranges::any_of(annotations,
                               [](const BuiltinAnnotation& a)
                               {
                                   return a.m_Space == "link" && a.m_Name == "vendor";
                               });
}
auto NormalizeVendorPrefix(const std::string& library) -> std::string
{
    std::string prefix = "crux_";
    for (const char k_C : library)
    {
        if (k_C == '-' || k_C == '.')
        {
            prefix += '_';
        }
        else
        {
            prefix += static_cast<char>(std::tolower(static_cast<unsigned char>(k_C)));
        }
    }
    prefix += '_';
    return prefix;
}
} // namespace
// R6a.8: the `@link::name("sym")` text among `annotations`, else `name`.
auto CSymbolTable::LinkName(const std::vector<BuiltinAnnotation>& annotations, const std::string& name) -> std::string
{
    for (const auto& a : annotations)
    {
        if (a.m_Space == "link" && a.m_Name == "name" && a.m_Text)
        {
            return *a.m_Text;
        }
    }
    return name;
}
auto CSymbolTable::CheckLocalAbi(Unit& unit, const Function& f) -> SemaBailKind
{
    for (const auto& a : f.m_Annotations)
    {
        if (a.m_Space == "link")
        {
            return FailNonThrowing(*unit.m_Source, "E0603",
                                   "a body-form `extern " + std::string(Agni::AbiName(f.m_Abi)) +
                                       " fn` is local to Agni and has no C symbol; use `export " +
                                       Agni::AbiName(f.m_Abi) + " fn` to name one",
                                   a.m_Span);
        }
    }
    return SemaBailKind::None;
    // H9.3d (D-C73, D-C366 lifted): a generic body form is one internal mangled
    // fn per instance (`f<T>` names one as a value, D-C369); its signature
    // crosses as C per instance, so a bare type parameter in it is refused at the
    // declaration (E0609).
}
// L7.9 Part 2: generic `export C fn` uses mangled per-instance C-ABI
// trampolines rather than an unmangled header symbol; forbid `@link::name`.
auto CSymbolTable::CheckGenericExport(Unit& unit, const Function& f) -> SemaBailKind
{
    for (const auto& a : f.m_Annotations)
    {
        if (a.m_Space == "link")
        {
            return FailNonThrowing(*unit.m_Source, "E0603",
                                   "a generic `export C fn` cannot use `@link::" + a.m_Name +
                                       "`; each specialization gets a mangled symbol",
                                   a.m_Span);
        }
    }
    return SemaBailKind::None;
}
// A C function's name is its linker symbol: ASCII C identifier only (no module
// punctuation, no `$`, no non-ASCII, which a linker or header would mangle or
// misread), not a method, not generic, one definition / declaration per symbol,
// never the runtime's names (E0611). R6a.8: `@link::name("sym")` makes `sym`
// the symbol (same rules); the Agni name is then any plain identifier, still no
// method.
auto CSymbolTable::RegisterFunction(Unit& unit, const Function& f) -> SemaBailKind
{
    const bool k_Plain = f.m_DestructorTarget.empty() && f.m_Name.find_first_of(".$") == std::string::npos;
    if (const auto k_Bail =
            Register(unit, f.m_LinkName, f.m_Span, k_Plain, "function", f.m_CAbi == Function::CAbi::Extern,
                     static_cast<size_t>(&f - unit.m_Module.m_Functions.data()), f.m_Annotations);
        k_Bail != SemaBailKind::None)
    {
        return k_Bail;
    }
    if (f.m_CAbi != Function::CAbi::Export && !f.m_Generics.empty())
    {
        return FailNonThrowing(*unit.m_Source, "E0609", "a C function cannot be generic", f.m_Span);
    }
    return SemaBailKind::None;
}

auto CSymbolTable::RegisterHydratedFunction(Unit& unit, size_t index) -> SemaBailKind
{
    const auto& f = unit.m_Module.m_Functions[index];
    return Register(unit, f.m_LinkName, f.m_Span, true, "function", f.m_CAbi == Function::CAbi::Extern, index,
                    f.m_Annotations);
}
auto CSymbolTable::RegisterGlobal(Unit& unit, const GlobalDeclaration& global) -> SemaBailKind
{
    return Register(unit, global.m_LinkName, global.m_Span, true, "global", global.m_CExtern, 0, global.m_Annotations);
}

auto CSymbolTable::Register(Unit& unit, const std::string& name, Span span, bool plain, const std::string& what,
                            bool imported, size_t function, const std::vector<BuiltinAnnotation>& annotations)
    -> SemaBailKind
{
    const bool k_Identifier = !name.empty() && !std::isdigit(static_cast<unsigned char>(name[0])) &&
                              std::ranges::all_of(name,
                                                  [](char c)
                                                  {
                                                      const auto k_U = static_cast<unsigned char>(c);
                                                      return k_U < 0x80 && (std::isalnum(k_U) || c == '_');
                                                  });
    if (!k_Identifier || !plain)
    {
        return FailNonThrowing(*unit.m_Source, "E0603",
                               "a C " + what + " needs a plain ASCII C identifier as its name; '" + name +
                                   "' is not one (no methods, `$`, `.` or non-ASCII)",
                               span);
    }
    // R6a.3: std's own backends read runtime state through `crux_rt_*`
    // (runtime/args.c). LC7 / L5.7: extern vendor bindings marked with
    // `@link::vendor` import prefixed vendored C symbols (`crux_<lib>_...`) via
    // `@link::library("<lib>")` + `@link::name` without hardcoding
    // `std.sys.vendor.*`, and never reserve-bypass `crux_rt_*`, `crux_fn_*`,
    // `crux_panic`, or `crux_allocate`.
    const bool k_MarkedVendor = HasLinkVendor(annotations);
    bool hasLibrary = false;
    bool vendorPrefixMatch = false;
    if (k_MarkedVendor)
    {
        for (const auto& a : annotations)
        {
            if (a.m_Space == "link" && a.m_Name == "library" && a.m_Text && !a.m_Text->empty())
            {
                hasLibrary = true;
                const std::string k_Prefix = NormalizeVendorPrefix(*a.m_Text);
                if (name.starts_with(k_Prefix) && name.size() > k_Prefix.size())
                {
                    vendorPrefixMatch = true;
                    break;
                }
            }
        }
    }
    const bool k_RuntimeHook = unit.m_ShippedStd && name.starts_with("crux_rt_");
    const bool k_VendorHook = k_MarkedVendor && imported && hasLibrary && vendorPrefixMatch &&
                              name.starts_with("crux_") && !name.starts_with("crux_fn_") &&
                              !name.starts_with("crux_rt_");
    if (name == "main" || (name.starts_with("crux_") && !k_RuntimeHook && !k_VendorHook))
    {
        return FailNonThrowing(*unit.m_Source, "E0611",
                               "C symbol '" + name + "' conflicts with the Agni runtime (`main`, `crux_*` reserved)",
                               span);
    }
    Unit* const k_TwinUnit = (imported && what == "function") ? &unit : nullptr;
    const auto [k_Found, k_Fresh] = m_Symbols.emplace(name, Symbol{unit.m_Module.m_Name, k_TwinUnit, function});
    if (!k_Fresh)
    {
        // RF1.g (F-006): two `extern C fn` imports of one symbol in different
        // modules are one C function when their resolved signatures match
        // (CheckSignatures); a definition or a second import in the same module
        // stays a duplicate.
        if (k_TwinUnit && k_Found->second.m_Unit && k_Found->second.m_Unit != &unit)
        {
            m_Twins.push_back({&unit, function, k_Found->second});
            return SemaBailKind::None;
        }
        return FailNonThrowing(
            *unit.m_Source, "E0611",
            "duplicate C symbol '" + name + "' (also declared in module " + k_Found->second.m_Module + ")", span);
    }
    return SemaBailKind::None;
}
// RF1.g (F-006): every signature is resolved now; a twin import must match the
// first one exactly (convention, variadic, result, parameter types), else the
// calls would disagree on the ABI of one symbol (E0611).
auto CSymbolTable::CheckSignatures() const -> SemaBailKind
{
    for (const auto& twin : m_Twins)
    {
        const Function& f = twin.m_Unit->m_Module.m_Functions[twin.m_Function];
        const Function& g = twin.m_First.m_Unit->m_Module.m_Functions[twin.m_First.m_Function];
        // D-C371: raw / nullable / C fn pointers are one C pointer each (`free(p:
        // u8*)` in std::sys::posix and `free(p: void*?)` are the same import); all
        // else exact.
        const auto k_Word = [](const Type& t)
        {
            return t.Pointer() || t.CFnPointer() || t.NullNiche();
        };
        const auto k_SameType = [&](const Type& a, const Type& b)
        {
            return a == b || (k_Word(a) && k_Word(b));
        };
        bool same = f.m_Abi == g.m_Abi && f.m_CVariadic == g.m_CVariadic && f.m_NeverResult == g.m_NeverResult &&
                    k_SameType(f.m_Result, g.m_Result) && f.m_Parameters.size() == g.m_Parameters.size();
        for (size_t i = 0; same && i < f.m_Parameters.size(); ++i)
        {
            same = k_SameType(f.m_Parameters[i].m_Type, g.m_Parameters[i].m_Type);
        }
        if (!same && !f.m_Poisoned && !g.m_Poisoned)
        {
            const auto k_Outcome = RecoverNonThrowing(
                *twin.m_Unit->m_Source,
                [&]() -> SemaBailKind
                {
                    return FailNonThrowing(*twin.m_Unit->m_Source, "E0611",
                                           "C symbol '" + f.m_LinkName +
                                               "' is declared with a different signature in "
                                               "module " +
                                               twin.m_First.m_Module +
                                               " (identical `extern C fn` declarations share one symbol)",
                                           f.m_Span);
                });
            if (k_Outcome.m_Bail != SemaBailKind::None)
            {
                return k_Outcome.m_Bail;
            }
        }
    }
    return SemaBailKind::None;
}

} // namespace Agni
