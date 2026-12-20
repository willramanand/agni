#include "sema/passes/DeferredAssertions.hpp"
#include "sema/passes/DistinctTypes.hpp"
#include "sema/passes/MarkerOverrides.hpp"
#include "sema/passes/PackedFields.hpp"
#include "sema/passes/TraitValidation.hpp"

#include <exception>
#include <iostream>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include "CheckedModule.hpp"
#include "language/Capabilities.hpp"
#include "model/Annotation.hpp"
#include "model/Ast.hpp"
#include "model/BodyChecks.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/StorageLayout.hpp"
#include "model/Traits.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "sema/body/WorkerOutcome.hpp"
#include "sema/passes/DeclarationRecovery.hpp"
#include "sema/passes/Units.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"

namespace Agni
{
namespace
{
using Testing::Require;

[[nodiscard]]
auto MakePackedAnnotation() -> BuiltinAnnotation
{
    BuiltinAnnotation ann;
    ann.m_Space = "layout";
    ann.m_Name = "packed";
    ann.m_Number = 1;
    ann.m_Span = {1, 2};
    return ann;
}

[[nodiscard]]
auto MakeCleanupType(const char* name) -> Type
{
    Type type{TypeName{name}};
    auto traits = std::make_shared<TypeTraits>();
    traits->m_Cleanup = true;
    traits->m_Copyable = false;
    type.m_Traits = std::move(traits);
    return type;
}

void CheckPackedFieldRejection()
{
    const auto k_Unit = Testing::ParseModule("", "packed_test", false);
    Function dummyDrop;

    Structure clean;
    clean.m_Name = "Clean";
    clean.m_Annotations.push_back(MakePackedAnnotation());
    clean.m_Fields.push_back({"value", Type{"u32"}, {1, 2}});

    Structure packedUnion;
    packedUnion.m_Name = "PackedUnion";
    packedUnion.m_CUnion = true;
    packedUnion.m_Annotations.push_back(MakePackedAnnotation());
    packedUnion.m_Fields.push_back({"owned", MakeCleanupType("Owned"), {1, 2}});

    Structure withDrop;
    withDrop.m_Name = "WithDrop";
    withDrop.m_Destructor = &dummyDrop;
    withDrop.m_Span = {10, 18};
    withDrop.m_Annotations.push_back(MakePackedAnnotation());

    Structure withCleanupField;
    withCleanupField.m_Name = "WithCleanupField";
    withCleanupField.m_Annotations.push_back(MakePackedAnnotation());
    withCleanupField.m_Fields.push_back({"owned", MakeCleanupType("Owned"), {20, 25}});

    k_Unit->m_Module.m_Structures.push_back(std::move(clean));
    k_Unit->m_Module.m_Structures.push_back(std::move(packedUnion));
    k_Unit->m_Module.m_Structures.push_back(std::move(withDrop));
    k_Unit->m_Module.m_Structures.push_back(std::move(withCleanupField));

    DeclarationRecovery recovery;
    CheckPackedFields(*k_Unit, recovery);

    const auto& diags = k_Unit->m_Source->m_Diagnostics;
    Require(diags.size() == 2, "expected 2 E0833 diagnostics for packed structs");
    Require(diags[0].m_Code == "E0833" && diags[0].m_Span.m_Start == 10, "packed struct destructor was not rejected");
    Require(diags[1].m_Code == "E0833" && diags[1].m_Span.m_Start == 20, "packed cleanup field was not rejected");
    Require(!k_Unit->m_Module.m_Structures[0].m_Poisoned && !k_Unit->m_Module.m_Structures[1].m_Poisoned,
            "clean packed struct or c union should not be poisoned");
    Require(k_Unit->m_Module.m_Structures[2].m_Poisoned && k_Unit->m_Module.m_Structures[3].m_Poisoned,
            "invalid packed structs should be poisoned");
}

void CheckMarkerOverrideRejection()
{
    const auto k_NonStdUnit = Testing::ParseModule("", "user_mod", false);
    {
        Structure plain;
        plain.m_Name = "Plain";
        plain.m_Type = Type{"Plain"};
        plain.m_UnsafeShare = true;
        plain.m_Fields.push_back({"x", Type{"i32"}, {1, 2}});
        k_NonStdUnit->m_Module.m_Structures.push_back(std::move(plain));

        ConformanceDecl decl;
        decl.m_InterfaceType = Type{"Share"};
        decl.m_Target = Type{"Plain"};
        decl.m_UnsafeMarker = true;
        decl.m_Owner = 0;
        decl.m_Span = {5, 10};
        k_NonStdUnit->m_Module.m_Conformances.push_back(std::move(decl));

        DeclarationRecovery recovery;
        CheckRedundantMarkerOverrides(*k_NonStdUnit, recovery);
        Require(k_NonStdUnit->m_Source->m_Diagnostics.empty(), "non-std unit should skip redundant override check");
    }

    const auto k_StdUnit = Testing::ParseModule("", "std_mod", false);
    k_StdUnit->m_ShippedStd = true;
    {
        Structure shareStruct;
        shareStruct.m_Name = "ShareBox";
        shareStruct.m_Type = Type{"ShareBox"};
        shareStruct.m_UnsafeShare = true;
        shareStruct.m_Fields.push_back({"x", Type{"i32"}, {1, 2}});

        Structure hydratedStruct;
        hydratedStruct.m_Name = "HydratedBox";
        hydratedStruct.m_Type = Type{"HydratedBox"};
        hydratedStruct.m_UnsafeShare = true;
        hydratedStruct.m_SnapshotHydrated = true;
        hydratedStruct.m_Fields.push_back({"x", Type{"i32"}, {1, 2}});

        Enumeration reloadEnum;
        reloadEnum.m_Name = "ReloadTag";
        reloadEnum.m_Type = Type{"ReloadTag"};
        reloadEnum.m_UnsafeReloadSafe = true;

        k_StdUnit->m_Module.m_Structures.push_back(std::move(shareStruct));
        k_StdUnit->m_Module.m_Structures.push_back(std::move(hydratedStruct));
        k_StdUnit->m_Module.m_Enumerations.push_back(std::move(reloadEnum));

        ConformanceDecl shareDecl;
        shareDecl.m_InterfaceType = Type{"Share"};
        shareDecl.m_Target = Type{"ShareBox"};
        shareDecl.m_UnsafeMarker = true;
        shareDecl.m_Owner = 0;
        shareDecl.m_Span = {11, 15};

        ConformanceDecl hydratedDecl;
        hydratedDecl.m_InterfaceType = Type{"Share"};
        hydratedDecl.m_Target = Type{"HydratedBox"};
        hydratedDecl.m_UnsafeMarker = true;
        hydratedDecl.m_Owner = 1;
        hydratedDecl.m_Span = {21, 25};

        ConformanceDecl reloadDecl;
        reloadDecl.m_InterfaceType = Type{"ReloadSafe"};
        reloadDecl.m_Target = Type{"ReloadTag"};
        reloadDecl.m_UnsafeMarker = true;
        reloadDecl.m_Owner = 0;
        reloadDecl.m_OwnerEnumeration = true;
        reloadDecl.m_Span = {31, 35};

        k_StdUnit->m_Module.m_Conformances.push_back(std::move(shareDecl));
        k_StdUnit->m_Module.m_Conformances.push_back(std::move(hydratedDecl));
        k_StdUnit->m_Module.m_Conformances.push_back(std::move(reloadDecl));

        DeclarationRecovery recovery;
        CheckRedundantMarkerOverrides(*k_StdUnit, recovery);

        const auto& diags = k_StdUnit->m_Source->m_Diagnostics;
        Require(diags.size() == 2, "expected E0863 and E0864 for redundant std marker overrides");
        Require(diags[0].m_Code == "E0863" && diags[0].m_Span.m_Start == 11,
                "redundant Share override did not emit E0863");
        Require(diags[1].m_Code == "E0864" && diags[1].m_Span.m_Start == 31,
                "redundant ReloadSafe override did not emit E0864");
        Require(k_StdUnit->m_Module.m_Conformances[0].m_Poisoned && !k_StdUnit->m_Module.m_Conformances[1].m_Poisoned &&
                    k_StdUnit->m_Module.m_Conformances[2].m_Poisoned,
                "poisoning state mismatch on marker override conformances");
    }
}

void CheckDistinctAndEnumValidation()
{
    const auto k_Unit = Testing::ParseModule("", "distinct_test", false);
    Function dummyDrop;

    Structure badReprCEnum;
    badReprCEnum.m_Name = "BadRepr";
    badReprCEnum.m_Distinct = true;
    badReprCEnum.m_CEnum = true;
    badReprCEnum.m_Fields.push_back({"repr", Type{"i128"}, {1, 5}});

    Structure dupConstCEnum;
    dupConstCEnum.m_Name = "DupConst";
    dupConstCEnum.m_Distinct = true;
    dupConstCEnum.m_CEnum = true;
    dupConstCEnum.m_Fields.push_back({"repr", Type{"i32"}, {6, 9}});
    dupConstCEnum.m_CEnumMembers.push_back({"A", "1", {10, 11}});
    dupConstCEnum.m_CEnumMembers.push_back({"A", "2", {12, 13}});

    Structure methodCollisionDistinct;
    methodCollisionDistinct.m_Name = "Id";
    methodCollisionDistinct.m_Distinct = true;
    methodCollisionDistinct.m_Fields.push_back({"repr", Type{"u32"}, {14, 17}});

    Structure dropDistinct;
    dropDistinct.m_Name = "DropDistinct";
    dropDistinct.m_Distinct = true;
    dropDistinct.m_Destructor = &dummyDrop;
    dropDistinct.m_Span = {20, 32};
    dropDistinct.m_Fields.push_back({"repr", Type{"u32"}, {25, 28}});

    Structure nonCopyDistinct;
    nonCopyDistinct.m_Name = "NonCopyDistinct";
    nonCopyDistinct.m_Distinct = true;
    nonCopyDistinct.m_Fields.push_back({"repr", MakeCleanupType("Owned"), {35, 40}});

    Structure validCEnum;
    validCEnum.m_Name = "ValidC";
    validCEnum.m_Distinct = true;
    validCEnum.m_CEnum = true;
    validCEnum.m_Fields.push_back({"repr", Type{"u8"}, {41, 43}});
    validCEnum.m_CEnumMembers.push_back({"Zero", "0", {44, 48}});

    k_Unit->m_Module.m_Structures.push_back(std::move(badReprCEnum));
    k_Unit->m_Module.m_Structures.push_back(std::move(dupConstCEnum));
    k_Unit->m_Module.m_Structures.push_back(std::move(methodCollisionDistinct));
    k_Unit->m_Module.m_Structures.push_back(std::move(dropDistinct));
    k_Unit->m_Module.m_Structures.push_back(std::move(nonCopyDistinct));
    k_Unit->m_Module.m_Structures.push_back(std::move(validCEnum));

    Function collideFromRepr;
    collideFromRepr.m_Name = "Id.from_repr";
    collideFromRepr.m_Span = {18, 19};
    k_Unit->m_Module.m_Functions.push_back(std::move(collideFromRepr));

    Function collideRaw;
    collideRaw.m_Name = "Backed.raw";
    collideRaw.m_Span = {50, 53};
    k_Unit->m_Module.m_Functions.push_back(std::move(collideRaw));

    Enumeration unbacked;
    unbacked.m_Name = "Simple";
    unbacked.m_Variants.push_back({"First", {60, 65}, {}});
    unbacked.m_Variants.push_back({"Second", {66, 72}, {}});

    Enumeration collidingBacked;
    collidingBacked.m_Name = "Backed";
    collidingBacked.m_ReprType = Type{"u8"};

    Enumeration validBacked;
    validBacked.m_Name = "OkBacked";
    validBacked.m_ReprType = Type{"u16"};

    k_Unit->m_Module.m_Enumerations.push_back(std::move(unbacked));
    k_Unit->m_Module.m_Enumerations.push_back(std::move(collidingBacked));
    k_Unit->m_Module.m_Enumerations.push_back(std::move(validBacked));

    std::size_t cEnumRangeCalls = 0;
    std::size_t backedEnumRangeCalls = 0;
    DistinctTypeRangeChecks callbacks;
    callbacks.m_CEnumRanges = [&](const Structure& s)
    {
        Require(s.m_Name == "ValidC", "unexpected c_enum_ranges callback target");
        ++cEnumRangeCalls;
    };
    callbacks.m_BackedEnumRanges = [&](Enumeration& e)
    {
        Require(e.m_Name == "OkBacked", "unexpected backed_enum_ranges callback target");
        ++backedEnumRangeCalls;
    };

    DeclarationRecovery recovery;
    CheckDistinctTypesAndEnums(*k_Unit, recovery, callbacks);

    const auto& diags = k_Unit->m_Source->m_Diagnostics;
    Require(diags.size() == 6, "expected 6 diagnostics for distinct/enum validation");
    Require(diags[0].m_Code == "E0609" && diags[0].m_Span.m_Start == 1, "i128 c enum repr was not rejected");
    Require(diags[1].m_Code == "E0101" && diags[1].m_Span.m_Start == 12, "duplicate c enum constant was not rejected");
    Require(diags[2].m_Code == "E0101" && diags[2].m_Span.m_Start == 18,
            "distinct from_repr collision was not rejected");
    Require(diags[3].m_Code == "E0901" && diags[3].m_Span.m_Start == 20, "distinct destructor was not rejected");
    Require(diags[4].m_Code == "E0901" && diags[4].m_Span.m_Start == 35, "non-Copy distinct repr was not rejected");
    Require(diags[5].m_Code == "E0101" && diags[5].m_Span.m_Start == 50, "backed enum raw collision was not rejected");

    const auto& simpleVariants = k_Unit->m_Module.m_Enumerations[0].m_Variants;
    Require(simpleVariants[0].m_HasDiscriminant && simpleVariants[0].m_DiscriminantValue == 0 &&
                simpleVariants[1].m_HasDiscriminant && simpleVariants[1].m_DiscriminantValue == 1,
            "unbacked enum discriminants were not populated sequentially");
    Require(cEnumRangeCalls == 1 && backedEnumRangeCalls == 1, "expected range callbacks only for valid declarations");
}

void CheckTraitValidationOrchestration()
{
    auto unit = Testing::ParseModule("", "trait_validation_test", false);
    Structure validStruct;
    validStruct.m_Name = "Point";
    validStruct.m_Type = Type{"Point"};
    validStruct.m_Type.m_Traits = std::make_shared<TypeTraits>();
    validStruct.m_Fields.push_back({"x", Type{"i32"}, {1, 2}});

    Structure badPacked;
    badPacked.m_Name = "BadPacked";
    badPacked.m_Type = Type{"BadPacked"};
    badPacked.m_Type.m_Traits = std::make_shared<TypeTraits>();
    badPacked.m_Annotations.push_back(MakePackedAnnotation());
    badPacked.m_Fields.push_back({"owned", MakeCleanupType("Owned"), {15, 20}});

    Enumeration unbacked;
    unbacked.m_Name = "Tag";
    unbacked.m_Type = Type{"Tag"};
    unbacked.m_Type.m_Traits = std::make_shared<TypeTraits>();
    unbacked.m_Variants.push_back({"A", {21, 22}, {}});
    unbacked.m_Variants.push_back({"B", {23, 24}, {}});

    Enumeration backed;
    backed.m_Name = "Code";
    backed.m_Type = Type{"Code"};
    backed.m_Type.m_Traits = std::make_shared<TypeTraits>();
    backed.m_ReprType = Type{"u8"};

    unit->m_Module.m_Structures.push_back(std::move(validStruct));
    unit->m_Module.m_Structures.push_back(std::move(badPacked));
    unit->m_Module.m_Enumerations.push_back(std::move(unbacked));
    unit->m_Module.m_Enumerations.push_back(std::move(backed));

    Program program;
    program.m_Units.push_back(std::move(unit));
    program.m_NominalLayouts = std::make_unique<StringUnorderedMap<StorageLayout>>();
    const PhaseUnits k_Units(program, CheckScope::Full);
    DeclarationRecovery recovery;

    std::size_t backedCalls = 0;
    CheckTraits(program, k_Units, recovery, false,
                [&](std::size_t unitIndex)
                {
                    Require(unitIndex == 0, "unexpected unit index passed to range callback provider");
                    DistinctTypeRangeChecks checks;
                    checks.m_BackedEnumRanges = [&](Enumeration& e)
                    {
                        Require(e.m_Name == "Code", "unexpected backed enum passed to range callback");
                        ++backedCalls;
                    };
                    return checks;
                });

    Require(program.m_TraitsFinal, "CheckTraits did not mark traits_final");
    Require(program.m_StrictCapabilityPromises == k_StrictCapabilityPromises,
            "CheckTraits did not propagate strict_capability_promises");
    Require(backedCalls == 1, "CheckTraits did not invoke backed enum range callback");
    const auto& diags = program.m_Units[0]->m_Source->m_Diagnostics;
    Require(diags.size() == 1 && diags[0].m_Code == "E0833" && diags[0].m_Span.m_Start == 15,
            "CheckTraits did not report packed cleanup field diagnostic");
    const auto& variants = program.m_Units[0]->m_Module.m_Enumerations[0].m_Variants;
    Require(variants[0].m_HasDiscriminant && variants[0].m_DiscriminantValue == 0 && variants[1].m_HasDiscriminant &&
                variants[1].m_DiscriminantValue == 1,
            "CheckTraits did not populate sequential discriminants for unbacked enum");
}

void CheckDeferredStaticAssertParity()
{
    auto program = Testing::CheckModule("fn entry(){} fn inner<T>(){}");
    auto& unit = *program.m_Units.front();
    const auto& entry = unit.m_Module.m_Functions.at(0);
    const auto& inner = unit.m_Module.m_Functions.at(1);

    const auto k_FalseCond = std::make_shared<Expr>();
    k_FalseCond->m_Kind = Expr::Kind::Boolean;
    k_FalseCond->m_Text = "false";

    const ProgramStaticAssertReq k_AssertReq{&inner, k_FalseCond.get(), "boom", "test", k_FalseCond};
    const ProgramGenericCallEdge k_Edge{&entry, &inner, {Type{"u32"}}};
    const std::vector<ProgramStaticAssertReq> k_AssertReqs{k_AssertReq};
    const std::vector<ProgramGenericCallEdge> k_Edges{k_Edge};
    const std::vector<ConcreteGenericCall> k_Calls{{&entry, {}, &unit, {7, 9}}};

    const std::vector<DeferredUnitChecks> k_UnitChecks{{&unit, {}, k_Edges, k_AssertReqs, {}, k_Calls}};
    const PhaseUnits k_SnapshotUnits(program, CheckScope::DependencySnapshot);
    CheckDeferredBodyObligations(program, k_SnapshotUnits, {}, k_UnitChecks);

    Require(program.m_NonRootBodyChecks != nullptr, "snapshot check did not retain non-root body checks");
    Require(program.m_NonRootBodyChecks->m_StaticAssertReqs.size() == 1,
            "snapshot check did not save static_assert requirement");
    const auto& fullDiags = unit.m_Source->m_Diagnostics;
    Require(fullDiags.size() == 1 && fullDiags[0].m_Code == "E0835" && fullDiags[0].m_Span.m_Start == 7 &&
                fullDiags[0].m_Message == "in call to 'entry' (through 'inner'): static_assert failed: boom",
            "full deferred static_assert diagnostic mismatch");

    const auto k_FullMsg = fullDiags[0].m_Message;
    unit.m_Source->m_Diagnostics.clear();
    const std::vector<std::span<const ConcreteGenericCall>> k_DirtyCallLists{k_Calls};
    Require(CheckDirtyDeferredObligations(program, k_DirtyCallLists) == SemaBailKind::None,
            "dirty deferred static_assert check stopped unexpectedly");

    const auto& dirtyDiags = unit.m_Source->m_Diagnostics;
    Require(dirtyDiags.size() == 1 && dirtyDiags[0].m_Code == "E0835" && dirtyDiags[0].m_Span.m_Start == 7 &&
                dirtyDiags[0].m_Message == k_FullMsg,
            "dirty deferred static_assert diagnostic did not match full check");
}
} // namespace
} // namespace Agni

auto main() -> int
{
    try
    {
        Agni::CheckPackedFieldRejection();
        Agni::CheckMarkerOverrideRejection();
        Agni::CheckDistinctAndEnumValidation();
        Agni::CheckTraitValidationOrchestration();
        Agni::CheckDeferredStaticAssertParity();
    }
    catch (const std::exception& error)
    {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
