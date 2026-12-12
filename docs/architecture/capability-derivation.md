# Computing type capabilities once

> Status — proposed. Reviewed at `cc33476b4`.

LC1 changes how the compiler answers questions about a type. It preserves
the current answers, including the first failing field and its source
location. The [capability design](structural-capabilities.md#5-memoized-derivation-lc1a-now-lc1-full)
defines the intended properties. Negative implementations, new public
promises and the remaining library contracts have separate roadmap rows.

## Where answers came from before LC1

The following names refer to the C++ compiler at the review revision.

| Stage | Producers and consumers |
| --- | --- |
| Declaration and signatures | In `src/checker.cpp`, `declare` creates shared `TypeTraits` for nominal types. `prepare_parameter_traits`, the two generic bound resolution paths and projection construction give parameters their constraints. Resolving signatures can create instances before a destructor is known. |
| Layout and propagation | `run_phases` runs layouts and propagation before `traits`. The latter repeats separate struct and enum loops, revisits existing instances with `settle_instance_traits` and settles tuples until no field contribution changes. Only then does it set `traits_final`. |
| Bodies and generated types | `make_instance` and tuple construction also settle new types after that loop. `settle_traits` combines field facts. `instance_linear_root` checks generic obligations even when no field stores the argument. `apply_instance_overrides` handles once-only closures and async operations. Closure creation also settles the captured fields directly. Operation construction records borrowed arguments before frame layout. |
| Queries | In `src/crux.hpp`, `Type` recursively answers copy, cleanup, result, loan, linear and interior mutability questions. In `src/checker.cpp`, `type_facts` repeats several of these calculations. It caches parameter-free answers by name identity and keeps layout and validation results alongside them. Parameter-dependent answers are temporary. |
| Structural checks | In `src/checker.cpp`, `plain_rule` and `zero_valid_failure` traverse fields separately. `marker_rule` checks Share, Transfer and ReloadSafe with a [per-query visited set](marker-memo.md). A shared reference can require Share of the referent during a Transfer check. Conditional opt-ins can request multiple marker bits from the same argument. |
| Borrowing and lowering | `src/borrowing.cpp` reads the settled facts when deciding moves, linear obligations and how long drop keeps a loan live. In `src/codegen/instances.cpp`, `substitute_in` resolves projections and calls `substitute_instance_type` during partitioning. A concrete type can first appear here, after an ordinary check. |
| Reuse | `interface_text` in `src/checker.cpp` already includes copy, cleanup, result and layout dependencies. `forget_root_checking` and body rechecks discard fact caches. In `src/std_snapshot.cpp`, `pack_traits` and `unpack_traits` preserve individual bits. The reader can share identical trait records. They do not identify a declaration. |

## Replacement order

1. Capture the existing verdicts. Introduce a single leaf rule table in
   `src/capabilities.def`. Distinguish arrays, optionals, both Result arms,
   mutable and shared references, slices, owners and function signatures.
   Keep layout and validation state separate from the capability result.
   Retain distinctions such as a linear obligation released by a destructor
   and a sealed uninitialized slot that never drops its element.
2. Build a graph per checked program. Identify a resolved type by its
   declaration and canonical arguments, including constant arguments.
   A parameter or projection also needs its declaring scope and applicable
   bounds. A display name, pointer to a shared traits record or process-local
   symbol number cannot establish identity across programs.
3. Reject infinite by-value layouts before solving recursive obligations.
   Solve strongly connected components in dependency order. Start facts
   that require every child at true and facts that require any child at
   false. Record reverse edges by property. Revisit dependents on a bit
   change, including cross-property edges such as Transfer to Share.
   A back edge cannot publish success before a failing sibling is examined.
   Keep declaration order for explaining a failed proof independently of
   worklist order.
4. Represent each generic property as a shared expression over argument
   properties. Intern equivalent subexpressions and count unique nodes,
   edges and evaluations. A second occurrence of a field type must reuse
   the first result. Bound expansion and test repeated substitutions before
   replacing the current walkers. Keep structural checks active until both
   the verdict and the diagnostic agree.
5. Publish a completed component as immutable data. Before traits settle,
   keep provisional answers local to that resolution. Complete new body,
   closure, frame and partition-time instances before parallel consumers
   can see them. Rebuild facts for changed inputs on a root or daemon edit,
   falling back to a fresh program if dependencies cannot be proved stable.
   Keep ownership and layout dependencies on private fields.
6. Include published facts and formulas in the interface and std snapshot.
   Bump the then-current snapshot version and context key. Verify bounds,
   indices, formula operations and dependency order before publishing a
   loaded graph. Reject old or malformed records. A warm hit must avoid
   another marker walk. Remove each duplicated path after its comparison
   passes.

## First implementation step

Each row in `src/capabilities.def` defines both a `Type::Form` and
its entry in the indexed storage table. The std snapshot stores form
numbers directly. The graph test pins all 13 numbers independently.
`Type::caps()` asks for both Copy and cleanup. `Caps::include` combines
fields using the same rules as a single value. Copy starts true unless
the aggregate has a destructor or a linear root. Cleanup starts with
the destructor. A field can remove Copy or add cleanup. Sealed
uninitialized storage still suppresses field cleanup.

Array and optional layers follow their element. Result considers both
arms. A mutable reference in the first arm prevents copying, but the
second arm can still require cleanup. An owner always needs cleanup
and ends the walk. Pointers, references and signatures do not inherit
the pointee's or return type's storage. The single-property queries
stop as soon as the requested answer is final.

The reducer reads current nominal traits or the parameter's own bound
on every query. It retains no name-keyed answers when declarations
settle or a program is rechecked. This also keeps a recursive owner
from descending into its own declaration.

## Settling signatures

After layout validation, `Phases::traits` registers the declarations
being checked, the canonical instances made so far and the tuple records.
`src/capability_graph.cpp` computes their nominal traits. It uses the
same field rules for declarations and for instances created later.
Instance arguments supply linear and destructor obligations even when
the fields omit the argument.

A node represents one registered object. Each object owns a distinct
writable traits record. The graph connects a field read to the writer
of that record in this pass. Bound parameters and hydrated values with
no writer remain inputs. The graph never looks up an object by spelling
or persists an address. A new pass rebuilds edges and restarts Copy at
true and the presence bits at false. This lets a cycle lose an obligation
when its last source disappears.

Two iterative walks find strongly connected components in dependency
order. Every acyclic declaration runs once. In a cycle the solver reads
the previous bits, computes the full next value and schedules readers
in the same component when any bit changes. Multiple fields reading
one object share an edge. The single checking thread owns provisional
traits until every component settles and the checker sets `traits_final`.
The graph is discarded before bodies run.

The `capability-graph` test checks a recursive instance whose Copy failure
depends on a later enum payload. It removes and restores the linear root,
changes a template destructor and a tuple field, and checks separate
instances with identically spelled parameters under different bounds.
A synthetic chain of 4,096 objects each reading the next twice takes
4,096 evaluations and 4,095 edges. The Windows Release comparison against
`880ca36bd` matched all 682 reports.

To time the former repeated scan, declare `S0` through `Sn` in order.
Each struct has one optional owner of the next struct. The last is
a linear struct with one integer. Run `check -j 1` with `--timings`
and disable the daemon and std cache. In five alternating Windows
Release runs at 1,024 links, the median `resolve_and_typecheck.traits`
time fell from 80.00 ms to 0.43 ms. This measures one phase on an
adversarial chain. Ordinary programs can spend much less time there.

This step groups nominal properties on one edge. Property-specific
dependencies for structural proofs, shared generic formulas and their
serialization remain open. Snapshot layout and published interface
fields stay unchanged.

## Instances first formed after signatures

At `dfcd50a04`, a legal recursive owner exposed an order-dependent
answer. Consider these declarations.

```cx
struct A<T> { next: own B<T>?; v: T; }
struct B<T> { back: A<T>; }
```

If a body first asked for `A<u8>`, the checker registered it before
resolving its fields. Resolving `next` created `B<u8>`. Its field
`back` read the initial traits of the unfinished A. B passed a Copy
bound and missed cleanup. A destructor on A ran zero times when the
body made a B containing that A. Starting from B or mentioning either
type in a signature rejected the copy and ran the destructor once.
The same difference occurred before the signature graph, at `880ca36bd`.
These are corrections to the late path. The owner makes A and hence B
noncopyable and both must run cleanup.

After signatures, `make_instance` folds fields as each instance finishes.
It queues that instance with any tuples made during resolution. When
the outermost call returns from resolving its fields,
`settle_pending_instances` first measures all layouts in their existing
order. This rejects by-value cycles. It then settles the pending group
before the deferred storage checks. Only the newly queued records are
graph nodes. Earlier instances, signatures and hydrated uses are inputs.
A failure still poisons the pending group and discards queued checks.

A singleton has no unfinished sibling. Its generic arguments were
resolved before registration. A legal self-reference crosses indirection,
which ends the Copy and cleanup walks. A tuple is registered only after
its elements resolve. For structs and enums, the borrow marker and
destructor are known up front. Reading a presence bit back into itself
cannot add a fact. One edge crosses properties. A struct destructor can
release the linear duty of an optional owner of Self. If a later field
made the instance linear, the graph must revisit that singleton. The
other singletons keep the direct field fold.

An argument check inside field resolution can call `type_facts` for a
pending sibling or for a wrapper that contains it. Asking for linearity
also computes the Result bit. Existing memo entries are safe inputs.
While `instance_nesting` is positive, new answers stay local to the
query. This prevents a stale Result bit from admitting an array after
the graph has settled. No program-wide cache flush is needed.

Generic closure environments and operation instances substitute their
fields through the same instance path. Direct closure captures are
already resolved when the environment is registered. An operation owns
its rollback before frame layout. Partitioning can form a concrete type
via `substitute_instance_type` and finishes instantiation before lowering
workers read it.

Run `python -I tests/test_late_capabilities.py COMPILER -v` for the
signature and body orders, tuple and enum siblings, legal pointers,
linear and Result duties, exact destructor output, a warm std snapshot,
forced specialization and daemon retries. The `capability-graph` CTest
checks the singleton directly on a checked program.

## Checking a provisional Copy argument

At `9c77fe177`, a field such as `tag: Guard<A<T>>` could satisfy
`Guard<X: Copy>` while A was still resolving. Asking for the same
specialization after A acquired an owner failed with E0102. The earlier
check must see that owner too, even if Guard stores no X.

Generic parameters still use their declared bounds. For a concrete
argument, `check_instance_bounds` checks the bound at the original use.
If the whole use passed, and Copy read a nominal record during signatures
or nested field resolution, the checker retains the argument by value.
The request also keeps the original unit, span, owner and parameter
names. An alias can disappear during expansion. Its own bound and source
location remain available without retaining a callback into the resolver.
An already settled argument outside those phases needs no second check.

The signature phase rechecks after its graph settles. A later group
rechecks before deferred storage validation. A failure then follows the
group's normal poisoning path. Rechecks preserve parameter order and
report the first failing Copy bound at a use. The normal field explanation
reads the completed declaration. Root and body retries clear pending
obligations. Navigation only looks up existing instances.

## Array elements in signature instances

A template field such as `items: T[1]` can acquire a Result through T
when the checker forms a concrete instance. At `9c77fe177`, forming it
in a body ran the deferred storage check. Forming the same type in a
signature could bypass E0301. The declaration held a parameter and the
signature's outer nominal type hid the array.

After signature traits settle, the checker visits the substituted fields
of concrete, laid-out struct, enum and tuple instances. It checks the same
array element rule used for a body. A field can contain an optional or
other wrapper around the array. Each nominal record is checked separately,
so a recursive owner cannot cause an infinite field walk. A pointer
element still stores a pointer even when its target holds a Result.

The diagnostic uses the original field source and span. Repeated uses of
one specialization share the check. The `late-capabilities` CTest compares
the original order-sensitive cases with their direct controls. It covers
the first failed Copy parameter, a dependency's source, nested arrays,
both declaration orders and edits that change the verdict and then
restore it.

## Acceptance checks

Compare successes and failures on the same standard library, tests and
generated cases before and after each replacement. Check diagnostic codes,
explanations and locations. Run the full compiler suite as well. A
standalone root check cannot exercise every project or build-only path.

### Replaying the baseline

Capture a fresh baseline after integrating unrelated fixes and before
changing capability derivation. Both builds must include the same
unrelated fixes and use the same inputs. Keep the old compiler and
build the new one in a separate build directory from the same checkout.
The compiler resolves shipped imports from the std directory
configured at build time. Checking a copy in another worktree can lose
the privileges of shipped modules. Replace `BEFORE` and `AFTER` with
paths to the compiler executables. Use a fresh path outside the source
tree for `BASELINE.json`.

```text
python -I tests/capability_parity.py BEFORE --capture BASELINE.json
python -I tests/capability_parity.py AFTER --compare BASELINE.json
python -I tests/test_capability_parity.py AFTER
```

Both passes use the same std root, one frontend worker per command and
no daemon or std cache. Use `--jobs 3` to run three commands at once.
Add `--focused` to both passes for just the generated cases. The runner
checks source hashes and compares exit codes and the complete JSON 1.2
reports after replacing the generated and repository path prefixes.
It records the compiler digest for identification. A different executable
is expected during migration. The self-test reverses a positive and a
negative verdict, changes a message, removes a result and changes an
input hash. Each must fail comparison.

The baseline used the Windows Release compiler built from the original
`cc33476b4` source. Only this design note had been added to the revision
at capture. The compiler accepted 512 inputs and rejected 170. The run
covered 308 std roots, 344 test roots, two generated
entries importing the std modules for Windows x64 and Linux x64, and
28 generated cases. All std checks passed. Test roots include deliberate
errors and support files without their usual project context. The 28
cases require specific verdicts independently of the baseline. A second
run of the same compiler reproduced all 682 reports. This establishes
repeatability before LC1 changes the checker.

### Work and reuse

For the shared graph in `CompilerTests.test_marker_shared_graph`, measure
work across increasing depths and retain the depth-24 Release CPU bound
of 0.3 seconds. Count completed obligations and edges, including the
diagnostic path. Include a late failure after a recursive edge. Compare
generic declarations with the same spelling under different bounds.

Compare clean builds with warm summaries, std snapshot hydration, daemon
edits, forced instance rechecks and one versus several workers. Change a
private field, then a public contract, then restore each one. Check both
the affected caller and an unrelated caller. Record the interface and
object reuse decisions alongside the verdicts. Use matched quiet builds
for timing independently of work-counter runs.
