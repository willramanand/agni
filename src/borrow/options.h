#ifndef AGNI_SRC_BORROW_OPTIONS_H_
#define AGNI_SRC_BORROW_OPTIONS_H_

#include <cstdint>
#include <optional>
#include <string>


namespace crux {
struct Function;
}

namespace crux::borrow_internal {

enum class NoteSite { none, join_deferred, join_local, reinstate, retain, store, defer, field };
enum class Engine : uint8_t { dense, sparse };
enum class Fault {
    off,
    on,
    replay,
    replay_stop,
    addressed,
    close,
    edges,
    static_m,
    permit_fold,
    oracle,
    lost
};

NoteSite skipped_note_site();
std::optional<Engine>& engine_override();
Engine borrow_engine();
Fault sparse_fault();
const char* fault_name(Fault fault);
bool small_dense(const Function& function);

// Keep each option's first-use cache at its original consumer.
bool ReadCrosscheck();
bool ReadLivenessReport();
bool ReadShareDisabled();
bool ReadCloseCheck();
std::optional<std::string> ReadBorrowLogDirectory();

} // namespace crux::borrow_internal

#endif  // AGNI_SRC_BORROW_OPTIONS_H_
