#ifndef AGNI_SRC_DIAGNOSTICS_ITEM_PATHS_H_
#define AGNI_SRC_DIAGNOSTICS_ITEM_PATHS_H_

#include <cstddef>

namespace Agni {

struct Program;
struct Source;
// D266: respells the item paths in root's diagnostics from `start` on (messages
// + notes) the way source writes them: `lib.Point` -> `lib::Point`,
// `p_<id>.a.b.Item.method` -> `p_<id>::a::b::Item.method` (user_text then
// spells the identity), an import alias `d.Value` -> `d::Value`, a bare dotted
// module `a.b` -> `a::b`. Only dotted runs whose prefix is an item (or module,
// or alias) of `program` change; field accesses and file names stay as written.
void spell_item_paths(const Program& program, Source& root, size_t start);

}  // namespace Agni

#endif  // AGNI_SRC_DIAGNOSTICS_ITEM_PATHS_H_
