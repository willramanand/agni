#pragma once

#include <string>
#include <string_view>
#include <vector>

namespace Agni
{

struct CoffSymbolSummary
{
    std::vector<std::string> m_DefinedCode; // defined external symbols in executable code sections
    std::vector<std::string> m_DefinedData; // defined external symbols in non-code / common / abs
    std::vector<std::string> m_Undefined;   // undefined external symbol references
    bool m_HasCrtSection = false;           // contains `.CRT$` section(s)
    bool m_HasDrectve = false;              // contains `.drectve` section(s)
    bool m_HasWeakExternal = false;         // contains IMAGE_SYM_CLASS_WEAK_EXTERNAL
};

// Inspects a regular COFF object file and classifies its external symbols into
// code definitions
// (`IMAGE_SCN_CNT_CODE` / `IMAGE_SCN_MEM_EXECUTE`), data definitions, and
// undefined references. Returns false on BigObj or malformed input.
auto InspectCoffObject(std::string_view bytes, CoffSymbolSummary& out) -> bool;

// Inspects every COFF object member of a `!<arch>\n` archive and merges their
// external symbol sets (removing intra-archive definitions from `undefined`).
// Returns false on malformed input, import libraries, or unsupported members.
auto InspectCoffArchive(std::string_view bytes, CoffSymbolSummary& out) -> bool;

} // namespace Agni
