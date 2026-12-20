#include "model/TypeFacts.hpp"

#include <cstdint>
#include <exception>
#include <iostream>
#include <memory>
#include <unordered_map>
#include <vector>

#include "CheckedModule.hpp"
#include "diagnostics/Recovery.hpp"
#include "model/GenericParam.hpp"
#include "model/Program.hpp"
#include "model/StorageLayout.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "sema/body/WorkerContext.hpp"
#include "sema/generics/TypeParameters.hpp"
#include "sema/types/ArrayStorage.hpp"
#include "sema/types/Facts.hpp"
#include "sema/types/ResultPositions.hpp"
#include "source/SourceFile.hpp"
namespace Agni
{
namespace
{
using Testing::Require;
void TestFacts()
{
    Program program;
    program.m_TypeFacts = std::make_unique<std::unordered_map<uint64_t, TypeFacts>>();
    TypeFacts scratch;
    const Type k_Value{"i32"};
    Require(&LookupTypeFacts(program, k_Value, scratch) == &scratch && program.m_TypeFacts->empty(),
            "published facts before traits settled");
    program.m_TraitsFinal = true;
    program.m_InstanceNesting = 1;
    Require(&LookupTypeFacts(program, k_Value, scratch) == &scratch && program.m_TypeFacts->empty(),
            "published facts for an unfinished instance");
    program.m_InstanceNesting = 0;
    auto& serial = LookupTypeFacts(program, k_Value, scratch);
    Require(&serial != &scratch && serial.m_ParameterFree && !serial.m_Layout, "missing serial memo");
    BodyCheckContext context;
    {
        const ScopedWorkerContext k_Worker(context);
        auto& local = LookupTypeFacts(program, k_Value, scratch);
        Require(&local != &serial && &local != &scratch && context.m_LocalTypeFacts.size() == 1,
                "incomplete shared entry escaped into worker");
        Require(MemoizedLayout(program, k_Value).m_Size == 4 && local.m_Layout && !serial.m_Layout,
                "worker wrote shared layout");
        const Type k_Nominal{"test.Named"};
        context.m_LayoutCache.m_Layouts.emplace(k_Nominal.m_Name, StorageLayout{16, 8});
        Require(MemoizedLayout(program, k_Nominal).m_Size == 16 && program.m_TypeFacts->size() == 1,
                "worker layout did not remain local");
    }
    serial.m_Layout = StorageLayout{4, 4};
    serial.m_StorageValid = true;
    serial.m_NominalResults = 0;
    {
        BodyCheckContext reader;
        const ScopedWorkerContext k_Worker(reader);
        Require(&LookupTypeFacts(program, k_Value, scratch) == &serial && reader.m_LocalTypeFacts.empty(),
                "complete shared entry was copied");
    }
}
void TestAccounting()
{
    Program program;
    program.m_Units.push_back(Testing::ParseModule("", "test", false));
    auto& root = *program.m_Units.front();
    program.m_CheckingUnit = &root;
    const Type k_Inner = Type::Result(Type{"i32"}, Type{"u64"});
    const Type k_Outer = Type::Result(k_Inner, k_Inner);
    Source workerSource;
    BodyCheckContext context;
    context.m_Unit = &root;
    context.m_CheckingUnit = &root;
    context.m_TaskSource = &workerSource;
    {
        const ScopedWorkerContext k_Worker(context);
        Require(ResultPositions(program, k_Outer) == 3 && !program.m_ResultPositionMemo &&
                    context.m_LocalResultPositionMemo.size() == 2,
                "worker missed multiplicity or retained result memo");
        SpendResultPositions(program, workerSource, 3);
        Require(context.m_DeltaAliasResultPositions == 3 && context.m_DeltaRootResultPositions == 3 &&
                    !program.m_AliasResultPositions && !root.m_PackageResultPositions,
                "worker charge escaped");
    }
    Require(ResultPositions(program, k_Outer) == 3 && program.m_ResultPositionMemo->size() == 2,
            "serial count changed");
    SpendResultPositions(program, *root.m_Source, 3);
    Require(program.m_RootResultPositions == 3 && root.m_PackageResultPositions == 3 &&
                program.m_AliasResultPositions == 3,
            "root package charged incorrectly");
    root.m_ShippedStd = true;
    SpendResultPositions(program, *root.m_Source, SIZE_MAX);
    Require(program.m_RootResultPositions == SIZE_MAX && root.m_PackageResultPositions == 3 &&
                program.m_StdResultPositions == SIZE_MAX && program.m_AliasResultPositions == SIZE_MAX,
            "standard unit accounting failed to saturate");
}
void TestLinearScope()
{
    Program program;
    Source source;
    Type param{"T"};
    param.m_Form = Type::Form::Parameter;
    const Type k_Array = Type::Array(param, 2);
    std::vector<GenericParam> parameters(1);
    parameters.front().m_Type = param;
    parameters.front().m_Linear = true;
    ClearThreadBail();
    {
        const TypeParameters k_Scope(program, parameters);
        Require(HoldsLinearParameter(program, k_Array), "linear argument not visible");
        {
            const UninitLinearArrayScope k_Storage(true);
            const UninitLinearArrayScope k_Inner(false);
            RejectLinearArrays(program, source, k_Array, {});
            Require(!HasThreadBail(), "uninit linear array scope rejected array");
        }
        RejectLinearArrays(program, source, k_Array, {});
    }
    const bool k_Rejected = CurrentThreadBail() == ThreadBailKind::Stop;
    ClearThreadBail();
    Require(k_Rejected && source.m_Diagnostics.size() == 1 && source.m_Diagnostics[0].m_Code == "E0901",
            "lost linear array diagnostic");
    Require(!program.m_TypeParameters && !UninitLinearArrayScope::Enabled() && !HoldsLinearParameter(program, k_Array),
            "scope leaked into following check");
}
} // namespace
} // namespace Agni
auto main() -> int
{
    try
    {
        Agni::TestFacts();
        Agni::TestAccounting();
        Agni::TestLinearScope();
    }
    catch (const std::exception& error)
    {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
