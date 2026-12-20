// L4.1. Count work only when the caller requested timings. The scope follows a request,
// never the lifetime of a program retained by the daemon.
#pragma once

#include "base/OriginWork.hpp"

#include <utility>

namespace Agni {
struct BuildWork {
    OriginWork user, standard;
    OriginWork& for_unit(bool shipped_std) {
        return shipped_std ? standard : user;
    }
};

inline thread_local BuildWork* active_work = nullptr;
class WorkScope {
    BuildWork* previous;

  public:
    explicit WorkScope(BuildWork* work) : previous(std::exchange(active_work, work)) {}
    WorkScope(const WorkScope&) = delete;
    WorkScope& operator=(const WorkScope&) = delete;
    ~WorkScope() {
        active_work = previous;
    }
};
} // namespace Agni
