#ifndef AGNI_SRC_CACHE_SNAPSHOT_REFERENCES_H_
#define AGNI_SRC_CACHE_SNAPSHOT_REFERENCES_H_

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "model/Ast.hpp"
#include "model/Function.hpp"
#include "model/GenericParam.hpp"
#include "model/Type.hpp"

namespace Agni {

struct SnapUnitRef {
  std::string module_name;  // empty = null
};
struct SnapIfaceRef {
  std::string module_name;  // empty = null
  uint32_t iface_idx = 0;
};
struct SnapFnRef {
  std::string module_name;  // empty = null
  // 0 = null, 1 = module.functions, 2 = module.synthesized_methods, 3 = the
  // async_poll of module.functions[fn_idx]
  uint8_t kind = 0;
  uint32_t fn_idx = 0;
};
struct SnapStructRef {
  std::string module_name;  // empty = null
  uint32_t struct_idx = 0;
  // Non-empty = a `shipped_std` closure env template
  // (`program.closure_environments`, not in any `module.structures`) named by
  // its type name; a generic closure's env instance
  // (`$closure0$env<R, F>`) points at one through `instance_of`.
  std::string env_name;
};
struct SnapEnumRef {
  std::string module_name;  // empty = null
  uint32_t enum_idx = 0;
};
struct SnapConstRef {
  std::string module_name;  // empty = null
  uint32_t const_idx = 0;
};

// Pending cross-unit pointer fixups collected while decoding one unit in
// isolation (parallel-safe), resolved in one pass after `load_program`
// populates `program.units`.
struct StdSnapshotUnitFixups {
  struct StructDestructorFixup {
    size_t struct_idx = 0;
    SnapFnRef fn;
  };
  struct StructGenericUnitFixup {
    size_t struct_idx = 0;
    SnapUnitRef unit;
  };
  struct StructClosureFixup {
    size_t struct_idx = 0;
    SnapFnRef fn;
  };
  struct EnumDestructorFixup {
    size_t enum_idx = 0;
    SnapFnRef fn;
  };
  struct EnumGenericUnitFixup {
    size_t enum_idx = 0;
    SnapUnitRef unit;
  };
  struct GenericParamIfaceFixup {
    GenericParam* param = nullptr;
    std::vector<SnapIfaceRef> ifaces;
  };
  struct ResultMemberFixup {
    ResultMember* member = nullptr;
    SnapFnRef target;
  };
  struct ValueRequirementFixup {
    std::shared_ptr<ValueRequirement> requirement;
    SnapUnitRef unit;
  };
  struct FnPtrFixup {
    Function* fn = nullptr;
    SnapIfaceRef bound_iface;
    SnapIfaceRef dyn_iface;
    SnapFnRef default_template;
  };
  struct ExprPtrFixup {
    Expr* expr = nullptr;
    SnapIfaceRef bound_iface;
    SnapIfaceRef dyn_iface;
    std::optional<std::pair<SnapFnRef, std::vector<Type>>> instance_call;
    std::vector<std::optional<std::pair<SnapFnRef, std::vector<Type>>>>
        dyn_slot_calls;
    bool has_dyn_slot_calls = false;
  };

  std::vector<StructDestructorFixup> struct_destructors;
  std::vector<StructGenericUnitFixup> struct_generic_units;
  std::vector<StructClosureFixup> struct_closures;
  std::vector<EnumDestructorFixup> enum_destructors;
  std::vector<EnumGenericUnitFixup> enum_generic_units;
  std::vector<std::string> implicit_import_modules;
  // Per-AST-node pointer fixups recorded during parallel decode. Moving
  // `Module` into `Unit` transfers heap-allocated
  // `unique_ptr<Expr>`/`unique_ptr<Stmt>`/`unique_ptr<Function>` and
  // `std::vector` buffers without reallocating, so recorded pointers remain
  // stable.
  std::vector<GenericParamIfaceFixup> generic_param_ifaces;
  std::vector<ResultMemberFixup> result_members;
  std::vector<ValueRequirementFixup> value_requirements;
  std::vector<FnPtrFixup> fn_ptrs;
  std::vector<ExprPtrFixup> expr_ptrs;
  // G5.0: an `async fn` / `gen fn` of the unit: its operation type (a
  // `closure_environments` entry, by name) and its decoded poll / next, moved
  // into `Program::async_polls` on hydrate.
  struct AsyncFnFixup {
    Function* fn = nullptr;
    SnapStructRef op;
    std::unique_ptr<Function> poll;
  };
  std::vector<AsyncFnFixup> async_fns;
};

}  // namespace Agni

#endif  // AGNI_SRC_CACHE_SNAPSHOT_REFERENCES_H_
