#ifndef AGNI_SRC_SEMA_SURFACE_DEPENDENCIES_H_
#define AGNI_SRC_SEMA_SURFACE_DEPENDENCIES_H_

#include <cstddef>
#include <expected>
#include <string>

namespace Agni {

struct Program;
namespace surface {
// Replayed units already have recorded dependencies. Ask the session which
// units to preserve without exposing summary storage to the walker.
using ReplayedUnit = bool (*)(const Program&, size_t);
std::expected<void, std::string> CollectDependencies(const Program& program,
                                                     ReplayedUnit replayed);
}  // namespace surface

}  // namespace Agni

#endif  // AGNI_SRC_SEMA_SURFACE_DEPENDENCIES_H_
