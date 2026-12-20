#pragma once

#include <string>

namespace Agni
{

struct Program;
struct Function;
struct ReceiverView;
struct Source;
// GE.2: resolve and validate a written field-scoped receiver view (`self: &mut
// T.{...}`).
void ResolveReceiverView(Source& source, const Program& program, Function& f);
// GE.2: format a canonical `.{...}` receiver view suffix for diagnostics,
// hover, and code actions.
auto FormatReceiverView(const Program& program, const Function& f, const ReceiverView& view) -> std::string;

} // namespace Agni
