#ifndef AGNI_SRC_PARTITION_MEMO_WORKERS_H_
#define AGNI_SRC_PARTITION_MEMO_WORKERS_H_

#include <cstddef>
#include <string_view>
#include <vector>

#include "model/Type.hpp"

namespace Agni {

class Instantiator;
struct Function;
struct Partition;
struct Program;

// A job borrows its template from the program and its link name from the
// placement record. Each job publishes only its own preallocated slot.
struct MemoBodyJob {
  size_t idx = 0;
  const Function* tmpl = nullptr;
  std::vector<Type> args;
  size_t unit = 0;
  std::string_view link_name;
  int next_sym = 0;
};

struct MemoBodyJobs {
  std::vector<MemoBodyJob> parallel;
  std::vector<MemoBodyJob> serial;

  // Append deferred jobs to the serial queue in original instance order.
  // Return the number of workers used, including the single-worker case.
  size_t RunParallel(Program& program, Partition& result,
                     Instantiator& instantiator, bool trace);
  void RunSerial(Partition& result, Instantiator& instantiator) const;
};

}  // namespace Agni

#endif  // AGNI_SRC_PARTITION_MEMO_WORKERS_H_
