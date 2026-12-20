#include "sema/AssociatedTypes.hpp"

#include <cstddef>
#include <exception>
#include <iostream>
#include <string>

#include "CheckedModule.hpp"
#include "model/Declarations.hpp"
#include "model/GenericParam.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "sema/generics/ParameterLookup.hpp"
#include "sema/generics/Parameters.hpp"
#include "sema/InstanceTypes.hpp"
#include "sema/passes/CapabilityPromises.hpp"
#include "sema/types/PromisePadding.hpp"
#include "source/SourceFile.hpp"

namespace Agni
{
namespace
{
using Testing::Require;

void TestProjection()
{
    auto program = Testing::CheckModule("");
    const auto& unit = *program.m_Units.front();
    GenericParam owner;
    owner.m_Name = "T";
    owner.m_Type = ScopedParameter(unit, {1, 2}, "T");
    const auto k_Argument = ScopedParameter(unit, {2, 3}, "U");
    const auto k_Projected = ProjectionType(owner.m_Type, "Item", true, true, false, true);
    const auto k_Mapped = ProjectAssociated(program, owner, k_Argument, k_Projected);
    auto parts = ProjectionParts(k_Mapped);
    Require(parts && parts->first == "U" && parts->second == "Item" &&
                k_Mapped.m_ParameterScope == k_Argument.m_ParameterScope && k_Mapped.BorrowParameter() &&
                k_Mapped.Copyable() && k_Mapped.Caps().m_Share,
            "parameter projection lost scope, loan or marker information");
    GenericParam bound;
    bound.m_CopyBound = true;
    bound.m_PlainBound = true;
    const auto k_Restricted = ProjectionType(k_Argument, "Resource", true);
    const char* first = AssociatedMarkerMiss(program, bound, k_Restricted);
    Require(first && std::string(first) == "Copy", "associated markers reported out of order");
}
void TestEarlyInstance()
{
    auto program = Testing::CheckModule(R"(
fn inspect(c:&Core<Null>):u32 { return c.raw.x + c.held.v.x; }
interface Backend { type Device; fn make(): Self.Device; }
struct Device { x:u32; }
struct Null impl Backend {}
type Null.Device = Device;
fn Null.make(): Device { return Device { x: 42 }; }
struct Hold<X> { v:X; }
struct Core<B: Backend> { raw:B.Device; held:Hold<B.Device>; }
)");
    const auto& types = *program.m_Structures;
    const auto* generic = types.at("test.Core");
    const auto* device = types.at("test.Device");
    const auto* backend = types.at("test.Null");
    const Structure* concrete = nullptr;
    for (const auto& [k__, k_Record] : types)
    {
        if (k_Record->m_InstanceOf == generic && k_Record->m_InstanceArgs.at(0) == backend->m_Type)
        {
            concrete = k_Record;
        }
    }
    Require(concrete && concrete->m_Fields.at(0).m_Type == device->m_Type, "early field kept an unresolved projection");
    const auto* held = types.at(concrete->m_Fields.at(1).m_Type.m_Name);
    Require(held->m_InstanceArgs.at(0) == device->m_Type && held->m_Fields.at(0).m_Type == device->m_Type,
            "nested instance kept a projected argument");
    const auto k_Count = types.size();
    ReprojectInstanceFields(program);
    Require(types.size() == k_Count && types.at(concrete->m_Fields.at(1).m_Type.m_Name) == held,
            "reprojection recreated an unchanged instance");
    const auto k_Same = SubstituteInstanceType(program, held->m_Type,
                                               [](const Type& input)
                                               {
                                                   return input;
                                               });
    Require(k_Same == held->m_Type && types.size() == k_Count,
            "identity substitution rematerialized a nominal instance");
}
void TestPromises()
{
    auto program = Testing::CheckModule("pub struct Word {pub bits:u32;}");
    auto& unit = *program.m_Units.front();
    unit.m_Source->m_Warnings.clear();
    PreviewCapabilityPromises(program);
    const auto& warnings = unit.m_Source->m_Warnings;
    Require(warnings.size() == 2 && warnings[0].m_Message.find("Copy") != std::string::npos &&
                warnings[1].m_Message.find("Plain") != std::string::npos,
            "capability preview changed warning order");
    unit.m_Module.m_Structures.at(0).m_SnapshotHydrated = true;
    PreviewCapabilityPromises(program);
    Require(warnings.size() == 2, "preview warned on a hydrated declaration");
    const auto k_Padded = Testing::CheckModule("struct Padded impl Plain {a:u8; b:u32;}", true);
    Require(k_Padded.m_Units.front()->m_Source->m_Diagnostics.at(0).m_Code == "E0832",
            "padding lost its explicit Plain diagnostic");
    auto generic = Testing::CheckModule("struct Adjacent<T:Plain> {a:T; b:T;} struct Varied<T:Plain> {a:u8; "
                                        "b:T;}");
    const auto& records = generic.m_Units.front()->m_Module.m_Structures;
    const auto& parameters = records[0].m_Generics;
    size_t index = 1;
    Require(FindTemplateParam(parameters, "T", &index) == &parameters.front() && index == 0 &&
                !FindTemplateParam(parameters, "T.Item"),
            "projection treated as a positional argument");
    Require(GenericPlainPaddingReason(generic, records.at(0)).empty() &&
                !GenericPlainPaddingReason(generic, records.at(1)).empty(),
            "parameter layout probes missed conditional padding");
}
} // namespace
} // namespace Agni
auto main() -> int
{
    try
    {
        Agni::TestProjection();
        Agni::TestEarlyInstance();
        Agni::TestPromises();
    }
    catch (const std::exception& error)
    {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
