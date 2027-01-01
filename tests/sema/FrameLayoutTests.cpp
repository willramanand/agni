#include "base/StringHash.hpp"
#include "ir/DataLayout.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/Program.hpp"
#include "model/StorageLayout.hpp"
#include "model/Traits.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "sema/async/AsyncInternal.hpp"
#include "sema/types/FrameLayout.hpp"
#include "source/SourceFile.hpp"
#include "transform/AsyncTransform.hpp"
#include <cstddef>
#include <cstdio>
#include <memory>
#include <set>
#include <utility>

namespace
{
using Agni::StringUnorderedMap;
using Agni::Structure;
using Agni::Type;

auto CheckDependentFrames() -> bool
{
    Agni::Source source;
    Structure frame;
    frame.m_Type = Type("ZFrame");
    frame.m_Type.m_Traits = std::make_shared<Agni::TypeTraits>();
    frame.m_Fields.push_back({"state", Type("u8"), {}});
    Structure parent;
    parent.m_Type = Type("AParent");
    parent.m_Type.m_Traits = std::make_shared<Agni::TypeTraits>();
    parent.m_Fields.push_back({"tag", Type("u8"), {}});
    parent.m_Fields.push_back({"frames", Type::Array(frame.m_Type, 2), {}});
    Agni::Program program;
    program.m_Units.emplace_back(std::make_unique<Agni::Unit>())->m_Source = &source;
    program.m_Structures = std::make_unique<StringUnorderedMap<Structure*>>();
    program.m_Structures->emplace("ZFrame", &frame);
    program.m_Structures->emplace("AParent", &parent);
    program.m_Enumerations = std::make_unique<StringUnorderedMap<Agni::Enumeration*>>();
    program.m_NominalLayouts = std::make_unique<StringUnorderedMap<Agni::StorageLayout>>();
    program.m_NominalDepths = std::make_unique<StringUnorderedMap<std::size_t>>();
    Agni::MeasureAsyncFrame(program, parent, source);
    if (Agni::ComputeStorageLayout(program, parent.m_Type).m_Size != 3)
    {
        return false;
    }

    // Finalizing a frame changes the outer record even through an array.
    // The parent sorts first. Its first read must already see the new child.
    frame.m_Fields.push_back({"live", Type("u64"), {}});
    Agni::RemeasureAsyncFrames(program, {&frame, &frame});
    const auto k_Final = Agni::RecordLayout(program, parent);
    return k_Final.m_Whole.m_Size == 40 && k_Final.m_Whole.m_Align == 8 && k_Final.m_Fields.size() == 2 &&
           k_Final.m_Fields[1].m_Offset == 8 && k_Final.m_Fields[1].m_Storage.m_Size == 32 &&
           program.m_NominalDepths->at("AParent") == 3 &&
           Agni::ComputeStorageLayout(program, frame.m_Type).m_Size == 16;
}

auto CheckRecursiveFrameDetection() -> bool
{
    // CR-008: FrameHoldsSelf must traverse by-value tuples and enum payloads while
    // stopping at indirections and terminating on unrelated cycles.
    Agni::Program program;
    program.m_Structures = std::make_unique<StringUnorderedMap<Structure*>>();
    program.m_Enumerations = std::make_unique<StringUnorderedMap<Agni::Enumeration*>>();

    Structure target;
    target.m_Type = Type("test.SelfOp");
    target.m_Type.m_Traits = std::make_shared<Agni::TypeTraits>();
    program.m_Structures->emplace("test.SelfOp", &target);

    Structure holder;
    holder.m_Type = Type("test.Holder");
    holder.m_Type.m_Traits = std::make_shared<Agni::TypeTraits>();
    holder.m_Fields.push_back({"op", target.m_Type, {}});
    program.m_Structures->emplace("test.Holder", &holder);

    Agni::Enumeration viaEnum;
    viaEnum.m_Type = Type("test.ViaEnum");
    viaEnum.m_Type.m_Traits = std::make_shared<Agni::TypeTraits>();
    Agni::Variant v;
    v.m_Name = "Wrap";
    v.m_Fields.push_back({"inner", Type::Tuple({Type("u8"), holder.m_Type}), {}});
    viaEnum.m_Variants.push_back(std::move(v));
    program.m_Enumerations->emplace("test.ViaEnum", &viaEnum);

    Agni::Enumeration cyclicEnum;
    cyclicEnum.m_Type = Type("test.Cyclic");
    cyclicEnum.m_Type.m_Traits = std::make_shared<Agni::TypeTraits>();
    Agni::Variant cv;
    cv.m_Name = "Loop";
    cv.m_Fields.push_back({"self", cyclicEnum.m_Type, {}});
    cyclicEnum.m_Variants.push_back(std::move(cv));
    program.m_Enumerations->emplace("test.Cyclic", &cyclicEnum);

    const auto k_Holds = [&](const Type& t)
    {
        std::set<const Structure*> open;
        return Agni::AsyncInternal::FrameHoldsSelf(t, target, open, program);
    };
    const Type k_DirectTuple = Type::Tuple({Type("i32"), target.m_Type});
    return k_Holds(k_DirectTuple) && k_Holds(viaEnum.m_Type) && !k_Holds(cyclicEnum.m_Type) &&
           !k_Holds(Type::Compose(Type::Form::Owner, target.m_Type)) &&
           !k_Holds(Type::Compose(Type::Form::SharedReference, target.m_Type)) &&
           !k_Holds(Type::Compose(Type::Form::MutableReference, target.m_Type)) &&
           !k_Holds(Type::Compose(Type::Form::Pointer, target.m_Type)) &&
           !k_Holds(Type::Compose(Type::Form::ConstPointer, target.m_Type));
}

auto CheckAsyncTransformRefusalStopsCleanly() -> bool
{
    // U-002: Refusing lifting after a valid statement records E0901 and skips frame layout.
    Agni::Source source;
    Agni::Program program;
    auto unit = std::make_unique<Agni::Unit>();
    unit->m_Source = &source;
    program.m_Structures = std::make_unique<StringUnorderedMap<Structure*>>();
    program.m_Enumerations = std::make_unique<StringUnorderedMap<Agni::Enumeration*>>();
    program.m_NominalLayouts = std::make_unique<StringUnorderedMap<Agni::StorageLayout>>();
    program.m_NominalDepths = std::make_unique<StringUnorderedMap<std::size_t>>();

    Structure op;
    op.m_Type = Type("test.f$op");
    op.m_Type.m_Traits = std::make_shared<Agni::TypeTraits>();
    op.m_AsyncStates = 0;
    Agni::Function poll;
    poll.m_Name = "f$poll";
    Agni::Function fn;
    fn.m_Name = "f";
    fn.m_AsyncFunction = true;
    fn.m_AsyncOp = &op;
    fn.m_AsyncPoll = &poll;
    fn.m_Result = Type("void");

    auto body = Agni::MakeStmt();
    body->m_Kind = Agni::Stmt::Kind::Block;
    auto validStmt = Agni::MakeStmt();
    validStmt->m_Kind = Agni::Stmt::Kind::Binding;
    validStmt->m_Name = "x";
    validStmt->m_Type = Type("i32");
    validStmt->m_Symbol = 0;
    validStmt->m_Expr = Agni::MakeExpr();
    validStmt->m_Expr->m_Kind = Agni::Expr::Kind::Integer;
    validStmt->m_Expr->m_Type = Type("i32");
    body->m_Statements.push_back(std::move(validStmt));

    // Refused: nested `await` inside a `defer` block (not bare `defer await expr;`).
    auto innerAwait = Agni::MakeExpr();
    innerAwait->m_Kind = Agni::Expr::Kind::Await;
    innerAwait->m_Type = Type("void");
    innerAwait->m_Args.push_back(Agni::MakeExpr());
    auto outerAwait = Agni::MakeExpr();
    outerAwait->m_Kind = Agni::Expr::Kind::Await;
    outerAwait->m_Type = Type("void");
    outerAwait->m_Args.push_back(std::move(innerAwait));
    auto deferBody = Agni::MakeStmt();
    deferBody->m_Kind = Agni::Stmt::Kind::Expression;
    deferBody->m_Expr = std::move(outerAwait);
    auto deferStmt = Agni::MakeStmt();
    deferStmt->m_Kind = Agni::Stmt::Kind::Defer;
    deferStmt->m_Body = std::move(deferBody);
    body->m_Statements.push_back(std::move(deferStmt));
    fn.m_Body = std::move(body);

    unit->m_Module.m_Functions.push_back(std::move(fn));
    program.m_Units.push_back(std::move(unit));
    Agni::AsyncTransform(program, false);
    return !source.m_Diagnostics.empty() && source.m_Diagnostics.front().m_Code == "E0901" && op.m_AsyncStates == 0 &&
           op.m_AsyncSlots.empty();
}
} // namespace

auto main() -> int
{
    if (!CheckDependentFrames())
    {
        std::fputs("dependent frame retained a provisional layout\n", stderr);
        return 1;
    }
    if (!CheckRecursiveFrameDetection())
    {
        std::fputs("recursive frame detection missed tuple/enum or followed indirection\n", stderr);
        return 1;
    }
    if (!CheckAsyncTransformRefusalStopsCleanly())
    {
        std::fputs("async transform refusal did not reject cleanly without laying out frame\n", stderr);
        return 1;
    }
    return 0;
}
