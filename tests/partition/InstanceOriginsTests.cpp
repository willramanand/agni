#include "partition/InstanceOrigins.hpp"

#include <cstddef>
#include <cstdio>
#include <exception>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

#include "model/Arena.hpp"
#include "model/Ast.hpp"
#include "model/Function.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "partition/InstanceCounters.hpp"
#include "partition/Instantiator.hpp"
#include "partition/Partition.hpp"

namespace
{
void AddCall(Agni::Function& f, const char* callee)
{
    f.m_Body = Agni::MakeStmt();
    f.m_Body->m_Kind = Agni::Stmt::Kind::Expression;
    f.m_Body->m_Type = Agni::Type{"void"};
    f.m_Body->m_Expr = Agni::MakeExpr();
    f.m_Body->m_Expr->m_Kind = Agni::Expr::Kind::Call;
    f.m_Body->m_Expr->m_Type = Agni::Type{"void"};
    f.m_Body->m_Expr->m_LinkName = callee;
}
} // namespace

auto main() -> int
try
{
    Agni::Program program;
    program.m_Units.emplace_back(std::make_unique<Agni::Unit>());
    program.m_Units.emplace_back(std::make_unique<Agni::Unit>());
    program.m_Units[1]->m_ShippedStd = true;
    Agni::Partition partition;
    const Agni::Function k_Generic{};
    Agni::Instantiator inst(program, partition, Agni::InstanceCounters{});
    constexpr size_t k_Count = 8;
    for (size_t i = 0; i < k_Count; ++i)
    {
        auto& f = *partition.m_Instances.emplace_back(std::make_unique<Agni::Function>());
        f.m_LinkName = "fn" + std::to_string(i);
        f.m_Result = Agni::Type{"i32"};
        partition.m_InstanceUnits.push_back(i == 4 ? 0 : 1);
        inst.m_Templates.push_back(&k_Generic);
    }
    inst.m_Callees.resize(k_Count);
    inst.m_CalleeUnits.resize(k_Count);
    inst.m_ArgsOf.resize(k_Count);
    // A standard-library cycle remains shareable until a member reaches
    // user code. Body references can contribute edges independently of the
    // generic instance graph.
    inst.m_Callees[0] = {1};
    inst.m_Callees[1] = {2};
    inst.m_Callees[2] = {0};
    inst.m_Callees[3] = {0};
    AddCall(*partition.m_Instances[5], "fn3");
    AddCall(*partition.m_Instances[6], "unresolved");
    const auto k_Classify = [&]
    {
        return Agni::ClassifyStandardInstances(program, inst, partition);
    };
    if (k_Classify() != std::vector<bool>{true, true, true, true, false, true, false, true})
    {
        throw std::runtime_error("cycle, root unit or unknown external");
    }
    inst.m_CalleeUnits[2].insert(0);
    if (k_Classify() != std::vector<bool>{false, false, false, false, false, false, false, true})
    {
        throw std::runtime_error("transitive user dependency crossed a shared shard");
    }
    inst.m_CalleeUnits[2].clear();
    inst.m_ArgsOf[2].emplace_back("unknown_user_type");
    if (k_Classify()[0])
    {
        throw std::runtime_error("unknown nominal argument classified as standard");
    }
    inst.m_ArgsOf[2].clear();
    AddCall(*partition.m_Instances[6], "crux_rt_probe");
    if (!k_Classify()[6])
    {
        throw std::runtime_error("runtime symbol rejected");
    }
    auto& cast = *partition.m_Instances[6]->m_Body->m_Expr;
    cast.m_Kind = Agni::Expr::Kind::Cast;
    cast.m_CastType = Agni::Type{"i32"};
    cast.m_LinkName = "crux_vt$example";
    cast.m_FieldNames = {"", "fn3"};
    if (!k_Classify()[6])
    {
        throw std::runtime_error("resolved standard vtable slot rejected");
    }
    cast.m_FieldNames = {"fn4"};
    if (k_Classify()[6])
    {
        throw std::runtime_error("user vtable slot classified as standard");
    }
    cast.m_FieldNames = {"crux_rt_probe"};
    if (k_Classify()[6])
    {
        throw std::runtime_error("runtime symbol accepted as a vtable slot");
    }
    return 0;
}
catch (const std::exception& e)
{
    std::fprintf(stderr, "%s\n", e.what());
    return 1;
}
