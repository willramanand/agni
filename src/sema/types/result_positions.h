#ifndef AGNI_SRC_SEMA_TYPES_RESULT_POSITIONS_H_
#define AGNI_SRC_SEMA_TYPES_RESULT_POSITIONS_H_

#include <cstddef>

#include "source/Span.hpp"

namespace Agni {

struct Type;
struct Program;
struct Source;

// Count structural obligations with multiplicity, then charge uses to the
// active worker or the serial program. Nominal fields are counted separately.
size_t ResultPositions(Program& program, const Type& type);
void SpendResultPositions(Program& program, const Source& source,
                          size_t amount);
void ChargeNominalResults(Program& program, Source& source, const Type& type,
                          Span span);
void ChargeValueResults(Program& program, Source& source, const Type& type,
                        Span span);

}  // namespace Agni

#endif  // AGNI_SRC_SEMA_TYPES_RESULT_POSITIONS_H_
