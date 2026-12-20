#ifndef AGNI_SRC_SEMA_GENERICS_MARKER_BOUNDS_H_
#define AGNI_SRC_SEMA_GENERICS_MARKER_BOUNDS_H_

#include <cstdint>
#include <string>

#include "source/span.h"

namespace crux {

struct Program;
struct Type;
struct Source;
struct GenericParam;
struct Unit;
enum class MarkerKind : uint8_t { kShare = 0, kTransfer = 1, kReloadSafe = 2 };
bool MarkerType(const Program& program, const Type& type, MarkerKind kind);
bool MarkerType(const Program& program, const Type& type, bool share);
std::string MarkerFailureTail(const Program& program, const Type& type,
                              MarkerKind kind);
std::string MarkerFailureTail(const Program& program, const Type& type,
                              bool share);
[[noreturn]] void RejectMarkerBound(const Program& program, Source& source,
                                    Span span, const Type& argument,
                                    const GenericParam& parameter,
                                    const Unit* owner, const std::string& bound,
                                    std::string operation, std::string message,
                                    const std::string& hint);

}  // namespace crux

#endif  // AGNI_SRC_SEMA_GENERICS_MARKER_BOUNDS_H_
