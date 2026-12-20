#ifndef AGNI_SRC_DOC_CHECK_H_
#define AGNI_SRC_DOC_CHECK_H_

// Doc checks (docs/history.md#crux-doc "Checks", "Tags"): tag names vs
// signatures and missing docs on `pub` items, run by `agni check --doc-check`
// after the program checks (D309).

#include <filesystem>
#include <vector>

#include "diagnostics/Diagnostic.hpp"
#include "model/Program.hpp"
#include "source/SourceFile.hpp"

namespace Agni::doc {

// Attaches `///` blocks (re-lexing each unit with trivia) and checks them for
// every unit of the entry package (program.units[0]'s). Codes: W0700 W0701
// E0702 W0703 E0704 E0705 W0706 W0707 W0709 W0711; in std W0700 -> E0700 and
// W0707 -> E0707 (D331). std = units whose source file lies inside `std_root`
// (D332: the real std tree, `agni check <source> --std-root DIR`); a module
// merely named `std::x` elsewhere is not std. Empty `std_root` = no unit is
// std. A code starting with `W` is a warning, `E` an error; each carries its
// location. `only` (the editor, D347): check just the unit whose source it is,
// leaving the others untouched.
std::vector<Diagnostic> CheckDocs(Program& program,
                                  const std::filesystem::path& std_root = {},
                                  const Source* only = nullptr);

// Convention check (`--check-conventions`, LD-040): distinguishes explicit `new
// T` heap allocation from `T.new()` constructors and flags constructors with
// hidden heap allocation.
std::vector<Diagnostic> CheckConventions(
    const Program& program, const std::filesystem::path& std_root = {});

}  // namespace Agni::doc

#endif  // AGNI_SRC_DOC_CHECK_H_
