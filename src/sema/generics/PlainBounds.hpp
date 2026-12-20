#pragma once

#include <set>
#include <string>

#include "source/Span.hpp"

namespace Agni
{

struct Program;
struct Type;

auto LocateDeclSpan(const Program& program, const std::string& module, Span span) -> std::string;
auto PlainType(const Program& program, const Type& type) -> bool;
auto PlainRule(const Program& program, const Type& type, std::set<std::string>& open, std::string* why) -> bool;
auto PlainFailure(const Program& program, const Type& type) -> std::string;
auto PlainFailureTail(const Program& program, const Type& type) -> std::string;
auto ZeroValidFailure(const Program& program, const Type& type, std::set<std::string>& open) -> std::string;

} // namespace Agni
