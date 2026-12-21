#pragma once

#include <vector>

#include "diagnostics/Diagnostic.hpp"

namespace Agni {

struct Program;
struct Source;
// Lints of the entry package's units after a clean check (src/lint.cpp):
// warnings, each with its location; W0920 (D-C219) carries a fix. `only` = just
// that unit (the editor).
std::vector<Diagnostic> lint(const Program& program,
                             const Source* only = nullptr,
                             bool check_format = false);

}  // namespace Agni
