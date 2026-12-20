#include "sema/passes/NominalSignatures.hpp"

#include <exception>
#include <iostream>

#include "CheckedModule.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "sema/body/WorkerContext.hpp"
#include "source/SourceFile.hpp"
namespace Agni
{
namespace
{
using Testing::Require;
void CheckTemplateFields()
{
    auto program = Testing::CheckModule("type Byte = u8; struct Box<T> {value:T;} enum Choice<T> "
                                        "{some{value:T},none} struct Tail {value:Byte;}");
    const auto& module = program.m_Units.front()->m_Module;
    Require(module.m_Structures.at(0).m_Fields.at(0).m_Type.m_Form == Type::Form::Parameter &&
                module.m_Enumerations.at(0).m_Variants.at(0).m_Fields.at(0).m_Type.m_Form == Type::Form::Parameter &&
                module.m_Structures.at(1).m_Fields.at(0).m_Type.m_Name == "u8" && program.m_TemplateFields == 0 &&
                !ActiveTypeParameters(program),
            "template parameters escaped their nominal declarations");
    auto rejected = Testing::CheckModule("struct Bad<T>{value:T;value:T;} struct Kept<U>{value:U;}", true);
    const auto& unit = *rejected.m_Units.front();
    Require(unit.m_Source->m_Diagnostics.front().m_Code == "E0101" && unit.m_Module.m_Structures.at(0).m_Poisoned &&
                !unit.m_Module.m_Structures.at(1).m_Poisoned &&
                unit.m_Module.m_Structures.at(1).m_Fields.at(0).m_Type.m_Form == Type::Form::Parameter &&
                rejected.m_TemplateFields == 0 && !ActiveTypeParameters(rejected),
            "failed field resolution contaminated later templates");
}
void CheckNamedLayoutArguments()
{
    const auto k_Program = Testing::CheckModule("@Layout::align(A) struct Flags {@Layout::bits(B) field:u8;} const "
                                                "A:u32=4; const B:u32=3;");
    const auto& record = k_Program.m_Units.front()->m_Module.m_Structures.front();
    Require(record.m_Annotations.at(0).m_Number == 4 && record.m_Fields.at(0).m_Annotations.at(0).m_Number == 3,
            "layout directives missed later named constants");
    const auto k_Invalid = Testing::CheckModule("struct Flags {@Layout::bits(W) field:u8;} const W:u32=9;", true);
    const auto& unit = *k_Invalid.m_Units.front();
    Require(unit.m_Source->m_Diagnostics.front().m_Code == "E0842" && unit.m_Module.m_Structures.front().m_Poisoned,
            "out of range bit width escaped field validation");
}
void CheckDefaultBodyOwnership()
{
    const auto k_Program = Testing::CheckModule("interface Value {fn get(self:&Self):u32{return 7;}}");
    const auto& module = k_Program.m_Units.front()->m_Module;
    const auto& requirement = module.m_Interfaces.front().m_Requirements.front();
    Require(!requirement.m_Body && requirement.m_DefaultTemplate &&
                requirement.m_DefaultTemplate == module.m_SynthesizedMethods.at(0).get() &&
                requirement.m_DefaultTemplate->m_Body && requirement.m_DefaultTemplate->m_DefaultBodyTemplate &&
                requirement.m_DefaultTemplate->m_Receiver,
            "default body ownership or receiver changed");
}
} // namespace
} // namespace Agni
auto main() -> int
{
    try
    {
        Agni::CheckTemplateFields();
        Agni::CheckNamedLayoutArguments();
        Agni::CheckDefaultBodyOwnership();
    }
    catch (const std::exception& error)
    {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
