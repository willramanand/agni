#pragma once
#include "project.hpp"

namespace crux::project {
// Refresh derived editor references even when the compiled UI did not change.
// src can point to a prior revision when UIX changed only styling.
bool index_veyl(const Package& owner, const fs::path& revision, const fs::path& src);
} // namespace crux::project
