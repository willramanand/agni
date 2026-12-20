#include "sema/visibility.h"

#include <string>
#include <string_view>

#include "diagnostics/Recovery.hpp"
#include "model/Declarations.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/Unit.hpp"
#include "sema/body/worker_context.h"
#include "sema/context.h"
#include "sema/declaration_index.h"
#include "sema/member_lookup.h"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"

namespace Agni {

namespace {
// D1106: a `pub(pkg)` member of `target` named from a unit of another package.
void RefusePackageInternal(const Program& program, const Unit& from,
                           const Module& target, std::string_view member,
                           const std::string& shown, Span span) {
  if (&target == &from.module || !target.is_pkg_only(member)) {
    return;
  }
  if (const auto* home = FindDeclaringUnit(program, target);
      home && !same_package(*home, from)) {
    if (Source* err_src = ActiveUnitSource(from)) {
      RecordThreadStop(
          *err_src, "E0111",
          "'" + shown + "' is package-internal (pub(pkg)) in module " +
              target.name,
          span);
    }
    return;
  }
}
}  // namespace
bool PackageHidden(const Program& program, const Unit& from, const Field& field,
                   const std::string& module_name) {
  if (!field.package_only || module_name == from.module.name) {
    return false;
  }
  if (program.check_index) {
    const auto found =
        program.check_index->Declarations().UnitsNamed(module_name);
    if (!found.empty()) {
      return !same_package(*found.front(), from);
    }
    return false;
  }
  for (const auto& unit : program.units) {
    if (unit->module.name == module_name) {
      return !same_package(*unit, from);
    }
  }
  return false;
}
void RequireVisibleMember(const Program& program, const Unit& from,
                          const Module& target, std::string_view member,
                          const std::string& shown, Span span) {
  if (!from.shipped_std && &target != &from.module &&
      target.is_std_only(member)) {
    if (Source* err_src = ActiveUnitSource(from)) {
      RecordThreadStop(*err_src, "E0111",
                       "'" + shown + "' is std-internal (pub(std)) in module " +
                           target.name + "; use the public std API",
                       span);
    }
    return;
  }
  RefusePackageInternal(program, from, target, member, shown, span);
}

}  // namespace Agni
