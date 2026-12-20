#ifndef AGNI_SRC_SEMA_BODY_CLOSURE_BORROWS_H_
#define AGNI_SRC_SEMA_BODY_CLOSURE_BORROWS_H_

namespace Agni {

struct Source;
struct Function;
struct Type;
// Resolve explicit and inferred input loans in declaration order. The hidden
// environment is a source only for explicit from self.
void ValidateClosureBorrowResult(Source& source, Function& closure,
                                 const Type& result);

}  // namespace Agni

#endif  // AGNI_SRC_SEMA_BODY_CLOSURE_BORROWS_H_
