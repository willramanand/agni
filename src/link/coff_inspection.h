#ifndef AGNI_SRC_LINK_COFF_INSPECTION_H_
#define AGNI_SRC_LINK_COFF_INSPECTION_H_

#include <string>
#include <string_view>
#include <vector>

namespace crux {

struct CoffSymbolSummary {
  std::vector<std::string>
      defined_code;  // defined external symbols in executable code sections
  std::vector<std::string>
      defined_data;  // defined external symbols in non-code / common / abs
  std::vector<std::string> undefined;  // undefined external symbol references
  bool has_crt_section = false;        // contains `.CRT$` section(s)
  bool has_drectve = false;            // contains `.drectve` section(s)
  bool has_weak_external = false;      // contains IMAGE_SYM_CLASS_WEAK_EXTERNAL
};

// Inspects a regular COFF object file and classifies its external symbols into
// code definitions
// (`IMAGE_SCN_CNT_CODE` / `IMAGE_SCN_MEM_EXECUTE`), data definitions, and
// undefined references. Returns false on BigObj or malformed input.
bool InspectCoffObject(std::string_view bytes, CoffSymbolSummary& out);

// Inspects every COFF object member of a `!<arch>\n` archive and merges their
// external symbol sets (removing intra-archive definitions from `undefined`).
// Returns false on malformed input, import libraries, or unsupported members.
bool InspectCoffArchive(std::string_view bytes, CoffSymbolSummary& out);

}  // namespace crux

#endif  // AGNI_SRC_LINK_COFF_INSPECTION_H_
