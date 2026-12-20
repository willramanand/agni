#ifndef AGNI_SRC_SEMA_RECEIVER_VIEW_H_
#define AGNI_SRC_SEMA_RECEIVER_VIEW_H_

#include <string>

namespace Agni {

struct Program;
struct Function;
struct ReceiverView;
struct Source;
// GE.2: resolve and validate a written field-scoped receiver view (`self: &mut
// T.{...}`).
void resolve_receiver_view(Source& source, const Program& program, Function& f);
// GE.2: format a canonical `.{...}` receiver view suffix for diagnostics,
// hover, and code actions.
std::string format_receiver_view(const Program& program, const Function& f,
                                 const ReceiverView& view);

}  // namespace Agni

#endif  // AGNI_SRC_SEMA_RECEIVER_VIEW_H_
