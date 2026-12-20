#pragma once

namespace Agni {

struct Source;
struct Function;
struct Type;
// Resolve explicit and inferred input loans in declaration order. The hidden
// environment is a source only for explicit from self.
void ValidateClosureBorrowResult(Source& source, Function& closure,
                                 const Type& result);

}  // namespace Agni
