#include "sema/passes/MarkerOverrides.hpp"

#include <string>

#include "capability_graph.hpp"
#include "language/Capabilities.hpp"
#include "model/Declarations.hpp"
#include "model/Module.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "sema/ImportedSymbols.hpp"
#include "sema/passes/DeclarationRecovery.hpp"
#include "source/SourceFile.hpp"

namespace Agni
{

void CheckRedundantMarkerOverrides(Unit& unit, DeclarationRecovery& recovery)
{
    if (!unit.m_ShippedStd)
    {
        return;
    }
    for (auto& decl : unit.m_Module.m_Conformances)
    {
        const std::string& path = decl.m_InterfaceType.m_Name;
        if (decl.m_Poisoned || decl.m_Negated || !decl.m_UnsafeMarker || decl.m_InterfaceType.m_Args ||
            (path != "Share" && path != "Transfer" && path != "ReloadSafe") || HasScopeItem(unit, path))
        {
            continue;
        }
        const CapProp k_Prop = path == "Share"      ? CapProp::Share
                               : path == "Transfer" ? CapProp::Transfer
                                                    : CapProp::ReloadSafe;
        const std::string k_Target = decl.m_Target.m_Name.Str();
        bool redundant = false;
        bool hydrated = false;
        if (decl.m_Owner && !decl.m_Statement)
        {
            if (decl.m_OwnerEnumeration && *decl.m_Owner < unit.m_Module.m_Enumerations.size())
            {
                const auto& e = unit.m_Module.m_Enumerations[*decl.m_Owner];
                hydrated = e.m_SnapshotHydrated;
                redundant = !hydrated && marker_override_is_redundant(e, k_Prop);
            }
            else if (!decl.m_OwnerEnumeration && *decl.m_Owner < unit.m_Module.m_Structures.size())
            {
                const auto& s = unit.m_Module.m_Structures[*decl.m_Owner];
                hydrated = s.m_SnapshotHydrated;
                redundant = !hydrated && marker_override_is_redundant(s, k_Prop);
            }
        }
        else
        {
            for (const auto& s : unit.m_Module.m_Structures)
            {
                if (s.m_Name == k_Target)
                {
                    hydrated = s.m_SnapshotHydrated;
                    redundant = !hydrated && marker_override_is_redundant(s, k_Prop);
                    break;
                }
            }
            if (!hydrated && !redundant)
            {
                for (const auto& e : unit.m_Module.m_Enumerations)
                {
                    if (e.m_Name == k_Target)
                    {
                        hydrated = e.m_SnapshotHydrated;
                        redundant = !hydrated && marker_override_is_redundant(e, k_Prop);
                        break;
                    }
                }
            }
        }
        if (redundant)
        {
            std::string msg = "`impl unsafe ";
            msg += path;
            msg += "` on '";
            msg += k_Target;
            msg += "' is redundant: the type already satisfies `";
            msg += path;
            msg += "` structurally";
            recovery.Check(*unit.m_Source, decl,
                           [&]() -> SemaBailKind
                           {
                               return FailNonThrowing(*unit.m_Source, path == "ReloadSafe" ? "E0864" : "E0863", msg,
                                                      decl.m_Span);
                           });
        }
    }
}

} // namespace Agni
