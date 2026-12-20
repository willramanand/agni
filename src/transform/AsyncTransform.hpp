#pragma once

#include "base/OriginWork.hpp"

namespace Agni
{

struct Program;
struct Source;
struct Function;
// R9 step 4 (async_transform.cpp, docs/history.md#async 2.1): after the borrow
// check, lifts every `await` of an `async fn` body into its own `let $awaitN =
// await op;` statement and lays out the operation's frame
// (Structure::async_slots); lowering then emits the poll state machine.
void AsyncTransform(Program& program, bool rootOnly = false, OriginCounters counters = {});
// Transform one generic instance before its concrete frame is remeasured.
void AsyncTransformInstance(Program& program, Source& source, Function& f, OriginCounters counters);

} // namespace Agni
