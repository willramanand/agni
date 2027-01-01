#include "sema/body/MatchIntervals.hpp"

#include <string>
#include <string_view>

#include "CheckedModule.hpp"
#include "diagnostics/Diagnostic.hpp"
#include "diagnostics/Recovery.hpp"
#include "model/Annotation.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/WideConstant.hpp"
#include "sema/body/PatternValues.hpp"
#include "source/SourceFile.hpp"

namespace Agni
{
namespace
{
using Testing::Require;
template <typename Check>
void Accept(Source& source, Check check)
{
    const auto k_Before = source.m_Diagnostics.size();
    ClearThreadBail();
    check();
    const bool k_Failed = CurrentThreadBail() != ThreadBailKind::None;
    ClearThreadBail();
    Require(!k_Failed && source.m_Diagnostics.size() == k_Before, "unexpected pattern error");
}
template <typename Check>
auto Reject(Source& source, std::string_view code, Check check) -> const Diagnostic&
{
    const auto k_Before = source.m_Diagnostics.size();
    ClearThreadBail();
    check();
    const bool k_Failed = CurrentThreadBail() == ThreadBailKind::Stop;
    ClearThreadBail();
    Require(k_Failed && source.m_Diagnostics.size() == k_Before + 1 && source.m_Diagnostics.back().m_Code == code,
            "unexpected pattern diagnostic");
    return source.m_Diagnostics.back();
}
void TestOverlaps()
{
    Program program;
    Source source;
    source.m_Text = "01234567890123456789";
    MatchIntervals matches;
    MatchValuePattern pattern;
    pattern.m_Span = {1, 2};
    matches.Add(source, pattern, 10, 12, 1, false);
    pattern.m_Span = {4, 5};
    matches.Add(source, pattern, 0, 100, 2, false);
    pattern.m_Span = {7, 8};
    matches.Add(source, pattern, 20, 22, 3, false);
    pattern.m_Span = {10, 11};
    matches.Add(source, pattern, 30, 31, 4, true);
    const auto& diagnostic = Reject(source, "E0311",
                                    [&]
                                    {
                                        matches.Check(program, source, Type{"u8"}, true, {});
                                    });
    Require(diagnostic.m_Span.m_Start == 4 && diagnostic.m_Related.size() == 2 &&
                diagnostic.m_Related[0].first.m_Bytes.m_Start == 1 &&
                diagnostic.m_Related[1].first.m_Bytes.m_Start == 7 &&
                diagnostic.m_Related[1].second == "also overlaps (value 20)",
            "overlap origins did not follow source order");
}
void TestDomains()
{
    Program program;
    Source source;
    MatchIntervals matches;
    MatchValuePattern pattern;
    pattern.m_Exclusive = true;
    matches.Add(source, pattern, 0, 127, 1, false);
    matches.Add(source, pattern, 127, 128, 2, true);
    matches.Add(source, pattern, 128, 256, 3, false);
    Source wildcardSource;
    Accept(wildcardSource,
           [&]
           {
               matches.Check(program, wildcardSource, Type{"u8"}, true, {});
           });
    MatchIntervals letters;
    Source charSource;
    pattern.m_Exclusive = false;
    letters.Add(charSource, pattern, 0, 0xd7ff, 1, false);
    letters.Add(charSource, pattern, 0xe000, 0x10ffff, 2, false);
    Accept(charSource,
           [&]
           {
               letters.Check(program, charSource, Type{"char"}, false, {});
           });
    const auto& diagnostic = Reject(source, "E0310",
                                    [&]
                                    {
                                        matches.Check(program, source, Type{"u8"}, false, {});
                                    });
    Require(diagnostic.m_Message.ends_with("(first uncovered value 127)"), "guard contributed to coverage");
    pattern.m_Exclusive = true;
    const auto k_Range = SubpatternRange(source, pattern, 1, 5);
    Require(k_Range.m_Low == 1 && k_Range.m_High == 4, "half-open nested range changed");
    const auto& nested = Reject(source, "E0312",
                                [&]
                                {
                                    SubpatternRange(source, pattern, 3, 3);
                                });
    Require(nested.m_Message.starts_with("half-open range pattern"), "nested diagnostic changed");
    const auto& top = Reject(source, "E0312",
                             [&]
                             {
                                 matches.Add(source, pattern, 3, 3, 4, true);
                             });
    Require(top.m_Message == "empty range pattern: 3..3 matches no value", "guarded range was not checked");
}
void TestPatterns()
{
    Program program;
    Source source;
    Expr expression{};
    expression.m_Type = Type{"u32"};
    Reject(source, "E0102",
           [&]
           {
               PatternConstant(program, source, expression.m_Type, expression);
           });
    expression.m_Constant = Wide{42};
    Require(PatternConstant(program, source, expression.m_Type, expression) == 42, "constant not preserved");
    Reject(source, "E0102",
           [&]
           {
               PatternConstant(program, source, Type{"u8"}, expression);
           });
    MatchArm arm;
    Variant variant;
    variant.m_Name = "enabled";
    TargetPredicate os;
    os.m_Predicate = "os";
    os.m_Value = "linux";
    TargetPredicate test;
    test.m_Predicate = "build::test";
    variant.m_TargetConditions = {os, test};
    Source allowedGateSource;
    arm.m_TargetConditions = {test, os, test};
    Accept(allowedGateSource,
           [&]
           {
               CheckVariantGate(allowedGateSource, arm, variant);
           });
    Source rejectedGateSource;
    arm.m_TargetConditions = {os};
    const auto& diagnostic = Reject(rejectedGateSource, "E0122",
                                    [&]
                                    {
                                        CheckVariantGate(rejectedGateSource, arm, variant);
                                    });
    Require(diagnostic.m_Message.ends_with("@build::test @target::os(\"linux\")"), "gated conditions changed order");
}
} // namespace
} // namespace Agni
auto main() -> int
{
    Agni::TestOverlaps();
    Agni::TestDomains();
    Agni::TestPatterns();
    return 0;
}
