#include "sema/passes/Deprecation.hpp"

#include <exception>
#include <iostream>
#include <string>
#include <utility>

#include "CheckedModule.hpp"
#include "diagnostics/Diagnostic.hpp"
#include "model/Annotation.hpp"
#include "model/Declarations.hpp"
#include "model/Program.hpp"
#include "model/Unit.hpp"
#include "sema/passes/DeprecationScope.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"
#include "syntax/Annotations.hpp"

namespace Agni {
namespace {
using testing::Require;
void TestWarning() {
  Program program;
  Unit unit;
  Source src;
  src.m_Path = "active.agni";
  src.m_Text = "first\n  old";
  BuiltinAnnotation annotation;
  annotation.m_Name = "deprecated";
  annotation.m_Space = "lint";
  annotation.m_Text = "choose another";
  annotation.m_MoreTexts = {"0.5"};
  GlobalDeclaration global;
  global.m_Name = "old";
  global.m_Annotations.push_back(annotation);
  const auto info = FindDeprecation(global.m_Annotations);
  Require(info && info->m_Since == "0.5" && info->m_Note == "choose another",
          "annotation fields changed");
  const Span span{8, 11};
  {
    const DeprecatedOwnerGuard owner(&global);
    WarnGlobalDeprecated(program, unit, src, global, span);
    {
      const DeprecatedOwnerGuard nested(&unit);
      const DeprecatedSuppressGuard suppress;
      WarnGlobalDeprecated(program, unit, src, global, span);
    }
    WarnGlobalDeprecated(program, unit, src, global, span);
  }
  program.m_Navigating = true;
  WarnGlobalDeprecated(program, unit, src, global, span);
  program.m_Navigating = false;
  unit.m_SnapshotHydrated = true;
  WarnGlobalDeprecated(program, unit, src, global, span);
  unit.m_SnapshotHydrated = false;
  unit.m_ShippedStd = true;
  WarnGlobalDeprecated(program, unit, src, global, span);
  unit.m_ShippedStd = false;
  WarnGlobalDeprecated(program, unit, src, global, {11, 12});
  WarnGlobalDeprecated(program, unit, src, global, {8, 8});
  Require(src.m_Warnings.empty(), "suppressed or invalid use site emitted W0937");
  WarnGlobalDeprecated(program, unit, src, global, span);
  WarnGlobalDeprecated(program, unit, src, global, span);
  Require(src.m_Warnings.size() == 1 && src.m_Diagnostics.empty(),
          "duplicate W0937 or emitted as error");
  const auto& warning = src.m_Warnings.front();
  Require(warning.m_Code == "W0937" &&
              warning.m_Message ==
                  "'old' is deprecated (since 0.5): choose another" &&
              warning.m_Location && warning.m_Location->m_File == src.m_Path &&
              warning.m_Location->m_Start.first == 2 &&
              warning.m_Location->m_Start.second == 3,
          "warning message or source coordinates changed");
  Require(warning.m_Facts && warning.m_Facts->m_Rule == "deprecated.use" &&
              warning.m_Facts->m_Operation == "use-deprecated" &&
              warning.m_Facts->m_Place == "old" &&
              warning.m_Facts->m_Notes.at(0) == info->m_Note,
          "warning lost diagnostic facts");
  EmitDeprecationWarning(program, unit, src, span, "other", *info, nullptr);
  Require(src.m_Warnings.size() == 2,
          "deduplication swallowed a distinct warning");
}
void TestComments() {
  Program program;
  Unit unit;
  const auto count = [&](std::string text) {
    Source src;
    src.m_Text = std::move(text);
    auto at = src.m_Text.find("old");
    EmitDeprecationWarning(program, unit, src, {at, at + 3}, "old", {},
                           nullptr);
    return src.m_Warnings.size();
  };
  Require(count("// agni:allow(W0937)\n@inline\nold") == 0 &&
              count("old /* allow(deprecated.use) */") == 0 &&
              count("old // NOlint") == 0,
          "valid suppression comment ignored");
  Require(count("\"// no"
                "lint\" old") == 1 &&
              count("// allow(W0937)\n\nold") == 1 &&
              count("// allow(W0937)\nnew\nold") == 1 &&
              count("old // allow(W0999)") == 1,
          "string, unrelated comment or rule suppressed a warning");
}
void TestUseSite() {
  const auto program = testing::CheckModule(
      "@deprecated(\"choose another\") fn old(){} fn caller(){old();}");
  const auto& source = *program.m_Units.front()->m_Source;
  Require(source.m_Warnings.size() == 1 && source.m_Warnings[0].m_Code == "W0937" &&
              source.m_Warnings[0].m_Span.m_Start == source.m_Text.rfind("old"),
          "checked call did not warn at the use site");
}
}  // namespace
}  // namespace Agni
int main() {
  try {
    Agni::TestWarning();
    Agni::TestComments();
    Agni::TestUseSite();
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
