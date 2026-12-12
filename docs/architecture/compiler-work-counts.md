# Compiler work counts

> Status — implemented. Reviewed at `89336185a`.

Use `crux build --timings timings.json` to measure the work a request
actually did. Each count below has a total, a `user_` field and a `std_`
field in `counters`. The two fields always sum to the total. The exact
performance gate checks all three. The compiler keeps these measurements
outside the stored program, summary and object cache.

| Count | Event | Owner |
| --- | --- | --- |
| `bodies_checked` | The type checker starts a function body. A deferred closure counts when its body is ready. | Module containing the body |
| `borrow_runs` | The borrow checker starts an engine run, including a dense replay, cancellation check or instance verification. | Module declaring the function |
| `instances_requested` | The partitioner looks up a generic function instance by link name. Repeated lookups count. | Module declaring the generic |
| `instances_created` | The partitioner adds a new concrete function to the partition. An async poll counts separately. | Module declaring the generic |
| `partition_keys_recomputed` | The compiler computes a base cache key for a code generation unit. It counts that work even if the object hits. Later adjustments for inlined callees are separate. | Module or shard owning the key |

The compiler classifies a module by its shipped standard library flag.
Dependencies outside the distribution count as user code. A generic library
function instantiated with a user type still belongs to the library. Its
project-specific instance shard counts as user work. Only canonical pure
standard library shards count as standard library keys. Ordinary module
keys follow the module and a whole-program key follows the entry module.

## Reading a build

Two calls to `id<i32>` can make three requests and create one instance.
Reachability requests the distinct instance once. Placement looks it up
again at both call sites. Calling `id<u64>` at the second site raises those
counts to four requests and two instances. The compiler checks the generic
body once. Optional instance verification adds borrow runs after substitution.
Parallel borrow workers count only the pass whose results the compiler adopts.

On a no-op hit all five counts are zero. A daemon request with
`daemon_program_hit=1` reused a checked program and may have rechecked
edited bodies. A cold compiler process can still hydrate shipped modules
when `std_snapshot_hit=1`. See [summary metrics](summary-metrics.md) for
partial reuse and [object validation](object-validation-counters.md) for
the bytes read during a cache hit.

## Measuring a new instance

Add `--shape vortex --command build --scenarios new-instance` to
`scripts/benchmark_builds.py`. This scenario is opt-in. The generated
project already calls a generic slot function with a 64-bit unsigned
argument. The edit adds a 32-bit specialization to one module in the middle
of the dependency graph. The argument changes with each sample. The Crux
and C++ builds must both produce the result predicted by the evaluator.

With `--crux-counters`, each Crux sample must have one more instance than
the warm build. The harness checks the user count when available and checks
the original counts and exit code again after restoring the base. Use a
separate run without counters for timing comparisons.

See the [Windows and Linux edit baselines](vortex-edit-baselines.md)
for full-size results and the difference between changed cache entries
and compiled units.
