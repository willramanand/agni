#include "platform/file_stat.h"

#include <type_traits>

static_assert(std::is_aggregate_v<crux::FileStatMeta>);
static_assert(std::is_trivially_copyable_v<crux::FileStatMeta>);

namespace {
constexpr crux::FileStatMeta kSample{1, 2, 3, 4, -5, -6};
static_assert(kSample.dev == 1 && kSample.file_id_lo == 2 &&
              kSample.file_id_hi == 3 && kSample.size == 4);
static_assert(kSample.mtime_ns == -5 && kSample.ctime_ns == -6);
}  // namespace
