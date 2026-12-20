#ifndef AGNI_SRC_SEMA_GENERICS_INTERFACE_BOUNDS_H_
#define AGNI_SRC_SEMA_GENERICS_INTERFACE_BOUNDS_H_

#include <cstddef>
#include <string>
#include <vector>

#include "source/Span.hpp"

namespace Agni {

struct Program;
struct Type;
struct GenericParam;
struct Interface;
struct Source;

std::string ConformanceKey(const Program& program, const Type& type);
bool OutputIsSelf(const Program& program, const Interface* interface);
bool BuiltinOperatorConformance(const Program& program, const Type& type,
                                const Interface* interface);
std::string BoundDisplay(const Program& program, const Interface* interface,
                         const std::vector<Type>& written);

// Specializing a conditional implementation can intern new shapes.
bool SatisfiesInterface(Program& program, const Type& type,
                        const Interface* interface,
                        const std::string* specialization = nullptr);
bool SatisfiesBound(Program& program, const Type& type,
                    const Interface* interface,
                    const std::vector<Type>& written);
void CheckOutputIsSelf(Program& program, const GenericParam& p, size_t j,
                       const Type& argument, const std::string& where,
                       Source& source, Span span);

}  // namespace Agni

#endif  // AGNI_SRC_SEMA_GENERICS_INTERFACE_BOUNDS_H_
