#ifndef AGNI_SRC_BORROW_OPTIONS_H_
#define AGNI_SRC_BORROW_OPTIONS_H_

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace crux::borrow_internal {

enum class NoteSite {
  none,
  join_deferred,
  join_local,
  reinstate,
  retain,
  store,
  defer,
  field
};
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

// One policy is shared by every worker, including dense retries, in a pass.
struct BorrowOptions {
  Engine engine = Engine::sparse;
  Fault fault = Fault::off;
  NoteSite skipped_site = NoteSite::none;
  uint64_t small_body_bytes = 2048;
  bool forced = false;
  bool crosscheck = false;
  bool liveness_report = false;
  bool share_disabled = false;
  bool close_check = false;
  std::optional<std::string> log_directory;

  bool UseDenseForSmallBody(uint64_t bytes) const;
};

NoteSite ParseSkippedNote(std::string_view value);
Fault ParseFault(std::string_view value);
const char* fault_name(Fault fault);
uint64_t ParseSmallBodyBytes(std::string_view value);

}  // namespace crux::borrow_internal

#endif  // AGNI_SRC_BORROW_OPTIONS_H_
