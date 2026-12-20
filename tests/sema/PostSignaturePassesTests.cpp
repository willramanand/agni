#include "sema/passes/DistinctTypes.hpp"
#include "sema/passes/MarkerOverrides.hpp"
#include "sema/passes/PackedFields.hpp"

#include <exception>
#include <iostream>
#include <memory>
#include <string>

#include "checked_module.h"
#include "model/annotation.h"
#include "model/declarations.h"
#include "model/function.h"
#include "model/module.h"
#include "model/traits.h"
#include "model/type.h"
#include "model/unit.h"
#include "sema/passes/declaration_recovery.h"
#include "source/source_file.h"
#include "source/span.h"

namespace crux
{
namespace
{
using testing::Require;

[[nodiscard]]
auto MakePackedAnnotation() -> BuiltinAnnotation
{
    BuiltinAnnotation ann;
    ann.space = "layout";
    ann.name = "packed";
    ann.number = 1;
    ann.span = {1, 2};
    return ann;
}

[[nodiscard]]
auto MakeCleanupType(const char* name) -> Type
{
    Type type{TypeName{name}};
    auto traits = std::make_shared<TypeTraits>();
    traits->cleanup = true;
    traits->copyable = false;
    type.traits = std::move(traits);
    return type;
}

void CheckPackedFieldRejection()
{
    auto unit = testing::ParseModule("", "packed_test", false);
    Function dummyDrop;

    Structure clean;
    clean.name = "Clean";
    clean.annotations.push_back(MakePackedAnnotation());
    clean.fields.push_back({"value", Type{"u32"}, {1, 2}});

    Structure packedUnion;
    packedUnion.name = "PackedUnion";
    packedUnion.c_union = true;
    packedUnion.annotations.push_back(MakePackedAnnotation());
    packedUnion.fields.push_back({"owned", MakeCleanupType("Owned"), {1, 2}});

    Structure withDrop;
    withDrop.name = "WithDrop";
    withDrop.destructor = &dummyDrop;
    withDrop.span = {10, 18};
    withDrop.annotations.push_back(MakePackedAnnotation());

    Structure withCleanupField;
    withCleanupField.name = "WithCleanupField";
    withCleanupField.annotations.push_back(MakePackedAnnotation());
    withCleanupField.fields.push_back({"owned", MakeCleanupType("Owned"), {20, 25}});

    unit->module.structures.push_back(std::move(clean));
    unit->module.structures.push_back(std::move(packedUnion));
    unit->module.structures.push_back(std::move(withDrop));
    unit->module.structures.push_back(std::move(withCleanupField));

    DeclarationRecovery recovery;
    CheckPackedFields(*unit, recovery);

    const auto& diags = unit->source->diagnostics;
    Require(diags.size() == 2, "expected 2 E0833 diagnostics for packed structs");
    Require(diags[0].code == "E0833" && diags[0].span.start == 10, "packed struct destructor was not rejected");
    Require(diags[1].code == "E0833" && diags[1].span.start == 20, "packed cleanup field was not rejected");
    Require(!unit->module.structures[0].poisoned && !unit->module.structures[1].poisoned,
            "clean packed struct or c union should not be poisoned");
    Require(unit->module.structures[2].poisoned && unit->module.structures[3].poisoned,
            "invalid packed structs should be poisoned");
}

void CheckMarkerOverrideRejection()
{
    auto nonStdUnit = testing::ParseModule("", "user_mod", false);
    {
        Structure plain;
        plain.name = "Plain";
        plain.type = Type{"Plain"};
        plain.unsafe_share = true;
        plain.fields.push_back({"x", Type{"i32"}, {1, 2}});
        nonStdUnit->module.structures.push_back(std::move(plain));

        ConformanceDecl decl;
        decl.interface_type = Type{"Share"};
        decl.target = Type{"Plain"};
        decl.unsafe_marker = true;
        decl.owner = 0;
        decl.span = {5, 10};
        nonStdUnit->module.conformances.push_back(std::move(decl));

        DeclarationRecovery recovery;
        CheckRedundantMarkerOverrides(*nonStdUnit, recovery);
        Require(nonStdUnit->source->diagnostics.empty(), "non-std unit should skip redundant override check");
    }

    auto stdUnit = testing::ParseModule("", "std_mod", false);
    stdUnit->shipped_std = true;
    {
        Structure shareStruct;
        shareStruct.name = "ShareBox";
        shareStruct.type = Type{"ShareBox"};
        shareStruct.unsafe_share = true;
        shareStruct.fields.push_back({"x", Type{"i32"}, {1, 2}});

        Structure hydratedStruct;
        hydratedStruct.name = "HydratedBox";
        hydratedStruct.type = Type{"HydratedBox"};
        hydratedStruct.unsafe_share = true;
        hydratedStruct.snapshot_hydrated = true;
        hydratedStruct.fields.push_back({"x", Type{"i32"}, {1, 2}});

        Enumeration reloadEnum;
        reloadEnum.name = "ReloadTag";
        reloadEnum.type = Type{"ReloadTag"};
        reloadEnum.unsafe_reload_safe = true;

        stdUnit->module.structures.push_back(std::move(shareStruct));
        stdUnit->module.structures.push_back(std::move(hydratedStruct));
        stdUnit->module.enumerations.push_back(std::move(reloadEnum));

        ConformanceDecl shareDecl;
        shareDecl.interface_type = Type{"Share"};
        shareDecl.target = Type{"ShareBox"};
        shareDecl.unsafe_marker = true;
        shareDecl.owner = 0;
        shareDecl.span = {11, 15};

        ConformanceDecl hydratedDecl;
        hydratedDecl.interface_type = Type{"Share"};
        hydratedDecl.target = Type{"HydratedBox"};
        hydratedDecl.unsafe_marker = true;
        hydratedDecl.owner = 1;
        hydratedDecl.span = {21, 25};

        ConformanceDecl reloadDecl;
        reloadDecl.interface_type = Type{"ReloadSafe"};
        reloadDecl.target = Type{"ReloadTag"};
        reloadDecl.unsafe_marker = true;
        reloadDecl.owner = 0;
        reloadDecl.owner_enumeration = true;
        reloadDecl.span = {31, 35};

        stdUnit->module.conformances.push_back(std::move(shareDecl));
        stdUnit->module.conformances.push_back(std::move(hydratedDecl));
        stdUnit->module.conformances.push_back(std::move(reloadDecl));

        DeclarationRecovery recovery;
        CheckRedundantMarkerOverrides(*stdUnit, recovery);

        const auto& diags = stdUnit->source->diagnostics;
        Require(diags.size() == 2, "expected E0863 and E0864 for redundant std marker overrides");
        Require(diags[0].code == "E0863" && diags[0].span.start == 11, "redundant Share override did not emit E0863");
        Require(diags[1].code == "E0864" && diags[1].span.start == 31,
                "redundant ReloadSafe override did not emit E0864");
        Require(stdUnit->module.conformances[0].poisoned && !stdUnit->module.conformances[1].poisoned &&
                    stdUnit->module.conformances[2].poisoned,
                "poisoning state mismatch on marker override conformances");
    }
}

void CheckDistinctAndEnumValidation()
{
    auto unit = testing::ParseModule("", "distinct_test", false);
    Function dummyDrop;

    Structure badReprCEnum;
    badReprCEnum.name = "BadRepr";
    badReprCEnum.distinct = true;
    badReprCEnum.c_enum = true;
    badReprCEnum.fields.push_back({"repr", Type{"i128"}, {1, 5}});

    Structure dupConstCEnum;
    dupConstCEnum.name = "DupConst";
    dupConstCEnum.distinct = true;
    dupConstCEnum.c_enum = true;
    dupConstCEnum.fields.push_back({"repr", Type{"i32"}, {6, 9}});
    dupConstCEnum.c_enum_members.push_back({"A", "1", {10, 11}});
    dupConstCEnum.c_enum_members.push_back({"A", "2", {12, 13}});

    Structure methodCollisionDistinct;
    methodCollisionDistinct.name = "Id";
    methodCollisionDistinct.distinct = true;
    methodCollisionDistinct.fields.push_back({"repr", Type{"u32"}, {14, 17}});

    Structure dropDistinct;
    dropDistinct.name = "DropDistinct";
    dropDistinct.distinct = true;
    dropDistinct.destructor = &dummyDrop;
    dropDistinct.span = {20, 32};
    dropDistinct.fields.push_back({"repr", Type{"u32"}, {25, 28}});

    Structure nonCopyDistinct;
    nonCopyDistinct.name = "NonCopyDistinct";
    nonCopyDistinct.distinct = true;
    nonCopyDistinct.fields.push_back({"repr", MakeCleanupType("Owned"), {35, 40}});

    Structure validCEnum;
    validCEnum.name = "ValidC";
    validCEnum.distinct = true;
    validCEnum.c_enum = true;
    validCEnum.fields.push_back({"repr", Type{"u8"}, {41, 43}});
    validCEnum.c_enum_members.push_back({"Zero", "0", {44, 48}});

    unit->module.structures.push_back(std::move(badReprCEnum));
    unit->module.structures.push_back(std::move(dupConstCEnum));
    unit->module.structures.push_back(std::move(methodCollisionDistinct));
    unit->module.structures.push_back(std::move(dropDistinct));
    unit->module.structures.push_back(std::move(nonCopyDistinct));
    unit->module.structures.push_back(std::move(validCEnum));

    Function collideFromRepr;
    collideFromRepr.name = "Id.from_repr";
    collideFromRepr.span = {18, 19};
    unit->module.functions.push_back(std::move(collideFromRepr));

    Function collideRaw;
    collideRaw.name = "Backed.raw";
    collideRaw.span = {50, 53};
    unit->module.functions.push_back(std::move(collideRaw));

    Enumeration unbacked;
    unbacked.name = "Simple";
    unbacked.variants.push_back({"First", {60, 65}, {}});
    unbacked.variants.push_back({"Second", {66, 72}, {}});

    Enumeration collidingBacked;
    collidingBacked.name = "Backed";
    collidingBacked.repr_type = Type{"u8"};

    Enumeration validBacked;
    validBacked.name = "OkBacked";
    validBacked.repr_type = Type{"u16"};

    unit->module.enumerations.push_back(std::move(unbacked));
    unit->module.enumerations.push_back(std::move(collidingBacked));
    unit->module.enumerations.push_back(std::move(validBacked));

    std::size_t cEnumRangeCalls = 0;
    std::size_t backedEnumRangeCalls = 0;
    DistinctTypeRangeChecks callbacks;
    callbacks.cEnumRanges = [&](const Structure& s)
    {
        Require(s.name == "ValidC", "unexpected c_enum_ranges callback target");
        ++cEnumRangeCalls;
    };
    callbacks.backedEnumRanges = [&](Enumeration& e)
    {
        Require(e.name == "OkBacked", "unexpected backed_enum_ranges callback target");
        ++backedEnumRangeCalls;
    };

    DeclarationRecovery recovery;
    CheckDistinctTypesAndEnums(*unit, recovery, callbacks);

    const auto& diags = unit->source->diagnostics;
    Require(diags.size() == 6, "expected 6 diagnostics for distinct/enum validation");
    Require(diags[0].code == "E0609" && diags[0].span.start == 1, "i128 c enum repr was not rejected");
    Require(diags[1].code == "E0101" && diags[1].span.start == 12, "duplicate c enum constant was not rejected");
    Require(diags[2].code == "E0101" && diags[2].span.start == 18, "distinct from_repr collision was not rejected");
    Require(diags[3].code == "E0901" && diags[3].span.start == 20, "distinct destructor was not rejected");
    Require(diags[4].code == "E0901" && diags[4].span.start == 35, "non-Copy distinct repr was not rejected");
    Require(diags[5].code == "E0101" && diags[5].span.start == 50, "backed enum raw collision was not rejected");

    const auto& simpleVariants = unit->module.enumerations[0].variants;
    Require(simpleVariants[0].has_discriminant && simpleVariants[0].discriminant_value == 0 &&
                simpleVariants[1].has_discriminant && simpleVariants[1].discriminant_value == 1,
            "unbacked enum discriminants were not populated sequentially");
    Require(cEnumRangeCalls == 1 && backedEnumRangeCalls == 1, "expected range callbacks only for valid declarations");
}
} // namespace
} // namespace crux

auto main() -> int
{
    try
    {
        crux::CheckPackedFieldRejection();
        crux::CheckMarkerOverrideRejection();
        crux::CheckDistinctAndEnumValidation();
    }
    catch (const std::exception& error)
    {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
