#include "sema/passes/deprecation.h"

#include <exception>
#include <iostream>
#include <string>
#include <utility>

#include "checked_module.h"
#include "diagnostics/Diagnostic.hpp"
#include "model/Annotation.hpp"
#include "model/Declarations.hpp"
#include "model/Program.hpp"
#include "model/Unit.hpp"
#include "sema/passes/deprecation_scope.h"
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
  annotation.name = "deprecated";
  annotation.space = "lint";
  annotation.text = "choose another";
  annotation.more_texts = {"0.5"};
  GlobalDeclaration global;
  global.name = "old";
  global.annotations.push_back(annotation);
  const auto info = FindDeprecation(global.annotations);
  Require(info && info->since == "0.5" && info->note == "choose another",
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
  program.navigating = true;
  WarnGlobalDeprecated(program, unit, src, global, span);
  program.navigating = false;
  unit.snapshot_hydrated = true;
  WarnGlobalDeprecated(program, unit, src, global, span);
  unit.snapshot_hydrated = false;
  unit.shipped_std = true;
  WarnGlobalDeprecated(program, unit, src, global, span);
  unit.shipped_std = false;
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
              warning.m_Facts->m_Notes.at(0) == info->note,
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
  const auto& source = *program.units.front()->source;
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
