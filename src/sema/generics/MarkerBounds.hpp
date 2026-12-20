#pragma once

#include <cstdint>
#include <string>

#include "source/Span.hpp"

namespace Agni
{

struct Program;
struct Type;
struct Source;
struct GenericParam;
struct Unit;
enum class MarkerKind : uint8_t
{
    Share = 0,
    Transfer = 1,
    ReloadSafe = 2
};
auto MarkerType(const Program& program, const Type& type, MarkerKind kind) -> bool;
auto MarkerType(const Program& program, const Type& type, bool share) -> bool;
auto MarkerFailureTail(const Program& program, const Type& type, MarkerKind kind) -> std::string;
auto MarkerFailureTail(const Program& program, const Type& type, bool share) -> std::string;
void RejectMarkerBound(const Program& program, Source& source, Span span, const Type& argument,
                       const GenericParam& parameter, const Unit* owner, const std::string& bound,
                       const std::string& operation, const std::string& message, const std::string& hint);

} // namespace Agni
