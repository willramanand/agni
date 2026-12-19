#ifndef AGNI_SRC_TRANSFORM_ASYNC_TRANSFORM_H_
#define AGNI_SRC_TRANSFORM_ASYNC_TRANSFORM_H_

#include <vector>

namespace crux {

struct Program;
struct Source;
struct Function;
struct Structure;
// R9 step 4 (async_transform.cpp, docs/history.md#async 2.1): after the borrow
// check, lifts every `await` of an `async fn` body into its own `let $awaitN =
// await op;` statement and lays out the operation's frame
// (Structure::async_slots); lowering then emits the poll state machine.
void async_transform(Program& program, bool root_only = false);
// R9 s5: the same transform on one instance of a generic `async fn`
// (codegen/instances.cpp makes its operation instance + poll), then every
// concrete frame (and each concrete struct holding one by value) re-measured
// once the instance frames in `extra` have their fields.
void async_transform_instance(Program& program, Source& source, Function& f);
void remeasure_async_frames(Program& program,
                            const std::vector<const Structure*>& extra);

}  // namespace crux

#endif  // AGNI_SRC_TRANSFORM_ASYNC_TRANSFORM_H_
