#include <memory>
#include <string>
#include <vector>

#include "base/StringHash.hpp"
#include "CapabilityGraph.hpp"
#include "CheckedModule.hpp"
#include "diagnostics/Recovery.hpp"
#include "language/Capabilities.hpp"
#include "model/Declarations.hpp"
#include "model/GenericParam.hpp"
#include "model/Program.hpp"
#include "model/Traits.hpp"
#include "model/Type.hpp"
#include "sema/capability/InstanceTraits.hpp"
#include "sema/generics/InstanceBorrows.hpp"
#include "sema/generics/StructuralBounds.hpp"
#include "source/SourceFile.hpp"

namespace Agni
{
namespace
{
using Testing::Require;
void TestReads()
{
    Type nominal{"test.Value"};
    nominal.m_Traits = std::make_shared<TypeTraits>();
    const auto k_Array = Type::Array(nominal, 2);
    const auto k_Result = Type::Result(Type{"i32"}, nominal);
    const auto k_Reference = Type::Compose(Type::Form::SharedReference, nominal);
    Require(ReadsNominalCopy(k_Array) && ReadsNominalPlain(k_Array) && ReadsNominalMarker(k_Array) &&
                ReadsNominalReloadSafe(k_Array),
            "array missed nominal traits");
    Require(ReadsNominalCopy(k_Result) && !ReadsNominalPlain(k_Result) && ReadsNominalMarker(k_Result) &&
                ReadsNominalReloadSafe(k_Result),
            "result read wrong obligation");
    Require(!ReadsNominalCopy(k_Reference) && !ReadsNominalPlain(k_Reference) && ReadsNominalMarker(k_Reference) &&
                !ReadsNominalReloadSafe(k_Reference),
            "reference read wrong obligation");
    Require(SatisfiesOwned(k_Array, nullptr) && !SatisfiesOwned(k_Reference, nullptr),
            "lost reference ownership boundary");
    GenericParam declared{};
    declared.m_Name = "T";
    declared.m_Ref = true;
    Require(!SatisfiesOwned(nominal, &declared) && !SatisfiesNoDrop(nominal, &declared),
            "ignored parameter restrictions");
    declared.m_PlainBound = true;
    Require(SatisfiesOwned(nominal, &declared) && SatisfiesNoDrop(nominal, &declared),
            "plain parameter lost implications");
}
void TestDeclaration()
{
    Source source;
    GenericParam bound{};
    bound.m_Name = "T";
    Require(!TryStructuralBound(source, bound, "Owned", true) && !bound.m_OwnedBound, "shadowed lookup changed bound");
    Require(TryStructuralBound(source, bound, "NoDrop", false) && bound.m_NoDropBound, "missing structural bound");
    ClearThreadBail();
    TryStructuralBound(source, bound, "NoDrop", false);
    const bool k_Duplicate = CurrentThreadBail() == ThreadBailKind::Stop;
    ClearThreadBail();
    Require(k_Duplicate && source.m_Diagnostics.size() == 1 && source.m_Diagnostics.front().m_Code == "E0101",
            "duplicate bound accepted");
    bound.m_Ref = true;
    ClearThreadBail();
    TryStructuralBound(source, bound, "Owned", false);
    const bool k_Invalid = CurrentThreadBail() == ThreadBailKind::Stop;
    ClearThreadBail();
    Require(k_Invalid && source.m_Diagnostics.size() == 2 && source.m_Diagnostics.back().m_Code == "E0102",
            "reference parameter accepted Owned");
}
void TestBorrowedInstance()
{
    Program program;
    program.m_Structures = std::make_unique<StringUnorderedMap<Structure*>>();
    Structure generic{};
    auto& p = generic.m_Generics.emplace_back();
    p.m_Name = "T";
    p.m_Ref = true;
    generic.m_WrittenFields = {Type{"T"}};
    Require(TemplateStoresRefParam(generic), "missed stored reference parameter");
    generic.m_WrittenFields.push_back(Type::Compose(Type::Form::Pointer, Type{"u8"}));
    Require(!TemplateStoresRefParam(generic), "raw pointer did not suppress inference");
    generic.m_WrittenFields.pop_back();
    Structure instance{};
    instance.m_InstanceOf = &generic;
    instance.m_Type = Type{"test.Wrap<&mut u8>"};
    instance.m_Type.m_Traits = std::make_shared<TypeTraits>();
    auto& field = instance.m_Fields.emplace_back();
    field.m_Name = "value";
    field.m_Type = Type::Compose(Type::Form::MutableReference, Type{"u8"});
    instance.m_InstanceArgs = {field.m_Type};
    program.m_Structures->emplace(instance.m_Type.m_Name, &instance);
    ComputeInstanceBorrows(instance);
    Require(instance.m_RefStruct && instance.m_Type.m_Traits->m_Borrows && instance.m_Type.m_Traits->m_MutableBorrows,
            "reference field did not propagate");
    Require(FieldLiterallyBorrows(program, instance.m_Type) &&
                !FieldLiterallyBorrows(program, Type::Compose(Type::Form::Pointer, instance.m_Type)),
            "reference walked through raw pointer");
    const auto k_Note = BorrowedInstanceNote(program, instance.m_Type);
    Require(k_Note.find("borrows via field 'value'") != std::string::npos &&
                k_Note.find("generic type argument 'T'") != std::string::npos,
            "missing borrowed instance provenance");
    Enumeration enumeration{};
    enumeration.m_Generics = generic.m_Generics;
    enumeration.m_WrittenFields = {{Type{"T"}}};
    Require(TemplateStoresRefParam(enumeration), "missed enum parameter");
    enumeration.m_Type.m_Traits = std::make_shared<TypeTraits>();
    enumeration.m_Variants.emplace_back().m_Fields.push_back(field);
    ComputeInstanceBorrows(enumeration);
    Require(enumeration.m_RefEnum && enumeration.m_Type.m_Traits->m_MutableBorrows, "lost enum borrow");
}

void TestOwnerTransferWorklist()
{
    // CR-009: A qualifying `own FnOnce(): void+Transfer` must not short-circuit
    // checking remaining sibling elements on the worklist.
    const Type k_TransferFn = Type::Compose(Type::Form::Owner, Type::FnInterfaceType("FnOnce", {}, Type{"void"}, true));
    const Type k_RawPtr = Type::Compose(Type::Form::Pointer, Type{"u8"});
    const Type k_TupleA = Type::Tuple({k_TransferFn, k_RawPtr});
    const Type k_TupleB = Type::Tuple({k_RawPtr, k_TransferFn});
    const Type k_TupleOk = Type::Tuple({k_TransferFn, Type{"i32"}});
    const std::vector<GenericParam> k_NoGenerics;
    const std::vector<uint8_t> k_NoNeeds;
    Require(!CapabilityDetail::TypeHoldsStructuralMarker(k_TupleA, CapProp::Transfer, k_NoGenerics, k_NoNeeds, "S"),
            "owner Transfer short-circuited before checking trailing raw pointer");
    Require(!CapabilityDetail::TypeHoldsStructuralMarker(k_TupleB, CapProp::Transfer, k_NoGenerics, k_NoNeeds, "S"),
            "raw pointer before Transfer owner must fail Transfer");
    Require(CapabilityDetail::TypeHoldsStructuralMarker(k_TupleOk, CapProp::Transfer, k_NoGenerics, k_NoNeeds, "S"),
            "Transfer owner with Transfer sibling must pass Transfer");
}

void TestNestedFormulaMemoization()
{
    // CR-010: Deeply nested generic instances (`Box<Box<...<T>>>`) must finish
    // instantaneously via query-local memoization and keep exact capability verdicts.
    const auto k_MakeNominal = [](const char* name)
    {
        Type t{name};
        t.m_Traits = std::make_shared<TypeTraits>();
        return t;
    };
    GenericParam gpT;
    gpT.m_Name = "T";
    gpT.m_Type = Type{"T"};
    gpT.m_Type.m_Form = Type::Form::Parameter;
    gpT.m_Type.m_ParameterScope = "nested_memo";

    Structure token;
    token.m_Type = k_MakeNominal("test.LinearTok");
    token.m_Linear = true;
    token.m_Type.m_Traits->m_LinearRoot = true;

    Structure box;
    box.m_Type = k_MakeNominal("test.Box");
    box.m_Generics = {gpT};
    box.m_Fields = {{"v", gpT.m_Type, {}}};

    constexpr size_t k_Depth = 10;
    std::vector<std::unique_ptr<Structure>> chain;
    chain.reserve(k_Depth);
    Type inner = gpT.m_Type;
    for (size_t i = 0; i < k_Depth; ++i)
    {
        auto inst = std::make_unique<Structure>();
        inst->m_Type = k_MakeNominal(("test.Box_" + std::to_string(i)).c_str());
        inst->m_Type.m_Traits->m_Parametric = true;
        inst->m_InstanceOf = &box;
        inst->m_InstanceArgs = {inner};
        inst->m_Fields = {{"v", inner, {}}};
        inner = inst->m_Type;
        chain.push_back(std::move(inst));
    }
    Structure outer;
    outer.m_Type = k_MakeNominal("test.OuterNested");
    outer.m_Generics = {gpT};
    outer.m_Fields = {{"deep", inner, {}}};

    const auto k_Graph = std::make_shared<CapFormulaGraph>();
    CapabilityGraph cg;
    cg.SetFormulaGraph(k_Graph);
    cg.Add(token);
    cg.Add(box);
    for (const auto& inst : chain)
    {
        cg.Add(*inst);
    }
    cg.Add(outer);
    static_cast<void>(cg.Settle());

    Require(box.m_CapFormulas.m_Valid && outer.m_CapFormulas.m_Valid, "nested Box chain must build valid formulas");
    const auto k_U32 = outer.m_CapFormulas.EvalAll({Type{"u32"}});
    Require(k_U32[static_cast<size_t>(CapProp::Copyable)] && k_U32[static_cast<size_t>(CapProp::Share)] &&
                k_U32[static_cast<size_t>(CapProp::Transfer)] && !k_U32[static_cast<size_t>(CapProp::Linear)],
            "nested Box<u32> verdict mismatch");
    const auto k_Tok = outer.m_CapFormulas.EvalAll({token.m_Type});
    Require(!k_Tok[static_cast<size_t>(CapProp::Copyable)] && k_Tok[static_cast<size_t>(CapProp::Linear)],
            "nested Box<LinearTok> verdict mismatch");
    const auto k_Ptr = outer.m_CapFormulas.EvalAll({Type::Compose(Type::Form::Pointer, Type{"u8"})});
    Require(k_Ptr[static_cast<size_t>(CapProp::Copyable)] && !k_Ptr[static_cast<size_t>(CapProp::Share)] &&
                !k_Ptr[static_cast<size_t>(CapProp::Transfer)],
            "nested Box<u8*> verdict mismatch");
}

void TestPlainLayoutPreservation()
{
    // CR-011: Wrapper instantiated with tightly packed vs padded args matches
    // direct Plain; concrete settled padded nested generic field stays !Plain in formulas.
    const auto k_MakeNominal = [](const char* name)
    {
        Type t{name};
        t.m_Traits = std::make_shared<TypeTraits>();
        return t;
    };
    GenericParam gpT;
    gpT.m_Name = "T";
    gpT.m_Type = Type{"T"};
    gpT.m_Type.m_Form = Type::Form::Parameter;
    gpT.m_Type.m_ParameterScope = "plain_layout";

    Structure innerPad;
    innerPad.m_Type = k_MakeNominal("test.InnerPad");
    innerPad.m_Generics = {gpT};
    innerPad.m_Fields = {{"a", Type{"u8"}, {}}, {"b", gpT.m_Type, {}}};

    Structure innerPadT;
    innerPadT.m_Type = k_MakeNominal("test.InnerPad<T>");
    innerPadT.m_Type.m_Traits->m_Parametric = true;
    innerPadT.m_InstanceOf = &innerPad;
    innerPadT.m_InstanceArgs = {gpT.m_Type};
    innerPadT.m_Fields = innerPad.m_Fields;

    Structure outerWrap;
    outerWrap.m_Type = k_MakeNominal("test.OuterWrap");
    outerWrap.m_Generics = {gpT};
    outerWrap.m_Fields = {{"inner", innerPadT.m_Type, {}}};

    Structure packedArg;
    packedArg.m_Type = k_MakeNominal("test.PackedArg");
    packedArg.m_Fields = {{"x", Type{"u8"}, {}}, {"y", Type{"u8"}, {}}};
    Structure paddedArg;
    paddedArg.m_Type = k_MakeNominal("test.PaddedArg");
    paddedArg.m_Fields = {{"x", Type{"u8"}, {}}, {"y", Type{"u32"}, {}}};

    Structure innerConcretePadded;
    innerConcretePadded.m_Type = k_MakeNominal("test.InnerPad<u32>");
    innerConcretePadded.m_InstanceOf = &innerPad;
    innerConcretePadded.m_InstanceArgs = {Type{"u32"}};
    innerConcretePadded.m_Fields = {{"a", Type{"u8"}, {}}, {"b", Type{"u32"}, {}}};

    Structure outerConcretePadded;
    outerConcretePadded.m_Type = k_MakeNominal("test.OuterConcretePadded");
    outerConcretePadded.m_Generics = {gpT};
    outerConcretePadded.m_Fields = {{"fixed", innerConcretePadded.m_Type, {}}, {"x", gpT.m_Type, {}}};

    Structure innerConcretePacked;
    innerConcretePacked.m_Type = k_MakeNominal("test.InnerPad<u8>");
    innerConcretePacked.m_InstanceOf = &innerPad;
    innerConcretePacked.m_InstanceArgs = {Type{"u8"}};
    innerConcretePacked.m_Fields = {{"a", Type{"u8"}, {}}, {"b", Type{"u8"}, {}}};

    Structure outerConcretePacked;
    outerConcretePacked.m_Type = k_MakeNominal("test.OuterConcretePacked");
    outerConcretePacked.m_Generics = {gpT};
    outerConcretePacked.m_Fields = {{"fixed", innerConcretePacked.m_Type, {}}, {"x", gpT.m_Type, {}}};

    const auto k_Graph = std::make_shared<CapFormulaGraph>();
    CapabilityGraph cg;
    cg.SetFormulaGraph(k_Graph);
    cg.Add(packedArg, false, true);
    cg.Add(paddedArg, false, false);
    cg.Add(innerPad);
    cg.Add(innerPadT);
    cg.Add(innerConcretePadded, false, false);
    cg.Add(innerConcretePacked, false, true);
    cg.Add(outerWrap);
    cg.Add(outerConcretePadded);
    cg.Add(outerConcretePacked);
    static_cast<void>(cg.Settle());

    Require(outerConcretePadded.m_CapFormulas.m_Valid && outerConcretePacked.m_CapFormulas.m_Valid,
            "outerConcrete templates must build valid formulas");
    Require(!innerConcretePadded.m_Type.Caps().m_Plain && innerConcretePacked.m_Type.Caps().m_Plain,
            "InnerPad<u32> must be !Plain purely from padding while InnerPad<u8> stays Plain");
    const auto k_ConcEval = outerConcretePadded.m_CapFormulas.EvalAll({Type{"u8"}});
    Require(!k_ConcEval[static_cast<size_t>(CapProp::Plain)],
            "concrete padded nested instance lost !Plain during formula substitution");
    const auto k_ConcPackedEval = outerConcretePacked.m_CapFormulas.EvalAll({Type{"u8"}});
    Require(k_ConcPackedEval[static_cast<size_t>(CapProp::Plain)],
            "concrete tightly packed nested instance must remain Plain");

    Structure innerU8;
    innerU8.m_Type = k_MakeNominal("test.InnerPad<u8>");
    innerU8.m_InstanceOf = &innerPad;
    innerU8.m_InstanceArgs = {Type{"u8"}};
    innerU8.m_Fields = {{"a", Type{"u8"}, {}}, {"b", Type{"u8"}, {}}};
    SettleInstanceTraits(innerU8, true);
    Structure outerU8;
    outerU8.m_Type = k_MakeNominal("test.OuterWrap<u8>");
    outerU8.m_InstanceOf = &outerWrap;
    outerU8.m_InstanceArgs = {Type{"u8"}};
    outerU8.m_Fields = {{"inner", innerU8.m_Type, {}}};
    SettleInstanceTraits(outerU8, true);
    TypeTraits directU8;
    CapabilityDetail::SettleTraitsDirect(directU8, outerU8, false, true);
    Require(outerU8.m_Type.Caps().m_Plain && directU8.m_Plain,
            "tightly packed wrapper must remain Plain for both direct and formula");

    Structure innerPacked;
    innerPacked.m_Type = k_MakeNominal("test.InnerPad<PackedArg>");
    innerPacked.m_InstanceOf = &innerPad;
    innerPacked.m_InstanceArgs = {packedArg.m_Type};
    innerPacked.m_Fields = {{"a", Type{"u8"}, {}}, {"b", packedArg.m_Type, {}}};
    SettleInstanceTraits(innerPacked, true);
    Structure outerPacked;
    outerPacked.m_Type = k_MakeNominal("test.OuterWrap<PackedArg>");
    outerPacked.m_InstanceOf = &outerWrap;
    outerPacked.m_InstanceArgs = {packedArg.m_Type};
    outerPacked.m_Fields = {{"inner", innerPacked.m_Type, {}}};
    SettleInstanceTraits(outerPacked, true);
    TypeTraits directPacked;
    CapabilityDetail::SettleTraitsDirect(directPacked, outerPacked, false, true);
    Require(outerPacked.m_Type.Caps().m_Plain && directPacked.m_Plain,
            "wrapper over tightly packed struct must match direct Plain");

    Structure innerU64;
    innerU64.m_Type = k_MakeNominal("test.InnerPad<u64>");
    innerU64.m_InstanceOf = &innerPad;
    innerU64.m_InstanceArgs = {Type{"u64"}};
    innerU64.m_Fields = {{"a", Type{"u8"}, {}}, {"b", Type{"u64"}, {}}};
    SettleInstanceTraits(innerU64, false);
    Structure outerU64;
    outerU64.m_Type = k_MakeNominal("test.OuterWrap<u64>");
    outerU64.m_InstanceOf = &outerWrap;
    outerU64.m_InstanceArgs = {Type{"u64"}};
    outerU64.m_Fields = {{"inner", innerU64.m_Type, {}}};
    SettleInstanceTraits(outerU64, true);
    TypeTraits directU64;
    CapabilityDetail::SettleTraitsDirect(directU64, outerU64, false, true);
    Require(!outerU64.m_Type.Caps().m_Plain && !directU64.m_Plain,
            "padded wrapper must reject Plain for both direct and formula");
}
} // namespace
} // namespace Agni
auto main() -> int
{
    Agni::TestReads();
    Agni::TestDeclaration();
    Agni::TestBorrowedInstance();
    Agni::TestOwnerTransferWorklist();
    Agni::TestNestedFormulaMemoization();
    Agni::TestPlainLayoutPreservation();
    return 0;
}
