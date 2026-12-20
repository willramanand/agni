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
namespace Agni {
namespace {
using testing::Require;
void TestFacts() {
  Program program;
  program.m_TypeFacts =
      std::make_unique<std::unordered_map<uint64_t, TypeFacts>>();
  TypeFacts scratch;
  Type value{"i32"};
  Require(&LookupTypeFacts(program, value, scratch) == &scratch &&
              program.m_TypeFacts->empty(),
          "published facts before traits settled");
  program.m_TraitsFinal = true;
  program.m_InstanceNesting = 1;
  Require(&LookupTypeFacts(program, value, scratch) == &scratch &&
              program.m_TypeFacts->empty(),
          "published facts for an unfinished instance");
  program.m_InstanceNesting = 0;
  auto& serial = LookupTypeFacts(program, value, scratch);
  Require(&serial != &scratch && serial.m_ParameterFree && !serial.m_Layout,
          "missing serial memo");
  BodyCheckContext context;
  {
    const ScopedWorkerContext worker(context);
    auto& local = LookupTypeFacts(program, value, scratch);
    Require(&local != &serial && &local != &scratch &&
                context.local_type_facts.size() == 1,
            "incomplete shared entry escaped into worker");
    Require(MemoizedLayout(program, value).m_Size == 4 && local.m_Layout &&
                !serial.m_Layout,
            "worker wrote shared layout");
    Type nominal{"test.Named"};
    context.layout_cache.layouts.emplace(nominal.m_Name, StorageLayout{16, 8});
    Require(MemoizedLayout(program, nominal).m_Size == 16 &&
                program.m_TypeFacts->size() == 1,
            "worker layout did not remain local");
  }
  serial.m_Layout = StorageLayout{4, 4};
  serial.m_StorageValid = true;
  serial.m_NominalResults = 0;
  {
    BodyCheckContext reader;
    const ScopedWorkerContext worker(reader);
    Require(&LookupTypeFacts(program, value, scratch) == &serial &&
                reader.local_type_facts.empty(),
            "complete shared entry was copied");
  }
}
void TestAccounting() {
  Program program;
  program.m_Units.push_back(testing::ParseModule("", "test", false));
  auto& root = *program.m_Units.front();
  program.m_CheckingUnit = &root;
  const Type inner = Type::Result(Type{"i32"}, Type{"u64"});
  const Type outer = Type::Result(inner, inner);
  Source worker_source;
  BodyCheckContext context;
  context.unit = &root;
  context.checking_unit = &root;
  context.task_source = &worker_source;
  {
    const ScopedWorkerContext worker(context);
    Require(ResultPositions(program, outer) == 3 &&
                !program.m_ResultPositionMemo &&
                context.local_result_position_memo.size() == 2,
            "worker missed multiplicity or retained result memo");
    SpendResultPositions(program, worker_source, 3);
    Require(context.delta_alias_result_positions == 3 &&
                context.delta_root_result_positions == 3 &&
                !program.m_AliasResultPositions &&
                !root.m_PackageResultPositions,
            "worker charge escaped");
  }
  Require(ResultPositions(program, outer) == 3 &&
              program.m_ResultPositionMemo->size() == 2,
          "serial count changed");
  SpendResultPositions(program, *root.m_Source, 3);
  Require(program.m_RootResultPositions == 3 &&
              root.m_PackageResultPositions == 3 &&
              program.m_AliasResultPositions == 3,
          "root package charged incorrectly");
  root.m_ShippedStd = true;
  SpendResultPositions(program, *root.m_Source, SIZE_MAX);
  Require(program.m_RootResultPositions == SIZE_MAX &&
              root.m_PackageResultPositions == 3 &&
              program.m_StdResultPositions == SIZE_MAX &&
              program.m_AliasResultPositions == SIZE_MAX,
          "standard unit accounting failed to saturate");
}
void TestLinearScope() {
  Program program;
  Source source;
  Type param{"T"};
  param.m_Form = Type::Form::Parameter;
  const Type array = Type::Array(param, 2);
  std::vector<GenericParam> parameters(1);
  parameters.front().m_Type = param;
  parameters.front().m_Linear = true;
  ClearThreadBail();
  {
    const TypeParameters scope(program, parameters);
    Require(HoldsLinearParameter(program, array),
            "linear argument not visible");
    {
      const UninitLinearArrayScope storage(true);
      const UninitLinearArrayScope inner(false);
      RejectLinearArrays(program, source, array, {});
      Require(!HasThreadBail(), "uninit linear array scope rejected array");
    }
    RejectLinearArrays(program, source, array, {});
  }
  const bool rejected = CurrentThreadBail() == ThreadBailKind::Stop;
  ClearThreadBail();
  Require(rejected && source.m_Diagnostics.size() == 1 &&
              source.m_Diagnostics[0].m_Code == "E0901",
          "lost linear array diagnostic");
  Require(!program.m_TypeParameters && !UninitLinearArrayScope::Enabled() &&
              !HoldsLinearParameter(program, array),
          "scope leaked into following check");
}
}  // namespace
}  // namespace Agni
int main() {
  try {
    Agni::TestFacts();
    Agni::TestAccounting();
    Agni::TestLinearScope();
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
