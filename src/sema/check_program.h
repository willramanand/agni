#ifndef AGNI_SRC_SEMA_CHECK_PROGRAM_H_
#define AGNI_SRC_SEMA_CHECK_PROGRAM_H_

namespace crux {

struct Program;
struct Unit;
struct Type;
struct BodyCheckRunStats;
// If supplied, stats are reset before the first phase and reflect this check
// alone even when checking stops before all bodies finish.
void check(Program& program, bool executable,
           BodyCheckRunStats* stats = nullptr);
// Check a standalone dependency for serialization, retaining its entry module's
// obligations.
void check_package_for_snapshot(Program& program);

void refuse_std_only(const Unit& unit);
enum class ThreadMarker { Transfer, Share };
bool thread_marker(const Program& program, const Type& type,
                   ThreadMarker marker);

}  // namespace crux

#endif  // AGNI_SRC_SEMA_CHECK_PROGRAM_H_
