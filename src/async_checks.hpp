#pragma once

#include "crux.hpp"

namespace crux {
// The editor retains checked trees for navigation and incremental rechecks.
// Normalize only a temporary copy of each relevant root body, without laying
// out a frame or changing the generated operation and poll method.
S clone_editor_body(const Stmt& body);
void check_editor_suspensions(Program& program);
} // namespace crux
