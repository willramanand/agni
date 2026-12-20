#ifndef AGNI_SRC_SEMA_GENERICS_OWNER_H_
#define AGNI_SRC_SEMA_GENERICS_OWNER_H_

#include <cstdint>
#include <string>

namespace Agni {

struct Function;
struct Program;
struct Source;
struct Unit;

enum class SealedOwner : uint8_t { kNone, kScalar, kView, kOptional, kResult };
SealedOwner ClassifySealedOwner(const Program& program, const Unit& unit,
                                const std::string& owner);

// Bind a method's inherited parameters and rewrite Self throughout the
// signature and parsed body before the function is specialized.
void AdoptOwnerGenerics(const Program& program, Unit& unit, Function& function,
                        Source* source);

}  // namespace Agni

#endif  // AGNI_SRC_SEMA_GENERICS_OWNER_H_
