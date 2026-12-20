#pragma once

#include <iosfwd>

namespace Agni
{

// AGNI_INTERNAL_TYPE_SCAN=1 enables the compiler's parser work report.
auto DefaultScanReport() -> std::ostream*;

} // namespace Agni
