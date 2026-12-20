#pragma once

#include <cstddef>
#include <string_view>
#include <vector>

#include "model/Type.hpp"

namespace Agni
{

class Instantiator;
struct Function;
struct Partition;
struct Program;

// A job borrows its template from the program and its link name from the
// placement record. Each job publishes only its own preallocated slot.
struct MemoBodyJob
{
    size_t m_Idx = 0;
    const Function* m_Tmpl = nullptr;
    std::vector<Type> m_Args;
    size_t m_Unit = 0;
    std::string_view m_LinkName;
    int m_NextSym = 0;
};

struct MemoBodyJobs
{
    std::vector<MemoBodyJob> m_Parallel;
    std::vector<MemoBodyJob> m_Serial;

    // Append deferred jobs to the serial queue in original instance order.
    // Return the number of workers used, including the single-worker case.
    auto RunParallel(Program& program, Partition& result, Instantiator& instantiator, bool trace) -> size_t;
    void RunSerial(Partition& result, Instantiator& instantiator) const;
};

} // namespace Agni
