#pragma once

#include <utility>

#include "model/GenericParam.hpp"
#include "source/Span.hpp"

namespace Agni
{

struct Program;
struct Source;

// A generic result can require storage several fields into another unit's
// template. Keep the caller available only while substituting that result. A
// bare void result, including a scope body that returns nothing, needs no such
// storage.
struct VoidResultUse
{
    static inline thread_local const VoidResultUse* s_Current = nullptr;
    const Program& m_Program;
    Source& m_Caller;
    Span m_Use;
    const GenericParam* m_Callback;
    const Source* m_Declaration;
    const VoidResultUse* m_Previous;

    VoidResultUse(const Program& p, Source& source, Span span, const GenericParam* param, const Source* owner)
        : m_Program(p), m_Caller(source), m_Use(span), m_Callback(param), m_Declaration(owner),
          m_Previous(std::exchange(s_Current, this))
    {
    }
    VoidResultUse(const VoidResultUse&) = delete;
    auto operator=(const VoidResultUse&) -> VoidResultUse& = delete;
    ~VoidResultUse()
    {
        s_Current = m_Previous;
    }

    static void Fail(const Program& program, Source& source, Span span, ValueRequirement::Kind kind);
};

} // namespace Agni
