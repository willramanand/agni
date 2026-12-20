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

namespace Agni
{
namespace
{
using Testing::Require;
void TestWarning()
{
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
    const auto k_Info = FindDeprecation(global.m_Annotations);
    Require(k_Info && k_Info->m_Since == "0.5" && k_Info->m_Note == "choose another", "annotation fields changed");
    const Span k_Span{8, 11};
    {
        const DeprecatedOwnerGuard k_Owner(&global);
        WarnGlobalDeprecated(program, unit, src, global, k_Span);
        {
            const DeprecatedOwnerGuard k_Nested(&unit);
            const DeprecatedSuppressGuard k_Suppress;
            WarnGlobalDeprecated(program, unit, src, global, k_Span);
        }
        WarnGlobalDeprecated(program, unit, src, global, k_Span);
    }
    program.m_Navigating = true;
    WarnGlobalDeprecated(program, unit, src, global, k_Span);
    program.m_Navigating = false;
    unit.m_SnapshotHydrated = true;
    WarnGlobalDeprecated(program, unit, src, global, k_Span);
    unit.m_SnapshotHydrated = false;
    unit.m_ShippedStd = true;
    WarnGlobalDeprecated(program, unit, src, global, k_Span);
    unit.m_ShippedStd = false;
    WarnGlobalDeprecated(program, unit, src, global, {11, 12});
    WarnGlobalDeprecated(program, unit, src, global, {8, 8});
    Require(src.m_Warnings.empty(), "suppressed or invalid use site emitted W0937");
    WarnGlobalDeprecated(program, unit, src, global, k_Span);
    WarnGlobalDeprecated(program, unit, src, global, k_Span);
    Require(src.m_Warnings.size() == 1 && src.m_Diagnostics.empty(), "duplicate W0937 or emitted as error");
    const auto& warning = src.m_Warnings.front();
    Require(warning.m_Code == "W0937" && warning.m_Message == "'old' is deprecated (since 0.5): choose another" &&
                warning.m_Location && warning.m_Location->m_File == src.m_Path &&
                warning.m_Location->m_Start.first == 2 && warning.m_Location->m_Start.second == 3,
            "warning message or source coordinates changed");
    Require(warning.m_Facts && warning.m_Facts->m_Rule == "deprecated.use" &&
                warning.m_Facts->m_Operation == "use-deprecated" && warning.m_Facts->m_Place == "old" &&
                warning.m_Facts->m_Notes.at(0) == k_Info->m_Note,
            "warning lost diagnostic facts");
    EmitDeprecationWarning(program, unit, src, k_Span, "other", *k_Info, nullptr);
    Require(src.m_Warnings.size() == 2, "deduplication swallowed a distinct warning");
}
void TestComments()
{
    Program program;
    Unit unit;
    const auto k_Count = [&](std::string text)
    {
        Source src;
        src.m_Text = std::move(text);
        const auto k_At = src.m_Text.find("old");
        EmitDeprecationWarning(program, unit, src, {k_At, k_At + 3}, "old", {}, nullptr);
        return src.m_Warnings.size();
    };
    Require(k_Count("// agni:allow(W0937)\n@inline\nold") == 0 && k_Count("old /* allow(deprecated.use) */") == 0 &&
                k_Count("old // NOlint") == 0,
            "valid suppression comment ignored");
    Require(k_Count("\"// no"
                    "lint\" old") == 1 &&
                k_Count("// allow(W0937)\n\nold") == 1 && k_Count("// allow(W0937)\nnew\nold") == 1 &&
                k_Count("old // allow(W0999)") == 1,
            "string, unrelated comment or rule suppressed a warning");
}
void TestUseSite()
{
    const auto k_Program = Testing::CheckModule("@deprecated(\"choose another\") fn old(){} fn caller(){old();}");
    const auto& source = *k_Program.m_Units.front()->m_Source;
    Require(source.m_Warnings.size() == 1 && source.m_Warnings[0].m_Code == "W0937" &&
                source.m_Warnings[0].m_Span.m_Start == source.m_Text.rfind("old"),
            "checked call did not warn at the use site");
}
} // namespace
} // namespace Agni
auto main() -> int
{
    try
    {
        Agni::TestWarning();
        Agni::TestComments();
        Agni::TestUseSite();
    }
    catch (const std::exception& error)
    {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
