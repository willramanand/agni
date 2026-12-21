#pragma once
#include "model/Program.hpp"

#include <string>
#include <string_view>

namespace Agni
{
// H1.3b (D500): the natvis a Windows debug link embeds in its PDB. `fixed` is the shipped
// runtime/debug/agni.natvis (views, optionals, results: template-shaped names one wildcard
// entry matches); each payload enum of `program` gets its own entry (shown as its active
// variant only) at the file's `<!-- agni:enums -->` marker. Names are XML-escaped.
auto NatvisFor(const Program& program, std::string_view fixed) -> std::string;
} // namespace Agni
