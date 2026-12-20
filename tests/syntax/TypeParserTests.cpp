#include <algorithm>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "diagnostics/Diagnostic.hpp"
#include "diagnostics/Recovery.hpp"
#include "language/Capabilities.hpp"
#include "model/Ast.hpp"
#include "model/Traits.hpp"
#include "model/Type.hpp"
#include "model/WideConstant.hpp"
#include "platform/Subprocess.hpp"
#include "sema/CheckProgram.hpp"
#include "source/PackagePlan.hpp"
#include "source/PackageSpelling.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"
#include "syntax/Layout.hpp"
#include "syntax/Lexer.hpp"
#include "syntax/Parser.hpp"
#include "syntax/Token.hpp"
#include "syntax/Trivia.hpp"

static_assert(alignof(decltype(Agni::Expr::m_Constant)) >= 16,
              "compiler constant storage must retain the alignment of its 128-bit value");

namespace
{
using Agni::Type;

void Require(bool value, const char* message)
{
    if (!value)
    {
        std::fprintf(stderr, "Type grouping test failed: %s\n", message);
        std::fflush(stderr);
        std::exit(1);
    }
}

auto ParseParameter(const std::string& spelling) -> Type
{
    Agni::Source source{"type-test.agni", "module types; fn f(value:" + spelling + "){}", {}};
    std::vector<Agni::Token> tokens;
    Agni::Module module;
    Require(Agni::TryLex(source, tokens) && Agni::TryParse(source, tokens, module), "unexpected type parse error");
    Require(source.m_Diagnostics.empty(), "unexpected type parse error");
    return module.m_Functions.at(0).m_Parameters.at(0).m_Type;
}

// Reference: the original scan-from-start definition of Source::position.
auto ScannedPosition(const std::string& text, size_t byte) -> std::pair<size_t, size_t>
{
    size_t line = 1;
    size_t column = 1;
    for (size_t i = 0; i < std::min(byte, text.size()); ++i)
    {
        const auto k_C = static_cast<unsigned char>(text[i]);
        if (k_C == '\n')
        {
            ++line;
            column = 1;
        }
        else if ((k_C & 0xc0U) != 0x80U)
        {
            ++column;
        }
    }
    return {line, column};
}

void RequireScanned(const Agni::Source& source, const char* message)
{
    // Every byte, including one just after each '\n' and positions past the end.
    for (size_t byte = 0; byte <= source.m_Text.size() + 3; ++byte)
    {
        Require(source.Position(byte) == ScannedPosition(source.m_Text, byte), message);
    }
}

void SourcePositions()
{
    const std::string k_First = "\n\nmodule caf\xc3\xa9;\r\n// \xe2\x82\xac x\n\nfn f(){}\n";
    Agni::Source source{"positions.agni", k_First, {}};
    RequireScanned(source, "unvalidated position must match a scan from the file start");
    Require(source.TryValidate(), "validate positions fixture");
    Require(source.m_LineStarts.size() == 7, "validate must index every line start");
    RequireScanned(source, "indexed position must match a scan from the file start");
    Require(source.Position(k_First.size() + 100) == source.Position(k_First.size()),
            "positions past the end must clamp to the end");
    const Agni::Source k_Copy = source;
    RequireScanned(k_Copy, "a copied source must keep a valid index");
    // Same-size replacement before validation (the entry's text is assigned, then
    // validated): the unindexed scan reads the current text, and re-validation
    // re-indexes it.
    Agni::Source swapped{"swap.agni", "ab\ncd\nef", {}};
    RequireScanned(swapped, "unvalidated position must scan the current text");
    swapped.m_Text = "a\nbcd\nef";
    RequireScanned(swapped, "a same-size replacement must be scanned as it stands");
    Require(swapped.TryValidate(), "validate swapped fixture");
    swapped.m_Text = "abcd\ne\nf";
    Require(swapped.TryValidate(), "re-validate swapped fixture");
    RequireScanned(swapped, "re-validation must re-index a same-size replacement");
    // A size change after validation is detected and falls back to the scan.
    source.m_Text = "module x;\nfn g(){}";
    RequireScanned(source, "position must not use an index built for other text");
    source.m_Text.clear();
    Require(source.Position(5) == std::pair<size_t, size_t>{1, 1}, "empty text is line 1 column 1");
}

void DeclarationCaptureScopes()
{
    Agni::Source source{"closures.agni",
                        R"(module closures;
                           fn prior(stale: i32) {}
                           test "fresh" { discard fn(): i32 => 1; }
                           fn another(stale: i32) {}
                           bench "fresh" (b: &mut test::Bencher) { discard fn(): i32 => 2; })",
                        {}};
    std::vector<Agni::Token> tokens;
    Agni::Module module;
    Require(Agni::TryLex(source, tokens) && Agni::TryParse(source, tokens, module), "unexpected closure parse error");
    Require(source.m_Diagnostics.empty(), "unexpected closure parse error");
    const auto& test = module.m_Functions.at(4);
    const auto& bench = module.m_Functions.at(5);
    Require(test.m_Closure && test.m_ClosureOuter.empty(),
            "test closure inherited a parameter from another declaration");
    Require(bench.m_Closure && bench.m_ClosureOuter == std::vector<std::string>{"b"},
            "bench closure should see only the benchmark parameter");
}

void SealedMethodClosureScopes()
{
    Agni::Source source{"sealed.agni",
                        R"(module sealed;
                           fn Slice<T: ops::Eq + ops::Order>.bounded(self: Self) {
                               discard fn(v: T): T => v;
                           }
                           fn SliceMut.generic<U>(self: Self) {
                               discard fn(v: T, other: U): U => other;
                           }
                           fn Option.plain(self: Self) {
                               discard fn(v: T): T => v;
                               discard fn(v: i32): i32 => v;
                           }
                           fn unrelated() { discard fn(v: T): T => v; })",
                        {}};
    std::vector<Agni::Token> tokens;
    Agni::Module module;
    Require(Agni::TryLex(source, tokens) && Agni::TryParse(source, tokens, module),
            "unexpected sealed method parse error");
    Require(source.m_Diagnostics.empty(), "unexpected sealed method parse error");
    const auto& bounded = module.m_Functions.at(4).m_Generics;
    Require(bounded.size() == 1 && bounded[0].m_Name == "T" &&
                bounded[0].m_Bounds == std::vector<std::string>{"ops.Eq", "ops.Order"},
            "Slice closure lost the owner's bounds");
    const auto& generic = module.m_Functions.at(5).m_Generics;
    Require(generic.size() == 2 && generic[0].m_Name == "T" && generic[1].m_Name == "U",
            "SliceMut closure needs the owner parameter before the method parameter");
    const auto& plain = module.m_Functions.at(6).m_Generics;
    Require(plain.size() == 1 && plain[0].m_Name == "T" && plain[0].m_Bounds.empty(),
            "Option closure should inherit only the unbounded element type");
    Require(module.m_Functions.at(7).m_Generics.empty() && module.m_Functions.at(8).m_Generics.empty(),
            "owner parameter leaked into a concrete closure or the next declaration");
}

void StorageCapabilities()
{
    Type parameter{"9"};
    parameter.m_Form = Type::Form::Parameter;
    Require(Agni::IsConstArgument(Type{"-17"}) && Agni::IsConstArgument(Type{"0"}) && !Agni::IsConstArgument(Type{}) &&
                !Agni::IsConstArgument(Type{"u32"}) && !Agni::IsConstArgument(parameter),
            "constant generic argument tag");
    const auto k_Check = [](const Type& value, bool copyable, bool cleanup)
    {
        const auto k_Both = value.Caps();
        Require(k_Both.m_Copyable == copyable && k_Both.m_Cleanup == cleanup, "combined storage capabilities");
        Require(value.Copyable() == copyable && value.NeedsCleanup() == cleanup,
                "single-bit queries must agree with the combined query");
    };
    const auto k_Item = Type{"Item"};
    const auto k_Owner = Type::Compose(Type::Form::Owner, k_Item);
    const auto k_Exclusive = Type::Compose(Type::Form::MutableReference, k_Item);
    k_Check(k_Item, true, false);
    k_Check(k_Owner, false, true);
    k_Check(k_Exclusive, false, false);
    k_Check(Type::Compose(Type::Form::SharedReference, k_Owner), true, false);
    k_Check(Type::Compose(Type::Form::Pointer, k_Owner), true, false);
    k_Check(Type::Compose(Type::Form::ConstPointer, k_Owner), true, false);
    k_Check(Type::FunctionPointer({k_Owner}, k_Owner), true, false);
    k_Check(Type::FnInterfaceType("FnOnce", {k_Item}, k_Owner), true, false);
    const auto k_View = Type::Array(k_Item, Type::k_Unsized);
    k_Check(Type::Compose(Type::Form::SharedReference, k_View), true, false);
    k_Check(Type::Compose(Type::Form::MutableReference, k_View), false, false);

    // Losing Copy in the first arm cannot suppress cleanup in the second.
    k_Check(Type::Result(k_Exclusive, Type::Compose(Type::Form::Optional, k_Owner)), false, true);
    k_Check(Type::Result(Type::Array(k_Owner, 2), k_Item), false, true);
    k_Check(Type::Result(k_Item, k_Exclusive), false, false);
    auto aggregate = Agni::Caps::Aggregate(false, true);
    Require(!aggregate.m_Copyable && !aggregate.m_Cleanup, "linear root without a destructor");
    aggregate.Include(k_Owner);
    Require(!aggregate.m_Copyable && aggregate.m_Cleanup, "owner in a linear aggregate");
    aggregate = Agni::Caps::Aggregate(true, false);
    Require(!aggregate.m_Copyable && aggregate.m_Cleanup, "destructor on an empty aggregate");

    // A declaration can acquire a destructor after signature resolution.
    // Neither a previous query nor a different parameter scope supplies the
    // answer.
    Type pending{"Pending"};
    pending.m_Traits = std::make_shared<Agni::TypeTraits>();
    const auto k_Nested = Type::Array(Type::Compose(Type::Form::Optional, pending), 2);
    k_Check(k_Nested, true, false);
    pending.m_Traits->m_Copyable = false;
    pending.m_Traits->m_Cleanup = true;
    k_Check(k_Nested, false, true);
    Type opaque{"T"};
    opaque.m_Form = Type::Form::Parameter;
    opaque.m_ParameterScope = "first";
    auto bounded = opaque;
    bounded.m_ParameterScope = "second";
    bounded.m_Traits = std::make_shared<Agni::TypeTraits>();
    k_Check(opaque, false, false);
    k_Check(bounded, true, false);
    k_Check(opaque, false, false);
}

void CheckTypeParser()
{
    DeclarationCaptureScopes();
    SealedMethodClosureScopes();
    SourcePositions();
    Agni::Source preserved{"syntax-layout.agni",
                           "\xef\xbb\xbfmodule syntax; // café\r\n/* keep\n * text */\nfn "
                           "f(x:Result<i32,Result<i32,i32>>){var y:Result<i32,i32>=ok(x);discard "
                           "y;}\n",
                           {}};
    std::vector<Agni::Trivia> trivia;
    std::vector<Agni::Token> originalTokens;
    Require(Agni::TryLex(preserved, originalTokens, &trivia), "lex layout fixture");
    std::vector<Agni::Span> pieces;
    for (const auto& token : originalTokens)
    {
        if (token.m_Kind != Agni::Token::Kind::End)
        {
            pieces.push_back(token.m_Span);
        }
    }
    for (const auto& part : trivia)
    {
        pieces.push_back(part.m_Span);
    }
    std::sort(pieces.begin(), pieces.end(),
              [](auto left, auto right)
              {
                  return left.m_Start < right.m_Start;
              });
    size_t position = 0;
    for (const auto k_Part : pieces)
    {
        Require(k_Part.m_Start == position && k_Part.m_End > k_Part.m_Start,
                "tokens and trivia must partition every original byte exactly once");
        position = k_Part.m_End;
    }
    Require(position == preserved.m_Text.size(), "lossless token stream must include trailing trivia");
    Agni::SyntaxLayout layout;
    Agni::Module parsedLayout;
    Require(Agni::TryParse(preserved, originalTokens, parsedLayout, {.m_Layout = &layout}),
            "layout collection must preserve parser acceptance");
    Require(preserved.m_Diagnostics.empty(), "layout collection must preserve parser acceptance");
    size_t previous = 0;
    for (const auto& token : layout.m_Tokens)
    {
        Require(token.m_Span.m_Start >= previous && token.m_Span.m_End > token.m_Span.m_Start,
                "logical syntax tokens must occur once in source order");
        Require(preserved.m_Text.substr(token.m_Span.m_Start, token.m_Span.m_End - token.m_Span.m_Start) ==
                    token.m_Text,
                "logical tokens must retain exact source spans");
        previous = token.m_Span.m_End;
    }
    Require(std::count_if(layout.m_Tokens.begin(), layout.m_Tokens.end(),
                          [](const auto& token)
                          {
                              return token.m_Text == ">";
                          }) == 3,
            "generic closers must expose parser token splits");
    struct PaddedConstant
    {
        char m_Prefix = 0;
        Agni::WideConstant m_Constant;
    };
    static_assert(offsetof(PaddedConstant, m_Constant) % 16 == 0);
    static_assert(sizeof(PaddedConstant) % 16 == 0);
    std::vector<PaddedConstant> constants(32);
    using UnsignedWide = unsigned _BitInt(256);
    const auto k_Large = static_cast<Agni::Wide>(UnsignedWide{1} << 100U);
    for (size_t i = 0; i < constants.size(); ++i)
    {
        constants[i].m_Constant = i % 2 ? k_Large : -k_Large;
    }
    for (size_t i = 0; i < constants.size(); ++i)
    {
        Require(static_cast<bool>(constants[i].m_Constant) && *constants[i].m_Constant == (i % 2 ? k_Large : -k_Large),
                "wide constants must survive aligned aggregate/array storage");
        constants[i].m_Constant.Reset();
        Require(!constants[i].m_Constant, "wide constant reset must clear presence");
    }
    // D44: the host integer holds far past u128 (fold intermediates), both signs.
    for (const auto k_Huge :
         {static_cast<Agni::Wide>(UnsignedWide{1} << 200U), -static_cast<Agni::Wide>(UnsignedWide{1} << 254U) * 2})
    {
        constants[0].m_Constant = k_Huge;
        const bool k_Ok = k_Huge > 0 ? (static_cast<UnsignedWide>(k_Huge) >> 200U) == 1U
                                     : (static_cast<UnsignedWide>(k_Huge) >> 255U) == 1U;
        Require(*constants[0].m_Constant == k_Huge && k_Ok, "wide constants must keep 2^200 and -2^255");
    }
    auto resource = Type{"Resource"};
    resource.m_Traits = std::make_shared<Agni::TypeTraits>();
    resource.m_Traits->m_Copyable = false;
    resource.m_Traits->m_Cleanup = true;
    auto unwrapped = Type::Compose(Type::Form::Owner, resource);
    unwrapped = *unwrapped.m_Element;
    Require(unwrapped == resource && !unwrapped.Copyable() && unwrapped.NeedsCleanup(),
            "assigning from an owned child must preserve its lifetime and traits");
    auto optionalReference = ParseParameter("&Enemy?");
    Require(optionalReference.m_Form == Type::Form::Optional &&
                optionalReference.m_Element->m_Form == Type::Form::SharedReference &&
                optionalReference.m_Element->m_Element->m_Name == "Enemy",
            "&T? must be an optional reference");
    Require(optionalReference == ParseParameter("(&Enemy)?"), "parenthesized reference identity");
    auto referenceToOptional = ParseParameter("&(Enemy?)");
    Require(referenceToOptional.m_Form == Type::Form::SharedReference &&
                referenceToOptional.m_Element->m_Form == Type::Form::Optional,
            "&(T?) must borrow optional storage");
    Require(referenceToOptional != optionalReference, "reference/optional grouping is nominally distinct");
    auto mutableReference = ParseParameter("&mut Enemy?");
    Require(mutableReference.m_Form == Type::Form::Optional &&
                mutableReference.m_Element->m_Form == Type::Form::MutableReference,
            "&mut T? must be an optional exclusive reference");
    auto mutableOptional = ParseParameter("&mut (Enemy?)");
    Require(mutableOptional.m_Form == Type::Form::MutableReference &&
                mutableOptional.m_Element->m_Form == Type::Form::Optional,
            "&mut (T?) must borrow optional storage exclusively");
    auto optionalOwner = ParseParameter("own Image?");
    Require(optionalOwner.m_Form == Type::Form::Optional && optionalOwner.m_Element->m_Form == Type::Form::Owner,
            "own T? must be an optional owner");
    Require(optionalOwner == ParseParameter("(own Image)?"), "optional owner identity");
    auto ownerOfOptional = ParseParameter("own (Image?)");
    Require(ownerOfOptional.m_Form == Type::Form::Owner && ownerOfOptional.m_Element->m_Form == Type::Form::Optional,
            "own (T?) must own optional storage");
    Require(ownerOfOptional != optionalOwner, "owner/optional grouping differs");
    Require(ParseParameter("(((i32)))") == Type{"i32"}, "grouping must preserve scalar identity");
    Require(ParseParameter("(game::Value)?") == ParseParameter("game::Value?"), "qualified optional identity");
    auto nested = ParseParameter("(i32?)?");
    Require(nested.m_Form == Type::Form::Optional && nested.m_Element->m_Form == Type::Form::Optional,
            "explicit grouping preserves nested optional layers");
    Require(ParseParameter(nested.m_Name) == nested, "rendered nested type must preserve grouping");
    auto result = ParseParameter("Result<i32, Error>");
    Require(result.m_Form == Type::Form::Result && *result.m_Element == Type{"i32"} && *result.m_Error == Type{"Error"},
            "Result preserves distinct success and error types");
    Require(ParseParameter(result.m_Name) == result, "rendered result must preserve type identity");
    Require(ParseParameter("Result<Result<void,E>,E>").m_Element->m_Element->m_Name == "void",
            "adjacent closing angles must parse nested result types");
    const auto k_OwnedResult = Type::Result(resource, Type{"i32"});
    Require(!k_OwnedResult.Copyable() && k_OwnedResult.NeedsCleanup(), "Result propagates payload resource traits");
    Require(Type::Result(Type{"i32"}, resource).NeedsCleanup(), "Result error payload also participates in cleanup");
    const auto k_NestedResult = Type::Result(Type::Result(resource, Type{"i32"}), Type{"bool"});
    Require(!k_NestedResult.Copyable() && k_NestedResult.NeedsCleanup(),
            "nested results propagate resource traits through success and error "
            "layers");
    Require(Type::Compose(Type::Form::Optional, k_NestedResult).ContainsResult(),
            "optional result storage retains handling obligations");
    auto container = Type{"Container"};
    container.m_Traits = std::make_shared<Agni::TypeTraits>();
    const auto k_Reference = Type::Compose(Type::Form::SharedReference, container);
    const auto k_Owner = Type::Compose(Type::Form::Owner, container);
    container.m_Traits->m_Results = true;
    // R4a.7 (D148): an owner carries its payload's obligations, a reference
    // carries none.
    Require(container.ContainsResult() && !k_Reference.ContainsResult() && k_Owner.ContainsResult(),
            "forward nominal traits must expose result storage through owners, "
            "not references");
    auto errorChild = Type::Result(Type{"i32"}, resource);
    errorChild = *errorChild.m_Error;
    Require(errorChild == resource && errorChild.NeedsCleanup(),
            "assignment from result error child retains descendant lifetime");
    Require(Type::Result(Type::Compose(Type::Form::SharedReference, Type{"i32"}), Type{"Error"}).ContainsBorrow(),
            "Result exposes borrowed payload storage to escape checking");
    for (const auto& spelling : {"i32??", "i32? ?", "(i32?)??"})
    {
        Agni::Source source{"type-test.agni", "module types; fn f(value:" + std::string(spelling) + "){}", {}};
        std::vector<Agni::Token> tokens;
        Agni::Module module;
        Require(Agni::TryLex(source, tokens) && Agni::TryParse(source, tokens, module),
                "repeated optional suffixes must parse with diagnostics");
        Require(!source.m_Diagnostics.empty() && source.m_Diagnostics[0].m_Code == "E0003",
                "repeated optional suffixes must be diagnosed");
    }
    // Interning lives for one compilation: a reset drops the table, and types
    // built before it stay valid (they own their names) and compare equal to the
    // same type built after it.
    const auto k_Kept = Type::Array(Type::Result(Type{"i32"}, Type{"Error"}), 4);
    Require(Agni::InternedTypeNameBytes() > 0, "composites are interned");
    Agni::ResetTypeInterning();
    Require(Agni::InternedTypeNameBytes() == 0, "reset drops every interned name");
    const auto k_Rebuilt = Type::Array(Type::Result(Type{"i32"}, Type{"Error"}), 4);
    Require(k_Kept == k_Rebuilt && k_Kept.m_Name.Str() == k_Rebuilt.m_Name.Str(),
            "types built before a reset stay valid and equal to rebuilt ones");
}
// D237: the entry package differs per plan (the editor makes the open file's
// package the entry), so package spellings are bound per plan and never leak
// between plans or scopes.
auto SpellingPlan(const std::string& entry) -> std::unique_ptr<Agni::SourcePlan>
{
    auto plan = std::make_unique<Agni::SourcePlan>();
    plan->m_EntryPackage = entry;
    for (const auto& [k_Id, k_Name] : {std::pair{"p_app", "app"}, std::pair{"p_lib", "lib"}})
    {
        Agni::CompilerPackage package;
        package.m_Name = package.m_Label = k_Name;
        plan->m_Packages.emplace(k_Id, package);
    }
    return plan;
}
void PackageSpellingsFollowTheirPlan()
{
    const auto k_AppEntry = SpellingPlan("p_app");
    const auto k_LibEntry = SpellingPlan("p_lib");
    const auto k_AppSpellings = Agni::BuildPackageSpellings(*k_AppEntry);
    const auto k_LibSpellings = Agni::BuildPackageSpellings(*k_LibEntry);
    const auto k_Message = std::string("expected p_lib.lib.Point, found p_app.main.Mine");
    // No plan bound and none registered: identities pass through untouched.
    Require(Agni::DisplayName("p_lib.lib.Point") == "p_lib::lib::Point", "unbound names stay as is");
    {
        const Agni::PackageSpellingScope k_Scope(k_AppSpellings);
        Require(Agni::DisplayName("p_lib.lib.Point") == "lib::lib::Point", "dependency spells by label");
        Require(Agni::DisplayName("p_app.main.Mine") == "main::Mine", "entry package spells bare");
        Require(Agni::UserText(k_Message) == "expected lib::lib.Point, found main.Mine",
                "diagnostic text uses the bound plan");
        {
            // Another plan is bound for its own work, then the first binding is back.
            const Agni::PackageSpellingScope k_Inner(k_LibSpellings);
            Require(Agni::DisplayName("p_lib.lib.Point") == "lib::Point", "inner scope: lib is the entry");
            Require(Agni::DisplayName("p_app.main.Mine") == "app::main::Mine", "inner scope: app is a dependency");
            Require(Agni::UserText(k_Message) == "expected lib.Point, found app::main.Mine",
                    "inner scope diagnostic text");
        }
        Require(Agni::DisplayName("p_lib.lib.Point") == "lib::lib::Point", "scope restores the outer plan");
        Agni::SetPackageSpellings(k_LibSpellings); // a request re-binds after re-analysis
        Require(Agni::DisplayName("p_lib.lib.Point") == "lib::Point", "set_package_spellings rebinds");
    }
    Require(Agni::DisplayName("p_lib.lib.Point") == "p_lib::lib::Point", "leaving a scope unbinds");
    // The process default (CLI) applies only while nothing is bound, and a scope
    // beats it.
    Agni::RegisterPackageNames(*k_LibEntry);
    Require(Agni::DisplayName("p_app.main.Mine") == "app::main::Mine", "default spells the CLI plan");
    {
        const Agni::PackageSpellingScope k_Scope(k_AppSpellings);
        Require(Agni::DisplayName("p_app.main.Mine") == "main::Mine", "a bound plan beats the default");
    }
    Require(Agni::DisplayName("p_app.main.Mine") == "app::main::Mine", "default is back after the scope");
}
// HX1.5 (alias-perf nit): a multi-unit pass moves each unit's new diagnostics
// to the root source on success and on Stop alike (instance placement used to
// merge on Stop only).
void MergedDiagnosticsOnBothPaths()
{
    struct Unit
    {
        Agni::Source* m_Source;
    };
    Agni::Source root{"root.agni", "module root;", {}};
    Agni::Source other{"other.agni", "module other;", {}};
    std::vector<std::unique_ptr<Unit>> units;
    units.push_back(std::make_unique<Unit>(Unit{&root}));
    units.push_back(std::make_unique<Unit>(Unit{&other}));
    other.m_Diagnostics.push_back({"E0100", "before the pass", {}, {}});
    Agni::WithMergedDiagnostics(root, units,
                                [&]
                                {
                                    Agni::Diagnostic recorded{"E0102", "recorded, no stop", {}, {}};
                                    recorded.m_Sequence = 1;
                                    other.m_Diagnostics.push_back(recorded);
                                });
    Require(root.m_Diagnostics.size() == 1 && root.m_Diagnostics[0].m_Message == "recorded, no stop",
            "a diagnostic recorded without a Stop must reach the root source");
    Agni::ClearThreadBail();
    Agni::WithMergedDiagnostics(root, units,
                                [&]
                                {
                                    other.RecordError("E0103", "stopped", Agni::Span{});
                                });
    const bool k_Stopped = Agni::HasThreadBail();
    Agni::ClearThreadBail();
    Require(k_Stopped, "a Stop must remain signaled after the merge");
    Require(root.m_Diagnostics.size() == 2 && root.m_Diagnostics[1].m_Message == "stopped",
            "a diagnostic that stops the pass must reach the root source");
}

void OptionalTypeValueContracts(const char* selfPath)
{
    Agni::OptionalType present{Type{"i32"}};
    static_assert(noexcept(present.Value()));
    static_assert(noexcept(std::as_const(present).Value()));
    Require(present.Value() == Type{"i32"}, "OptionalType::value() must return the stored type");
    present.Value() = Type{"u64"};
    Require(std::as_const(present).Value() == Type{"u64"}, "const OptionalType::value() must observe mutations");
    for (const char* flag : {"--expect-empty-optional-type-value", "--expect-empty-const-optional-type-value"})
    {
        const auto k_Out = Agni::TryCaptureProcess({selfPath, flag});
        Require(k_Out.has_value(), k_Out ? "" : k_Out.error().c_str());
        Require(k_Out->m_ExitCode != 0, "empty OptionalType::value() must abort with a non-zero exit code");
        Require(k_Out->m_Err.find("OptionalType::value() on empty value") != std::string::npos,
                "empty OptionalType::value() must report the fatal invariant");
    }
}

void WideRangeContracts(const char* selfPath)
{
    Require(Agni::Minimum(Type{"bool"}) == 0 && Agni::Maximum(Type{"bool"}) == 1, "bool range mismatch");
    Require(Agni::Minimum(Type{"i8"}) == -128 && Agni::Maximum(Type{"i8"}) == 127, "i8 range mismatch");
    Require(Agni::Minimum(Type{"u8"}) == 0 && Agni::Maximum(Type{"u8"}) == 255, "u8 range mismatch");
    for (const char* flag : {"--expect-non-integer-min", "--expect-non-integer-max"})
    {
        const auto k_Out = Agni::TryCaptureProcess({selfPath, flag});
        Require(k_Out.has_value(), k_Out ? "" : k_Out.error().c_str());
        Require(k_Out->m_ExitCode != 0, "non-integer range query must abort with a non-zero exit code");
        Require(k_Out->m_Err.find("integer range queried for a non-integer type") != std::string::npos,
                "non-integer range query must report the fatal invariant");
    }
}

void SuppressAbortDialogForProbe()
{
#ifdef _WIN32
    _set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
#endif
}
} // namespace

void CheckBuiltinAnnotations();
void CheckParserContracts();
void CheckPathSpans();
void CheckDepthLimits();

// NOLINTNEXTLINE(misc-const-correctness)
auto main(int argc, char** argv) -> int
{
    if (argc == 2)
    {
        const std::string_view k_Mode = argv[1];
        if (k_Mode == "--expect-empty-optional-type-value")
        {
            SuppressAbortDialogForProbe();
            Agni::OptionalType empty;
            (void)empty.Value();
            return 0;
        }
        if (k_Mode == "--expect-empty-const-optional-type-value")
        {
            SuppressAbortDialogForProbe();
            const Agni::OptionalType k_Empty;
            (void)k_Empty.Value();
            return 0;
        }
        if (k_Mode == "--expect-non-integer-min")
        {
            SuppressAbortDialogForProbe();
            (void)Agni::Minimum(Type{"f64"});
            return 0;
        }
        if (k_Mode == "--expect-non-integer-max")
        {
            SuppressAbortDialogForProbe();
            (void)Agni::Maximum(Type{"f64"});
            return 0;
        }
    }
    CheckDepthLimits();
    CheckBuiltinAnnotations();
    CheckParserContracts();
    CheckPathSpans();
    CheckTypeParser();
    StorageCapabilities();
    PackageSpellingsFollowTheirPlan();
    MergedDiagnosticsOnBothPaths();
    OptionalTypeValueContracts(argv[0]);
    WideRangeContracts(argv[0]);
    std::puts("Type and compiler-storage tests passed.");
    return 0;
}
