#pragma once

#include <cstdint>
#include <string>

namespace Agni
{

struct Function;
struct Program;
struct Source;
struct Unit;

enum class SealedOwner : uint8_t
{
    None,
    Scalar,
    View,
    Optional,
    Result
};
auto ClassifySealedOwner(const Program& program, const Unit& unit, const std::string& owner) -> SealedOwner;

// Bind a method's inherited parameters and rewrite Self throughout the
// signature and parsed body before the function is specialized.
void AdoptOwnerGenerics(const Program& program, Unit& unit, Function& function, Source* source);

} // namespace Agni
