#pragma once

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

namespace Agni
{

struct SnapUnitRef
{
    std::string m_ModuleName; // empty = null
};
struct SnapIfaceRef
{
    std::string m_ModuleName; // empty = null
    uint32_t m_IfaceIdx = 0;
    std::string m_Name; // stable declaration identity (CR-212)
};
struct SnapFnRef
{
    std::string m_ModuleName; // empty = null
    // 0 = null, 1 = module.functions, 2 = module.synthesized_methods, 3 = the
    // async_poll of module.functions[fn_idx]
    uint8_t m_Kind = 0;
    uint32_t m_FnIdx = 0;
    std::string m_Name; // stable link/declaration identity (CR-212)
};
struct SnapStructRef
{
    std::string m_ModuleName; // empty = null
    uint32_t m_StructIdx = 0;
    // Non-empty = a `shipped_std` closure env template
    // (`program.closure_environments`, not in any `module.structures`) named by
    // its type name; a generic closure's env instance
    // (`$closure0$env<R, F>`) points at one through `instance_of`.
    std::string m_EnvName;
    std::string m_Name; // stable declaration identity for kind 1 (CR-212)
};
struct SnapEnumRef
{
    std::string m_ModuleName; // empty = null
    uint32_t m_EnumIdx = 0;
    std::string m_Name; // stable declaration identity (CR-212)
};
struct SnapConstRef
{
    std::string m_ModuleName; // empty = null
    uint32_t m_ConstIdx = 0;
    std::string m_Name; // stable link/declaration identity (CR-212)
};

// Pending cross-unit pointer fixups collected while decoding one unit in
// isolation (parallel-safe), resolved in one pass after `load_program`
// populates `program.units`.
struct StdSnapshotUnitFixups
{
    struct StructDestructorFixup
    {
        size_t m_StructIdx = 0;
        SnapFnRef m_Fn;
    };
    struct StructGenericUnitFixup
    {
        size_t m_StructIdx = 0;
        SnapUnitRef m_Unit;
    };
    struct StructClosureFixup
    {
        size_t m_StructIdx = 0;
        SnapFnRef m_Fn;
    };
    struct EnumDestructorFixup
    {
        size_t m_EnumIdx = 0;
        SnapFnRef m_Fn;
    };
    struct EnumGenericUnitFixup
    {
        size_t m_EnumIdx = 0;
        SnapUnitRef m_Unit;
    };
    struct IfaceParentFixup
    {
        size_t m_IfaceIdx = 0;
        size_t m_ParentIdx = 0;
        SnapIfaceRef m_Resolved;
    };
    struct IfaceSlotFixup
    {
        size_t m_IfaceIdx = 0;
        size_t m_SlotIdx = 0;
        SnapIfaceRef m_Interface;
    };
    struct GenericParamIfaceFixup
    {
        GenericParam* m_Param = nullptr;
        std::vector<SnapIfaceRef> m_Ifaces;
    };
    struct ResultMemberFixup
    {
        ResultMember* m_Member = nullptr;
        SnapFnRef m_Target;
    };
    struct ValueRequirementFixup
    {
        std::shared_ptr<ValueRequirement> m_Requirement;
        SnapUnitRef m_Unit;
    };
    struct FnPtrFixup
    {
        Function* m_Fn = nullptr;
        SnapIfaceRef m_BoundIface;
        SnapIfaceRef m_DynIface;
        SnapFnRef m_DefaultTemplate;
    };
    struct ExprPtrFixup
    {
        Expr* m_Expr = nullptr;
        SnapIfaceRef m_BoundIface;
        SnapIfaceRef m_DynIface;
        std::optional<std::pair<SnapFnRef, std::vector<Type>>> m_InstanceCall;
        std::vector<std::optional<std::pair<SnapFnRef, std::vector<Type>>>> m_DynSlotCalls;
        bool m_HasDynSlotCalls = false;
    };

    std::vector<StructDestructorFixup> m_StructDestructors;
    std::vector<StructGenericUnitFixup> m_StructGenericUnits;
    std::vector<StructClosureFixup> m_StructClosures;
    std::vector<EnumDestructorFixup> m_EnumDestructors;
    std::vector<EnumGenericUnitFixup> m_EnumGenericUnits;
    std::vector<IfaceParentFixup> m_IfaceParentFixups;
    std::vector<IfaceSlotFixup> m_IfaceSlotFixups;
    std::vector<std::string> m_ImplicitImportModules;
    // Per-AST-node pointer fixups recorded during parallel decode. Moving
    // `Module` into `Unit` transfers heap-allocated
    // `unique_ptr<Expr>`/`unique_ptr<Stmt>`/`unique_ptr<Function>` and
    // `std::vector` buffers without reallocating, so recorded pointers remain
    // stable.
    std::vector<GenericParamIfaceFixup> m_GenericParamIfaces;
    std::vector<ResultMemberFixup> m_ResultMembers;
    std::vector<ValueRequirementFixup> m_ValueRequirements;
    std::vector<FnPtrFixup> m_FnPtrs;
    std::vector<ExprPtrFixup> m_ExprPtrs;
    // G5.0: an `async fn` / `gen fn` of the unit: its operation type (a
    // `closure_environments` entry, by name) and its decoded poll / next, moved
    // into `Program::async_polls` on hydrate.
    struct AsyncFnFixup
    {
        Function* m_Fn = nullptr;
        SnapStructRef m_Op;
        std::unique_ptr<Function> m_Poll;
    };
    std::vector<AsyncFnFixup> m_AsyncFns;
};

} // namespace Agni
