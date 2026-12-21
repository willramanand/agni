#pragma once

#include "diagnostics/Diagnostic.hpp"

#include <algorithm>

namespace Agni {
// Preserve the old notes first. A move or loan can also have a typed origin
// at the same location. Include it only once in the related-location view.
template <typename Emit> void for_each_related(const Diagnostic& d, bool structured, Emit emit) {
    for (const auto& [at, message] : d.m_Related) {
        emit(at, message);
    }
    if (!structured || !d.m_Facts) {
        return;
    }
    for (const auto& origin : d.m_Facts->m_Origin) {
        if (std::none_of(d.m_Related.begin(), d.m_Related.end(), [&](const auto& note) {
                return note.first.m_File == origin.m_Location.m_File &&
                       note.first.m_Bytes.m_Start == origin.m_Location.m_Bytes.m_Start &&
                       note.first.m_Bytes.m_End == origin.m_Location.m_Bytes.m_End &&
                       note.second == origin.m_Message;
            })) {
            emit(origin.m_Location, origin.m_Message);
        }
    }
}
} // namespace Agni
