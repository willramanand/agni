#include "sema/passes/MarkerOverrides.hpp"

#include <string>

#include "capability_graph.hpp"
#include "language/Capabilities.hpp"
#include "model/Declarations.hpp"
#include "model/Module.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "sema/imported_symbols.h"
#include "sema/passes/declaration_recovery.h"
#include "source/SourceFile.hpp"

namespace Agni
{

void CheckRedundantMarkerOverrides(Unit& unit, DeclarationRecovery& recovery)
{
    if (!unit.shipped_std)
    {
        return;
    }
    for (auto& decl : unit.module.conformances)
    {
        const std::string& path = decl.interface_type.name;
        if (decl.poisoned || decl.negated || !decl.unsafe_marker || decl.interface_type.args ||
            (path != "Share" && path != "Transfer" && path != "ReloadSafe") || HasScopeItem(unit, path))
        {
            continue;
        }
        const CapProp prop = path == "Share"      ? CapProp::Share
                             : path == "Transfer" ? CapProp::Transfer
                                                  : CapProp::ReloadSafe;
        const std::string target = decl.target.name.str();
        bool redundant = false;
        bool hydrated = false;
        if (decl.owner && !decl.statement)
        {
            if (decl.owner_enumeration && *decl.owner < unit.module.enumerations.size())
            {
                const auto& e = unit.module.enumerations[*decl.owner];
                hydrated = e.snapshot_hydrated;
                redundant = !hydrated && marker_override_is_redundant(e, prop);
            }
            else if (!decl.owner_enumeration && *decl.owner < unit.module.structures.size())
            {
                const auto& s = unit.module.structures[*decl.owner];
                hydrated = s.snapshot_hydrated;
                redundant = !hydrated && marker_override_is_redundant(s, prop);
            }
        }
        else
        {
            for (const auto& s : unit.module.structures)
            {
                if (s.name == target)
                {
                    hydrated = s.snapshot_hydrated;
                    redundant = !hydrated && marker_override_is_redundant(s, prop);
                    break;
                }
            }
            if (!hydrated && !redundant)
            {
                for (const auto& e : unit.module.enumerations)
                {
                    if (e.name == target)
                    {
                        hydrated = e.snapshot_hydrated;
                        redundant = !hydrated && marker_override_is_redundant(e, prop);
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
            msg += target;
            msg += "' is redundant: the type already satisfies `";
            msg += path;
            msg += "` structurally";
            recovery.Check(*unit.source, decl,
                           [&]() -> SemaBailKind
                           {
                               return FailNonThrowing(*unit.source, path == "ReloadSafe" ? "E0864" : "E0863", msg,
                                                      decl.span);
                           });
        }
    }
}

} // namespace Agni
