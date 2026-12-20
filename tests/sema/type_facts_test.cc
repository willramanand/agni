#include "model/TypeFacts.hpp"

#include <cstdint>
#include <exception>
#include <iostream>
#include <memory>
#include <unordered_map>
#include <vector>

#include "checked_module.h"
#include "diagnostics/Recovery.hpp"
#include "model/GenericParam.hpp"
#include "model/Program.hpp"
#include "model/StorageLayout.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "sema/body/worker_context.h"
#include "sema/generics/type_parameters.h"
#include "sema/types/array_storage.h"
#include "sema/types/facts.h"
#include "sema/types/result_positions.h"
#include "source/SourceFile.hpp"
namespace Agni {
namespace {
using testing::Require;
void TestFacts() {
  Program program;
  program.type_facts =
      std::make_unique<std::unordered_map<uint64_t, TypeFacts>>();
  TypeFacts scratch;
  Type value{"i32"};
  Require(&LookupTypeFacts(program, value, scratch) == &scratch &&
              program.type_facts->empty(),
          "published facts before traits settled");
  program.traits_final = true;
  program.instance_nesting = 1;
  Require(&LookupTypeFacts(program, value, scratch) == &scratch &&
              program.type_facts->empty(),
          "published facts for an unfinished instance");
  program.instance_nesting = 0;
  auto& serial = LookupTypeFacts(program, value, scratch);
  Require(&serial != &scratch && serial.parameter_free && !serial.layout,
          "missing serial memo");
  BodyCheckContext context;
  {
    const ScopedWorkerContext worker(context);
    auto& local = LookupTypeFacts(program, value, scratch);
    Require(&local != &serial && &local != &scratch &&
                context.local_type_facts.size() == 1,
            "incomplete shared entry escaped into worker");
    Require(MemoizedLayout(program, value).size == 4 && local.layout &&
                !serial.layout,
            "worker wrote shared layout");
    Type nominal{"test.Named"};
    context.layout_cache.layouts.emplace(nominal.name, StorageLayout{16, 8});
    Require(MemoizedLayout(program, nominal).size == 16 &&
                program.type_facts->size() == 1,
            "worker layout did not remain local");
  }
  serial.layout = StorageLayout{4, 4};
  serial.storage_valid = true;
  serial.nominal_results = 0;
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
  program.units.push_back(testing::ParseModule("", "test", false));
  auto& root = *program.units.front();
  program.checking_unit = &root;
  const Type inner = Type::result(Type{"i32"}, Type{"u64"});
  const Type outer = Type::result(inner, inner);
  Source worker_source;
  BodyCheckContext context;
  context.unit = &root;
  context.checking_unit = &root;
  context.task_source = &worker_source;
  {
    const ScopedWorkerContext worker(context);
    Require(ResultPositions(program, outer) == 3 &&
                !program.result_position_memo &&
                context.local_result_position_memo.size() == 2,
            "worker missed multiplicity or retained result memo");
    SpendResultPositions(program, worker_source, 3);
    Require(context.delta_alias_result_positions == 3 &&
                context.delta_root_result_positions == 3 &&
                !program.alias_result_positions &&
                !root.package_result_positions,
            "worker charge escaped");
  }
  Require(ResultPositions(program, outer) == 3 &&
              program.result_position_memo->size() == 2,
          "serial count changed");
  SpendResultPositions(program, *root.source, 3);
  Require(program.root_result_positions == 3 &&
              root.package_result_positions == 3 &&
              program.alias_result_positions == 3,
          "root package charged incorrectly");
  root.shipped_std = true;
  SpendResultPositions(program, *root.source, SIZE_MAX);
  Require(program.root_result_positions == SIZE_MAX &&
              root.package_result_positions == 3 &&
              program.std_result_positions == SIZE_MAX &&
              program.alias_result_positions == SIZE_MAX,
          "standard unit accounting failed to saturate");
}
void TestLinearScope() {
  Program program;
  Source source;
  Type param{"T"};
  param.form = Type::Parameter;
  const Type array = Type::array(param, 2);
  std::vector<GenericParam> parameters(1);
  parameters.front().type = param;
  parameters.front().linear = true;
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
  Require(!program.type_parameters && !UninitLinearArrayScope::Enabled() &&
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
