#ifndef AGNI_SRC_DRIVER_NOOP_PROBE_H_
#define AGNI_SRC_DRIVER_NOOP_PROBE_H_

#include <optional>

#include "base/digest.h"
#include "noop.hpp"
#include "platform/files.h"

namespace crux {
struct FileRequest;
struct FileSession;
enum class IrFault;

// Consume a forwarded project miss exactly once. A local miss can still
// supply the entry bytes and cache material needed by subsequent stages.
struct NoopProbe {
  NoopProbe(const FileRequest& options, const NoopRequest& request,
            Timings& timings, IrFault fault);
  std::optional<Digest> secret_value;
  std::optional<BoundedRead> entry_read;
  std::optional<NoopHit> hit;
};

// A strict build must complete policy checks before it can reuse products.
int ReuseOutput(const FileSession& session, const NoopRequest& request,
                const NoopHit& hit);

}  // namespace crux
#endif  // AGNI_SRC_DRIVER_NOOP_PROBE_H_
