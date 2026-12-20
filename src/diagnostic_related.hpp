#pragma once

#include "diagnostics/Diagnostic.hpp"

#include <algorithm>

namespace Agni {
// Preserve the old notes first. A move or loan can also have a typed origin
// at the same location. Include it only once in the related-location view.
template <typename Emit> void for_each_related(const Diagnostic& d, bool structured, Emit emit) {
    for (const auto& [at, message] : d.related) {
        emit(at, message);
    }
    if (!structured || !d.facts) {
        return;
    }
    for (const auto& origin : d.facts->origin) {
        if (std::none_of(d.related.begin(), d.related.end(), [&](const auto& note) {
                return note.first.file == origin.location.file &&
                       note.first.bytes.start == origin.location.bytes.start &&
                       note.first.bytes.end == origin.location.bytes.end &&
                       note.second == origin.message;
            })) {
            emit(origin.location, origin.message);
        }
    }
}
} // namespace Agni
