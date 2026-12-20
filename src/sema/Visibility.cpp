#include "sema/Visibility.hpp"

#include <string>
#include <string_view>

#include "diagnostics/Recovery.hpp"
#include "model/Declarations.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/Unit.hpp"
#include "sema/body/WorkerContext.hpp"
#include "sema/Context.hpp"
#include "sema/DeclarationIndex.hpp"
#include "sema/MemberLookup.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"

namespace Agni
{

namespace
{
// D1106: a `pub(pkg)` member of `target` named from a unit of another package.
void RefusePackageInternal(const Program& program, const Unit& from, const Module& target, std::string_view member,
                           const std::string& shown, Span span)
{
    if (&target == &from.m_Module || !target.IsPkgOnly(member))
    {
        return;
    }
    if (const auto* home = FindDeclaringUnit(program, target); home && !SamePackage(*home, from))
    {
        if (Source* errSrc = ActiveUnitSource(from))
        {
            RecordThreadStop(*errSrc, "E0111",
                             "'" + shown + "' is package-internal (pub(pkg)) in module " + target.m_Name, span);
        }
        return;
    }
}
} // namespace
auto PackageHidden(const Program& program, const Unit& from, const Field& field, const std::string& moduleName) -> bool
{
    if (!field.m_PackageOnly || moduleName == from.m_Module.m_Name)
    {
        return false;
    }
    if (program.m_CheckIndex)
    {
        const auto k_Found = program.m_CheckIndex->Declarations().UnitsNamed(moduleName);
        if (!k_Found.empty())
        {
            return !SamePackage(*k_Found.front(), from);
        }
        return false;
    }
    for (const auto& unit : program.m_Units)
    {
        if (unit->m_Module.m_Name == moduleName)
        {
            return !SamePackage(*unit, from);
        }
    }
    return false;
}
void RequireVisibleMember(const Program& program, const Unit& from, const Module& target, std::string_view member,
                          const std::string& shown, Span span)
{
    if (!from.m_ShippedStd && &target != &from.m_Module && target.IsStdOnly(member))
    {
        if (Source* errSrc = ActiveUnitSource(from))
        {
            RecordThreadStop(*errSrc, "E0111",
                             "'" + shown + "' is std-internal (pub(std)) in module " + target.m_Name +
                                 "; use the public std API",
                             span);
        }
        return;
    }
    RefusePackageInternal(program, from, target, member, shown, span);
}

} // namespace Agni
