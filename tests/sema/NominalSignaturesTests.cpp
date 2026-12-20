#include "sema/passes/NominalSignatures.hpp"

#include <exception>
#include <iostream>

#include "checked_module.h"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "sema/body/worker_context.h"
#include "source/SourceFile.hpp"
namespace Agni
{
namespace
{
using testing::Require;
void CheckTemplateFields()
{
    auto program = testing::CheckModule("type Byte = u8; struct Box<T> {value:T;} enum Choice<T> "
                                        "{some{value:T},none} struct Tail {value:Byte;}");
    const auto& module = program.units.front()->module;
    Require(module.structures.at(0).fields.at(0).type.form == Type::Parameter &&
                module.enumerations.at(0).variants.at(0).fields.at(0).type.form == Type::Parameter &&
                module.structures.at(1).fields.at(0).type.name == "u8" && program.template_fields == 0 &&
                !ActiveTypeParameters(program),
            "template parameters escaped their nominal declarations");
    auto rejected = testing::CheckModule("struct Bad<T>{value:T;value:T;} struct Kept<U>{value:U;}", true);
    const auto& unit = *rejected.units.front();
    Require(unit.source->m_Diagnostics.front().m_Code == "E0101" && unit.module.structures.at(0).poisoned &&
                !unit.module.structures.at(1).poisoned &&
                unit.module.structures.at(1).fields.at(0).type.form == Type::Parameter &&
                rejected.template_fields == 0 && !ActiveTypeParameters(rejected),
            "failed field resolution contaminated later templates");
}
void CheckNamedLayoutArguments()
{
    const auto k_Program = testing::CheckModule("@layout::align(A) struct Flags {@layout::bits(B) field:u8;} const "
                                                "A:u32=4; const B:u32=3;");
    const auto& record = k_Program.units.front()->module.structures.front();
    Require(record.annotations.at(0).number == 4 && record.fields.at(0).annotations.at(0).number == 3,
            "layout directives missed later named constants");
    const auto k_Invalid = testing::CheckModule("struct Flags {@layout::bits(W) field:u8;} const W:u32=9;", true);
    const auto& unit = *k_Invalid.units.front();
    Require(unit.source->m_Diagnostics.front().m_Code == "E0842" && unit.module.structures.front().poisoned,
            "out of range bit width escaped field validation");
}
void CheckDefaultBodyOwnership()
{
    const auto k_Program = testing::CheckModule("interface Value {fn get(self:&Self):u32{return 7;}}");
    const auto& module = k_Program.units.front()->module;
    const auto& requirement = module.interfaces.front().requirements.front();
    Require(!requirement.body && requirement.default_template &&
                requirement.default_template == module.synthesized_methods.at(0).get() &&
                requirement.default_template->body && requirement.default_template->default_body_template &&
                requirement.default_template->receiver,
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
