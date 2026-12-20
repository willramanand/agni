#pragma once

namespace Agni
{

struct Source;
struct Function;
struct Type;
// Resolve explicit and inferred input loans in declaration order. The hidden
// environment is a source only for explicit from self.
void ValidateClosureBorrowResult(Source& s, Function& f, const Type& out);

} // namespace Agni
