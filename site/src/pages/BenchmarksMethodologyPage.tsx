import { Link } from "react-router-dom";
import { PUBLIC_BENCHMARKS } from "../generated/benchmarks-data.ts";

export function BenchmarksMethodologyPage() {
  return (
    <main id="main-content" className="mx-auto max-w-4xl px-4 py-10 sm:px-6 lg:px-8">
      <header className="mb-8 border-b border-border-subtle pb-6">
        <p className="text-xs font-mono text-text-muted">
          Methodology · Agni {PUBLIC_BENCHMARKS.toolchain_version}
        </p>
        <h1 className="mt-2 text-3xl font-bold tracking-tight text-text-primary">
          Benchmark Methodology &amp; Proof Modes
        </h1>
        <p className="mt-3 text-sm leading-6 text-text-secondary">
          How Agni measures compile latency, separates guarantee modes, guards against host drift,
          and sanitizes published datasets.
        </p>
        <div className="mt-4">
          <Link
            to="/benchmarks"
            className="text-sm font-medium text-agni-orange hover:underline"
          >
            ← Back to benchmarks overview
          </Link>
        </div>
      </header>

      <div className="space-y-8 text-sm leading-6 text-text-secondary">
        <section>
          <h2 className="text-lg font-semibold text-text-primary">1. Paired sampling &amp; A/A controls</h2>
          <p className="mt-2">
            Every comparison alternates baseline and candidate execution order (AB / BA) across
            independent sessions on a pinned host. Before claiming any change, an A/A control runs
            the identical frozen compiler in both arms to verify host repeatability drift stays
            within 3%.
          </p>
        </section>

        <section>
          <h2 className="text-lg font-semibold text-text-primary">2. Separate proof &amp; safety modes</h2>
          <p className="mt-2">
            Agni checks integer overflow and slice bounds by default. Cross-language tables never
            merge checked and unchecked modes into a single ranking, and never average Windows x64
            and Linux x64 hosts together.
          </p>
        </section>

        <section>
          <h2 className="text-lg font-semibold text-text-primary">3. Regeneration &amp; redaction gates</h2>
          <p className="mt-2">
            Site build scripts recompute paired medians directly from sanitized{" "}
            <code>samples.ndjson</code> files, verify schema versions and run membership, and reject
            any manifest containing absolute user paths, usernames, duplicate IDs, or unsafe markup.
          </p>
        </section>

        <section>
          <h2 className="text-lg font-semibold text-text-primary">4. Unavailable tools &amp; pending features</h2>
          <p className="mt-2">
            When a reference toolchain (such as Blood or Linux-only Rattle on Windows) is absent or
            unsupported on a host, the cell is explicitly reported as unavailable rather than
            estimated. Similarly, live package hot reload is distinguished from the verified restart
            path until separately qualified.
          </p>
        </section>
      </div>
    </main>
  );
}
