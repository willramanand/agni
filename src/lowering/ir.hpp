#pragma once

#include "model/wide_constant.h"

#include <string>

namespace crux::lowering {
// Textual LLVM IR helpers shared by every lowering file.
std::string number(Wide n);
std::string slot(int id);

// LD-033: opt-in debug error-return trace mode; zero cost when false.
bool error_traces_enabled();
void set_error_traces_enabled(bool enabled);

struct ErrorTraceScope {
    bool previous;
    explicit ErrorTraceScope(bool enabled) : previous(error_traces_enabled()) {
        set_error_traces_enabled(enabled);
    }
    ~ErrorTraceScope() {
        set_error_traces_enabled(previous);
    }
    ErrorTraceScope(const ErrorTraceScope&) = delete;
    ErrorTraceScope& operator=(const ErrorTraceScope&) = delete;
};
} // namespace crux::lowering
