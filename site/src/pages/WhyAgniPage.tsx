import { useEffect } from "react";
import { Link } from "react-router-dom";

const COMPARISONS = [
  {
    from: "C / C++",
    whyAgni: [
      "Explicit move semantics, scoped borrows, and checked integer arithmetic prevent common UAF and overflow bugs at compile or trap time.",
      "Typed `fails` / `try` results replace ad-hoc error codes and unchecked exceptions.",
      "Direct `extern C`, `export C`, and `agni bind-c` (libclang) keep interop straightforward.",
    ],
    tradeoffs: [
      "Smaller ecosystem and fewer third-party libraries than decades-old C/C++ ecosystems.",
      "Prebuilt release archives currently target Windows x64 and Linux x64 only.",
    ],
  },
  {
    from: "Rust",
    whyAgni: [
      "Borrowing uses explicit `from` return-source clauses instead of named lifetime parameter syntax (`'a`).",
      "Familiar C-style loops and single-driver tooling (`agni`, `agni ui`).",
      "Checked arithmetic stays explicit with wrapping operators (`+%`, `*%`) when desired.",
    ],
    tradeoffs: [
      "Younger language and package ecosystem with far fewer crates/packages than crates.io.",
      "Some advanced areas (const generics, async, ref structs) are currently marked limited in features.toml.",
    ],
  },
  {
    from: "Go",
    whyAgni: [
      "No garbage collector: deterministic destruction and explicit ownership suited to systems, desktop UI, and graphics.",
      "Exhaustive enums, optionals (no implicit nil dereference), and typed `fails` error contracts.",
      "Direct C ABI calls without cgo-style runtime scheduling overhead.",
    ],
    tradeoffs: [
      "More explicit memory and ownership rules than Go's garbage-collected model.",
      "No built-in M:N goroutine scheduler; async uses explicit `async fn` / `await` and local tasks.",
    ],
  },
  {
    from: "Zig",
    whyAgni: [
      "Compile-time checked ownership and borrowing catches use-after-move and aliasing conflicts statically.",
      "Integrated package manager, formatter, LSP, doc generator, and interactive menu in one `agni` binary.",
      "Explicit interfaces and `const for` metadata reflection.",
    ],
    tradeoffs: [
      "Less flexible than arbitrary comptime execution in Zig; annotations and `const for` stay intentionally constrained.",
      "Requires host LLVM/Clang/MSVC toolchain prerequisites for linking native executables.",
    ],
  },
  {
    from: "C#",
    whyAgni: [
      "Compiles directly to standalone native binaries via LLVM without a managed GC runtime.",
      "Value-oriented structs, explicit heap ownership (`own T`), and direct C/native library calls.",
      "Familiar `var`/`let`, properties-free predictable struct layout, and `$` string interpolation.",
    ],
    tradeoffs: [
      "No runtime reflection, dynamic JIT, or massive BCL comparable to .NET.",
      "Tooling and IDE extensions (VS Code, Zed) are younger than Visual Studio / Rider.",
    ],
  },
];

export function WhyAgniPage() {
  useEffect(() => {
    document.title = "Why Agni? — Comparisons & Honest Tradeoffs";
    window.scrollTo({ top: 0 });
  }, []);

  return (
    <main className="mx-auto max-w-6xl px-4 py-10 sm:px-6 sm:py-14 space-y-10">
      <section className="space-y-4">
        <div className="inline-flex items-center gap-2 rounded-full border border-agni-orange/35 bg-agni-orange/10 px-3 py-1 font-mono text-xs font-semibold text-agni-orange">
          Why Agni?
        </div>
        <h1 className="font-display text-3xl sm:text-4xl lg:text-5xl font-bold tracking-tight text-text-primary">
          Comparisons &amp; <span className="agni-gradient-text">honest tradeoffs</span>
        </h1>
        <p className="max-w-3xl text-base text-text-secondary leading-relaxed">
          Agni aims for predictable native systems code with readable ownership and error handling.
          These comparisons focus on design and workflow differences rather than unmeasured
          performance claims.
        </p>
      </section>

      <div className="space-y-5">
        {COMPARISONS.map((item) => (
          <article
            key={item.from}
            className="rounded-2xl border border-border-subtle bg-surface-elevated p-6 space-y-4"
          >
            <h2 className="font-display text-xl font-bold text-text-primary">
              Coming from <span className="text-agni-orange">{item.from}</span>
            </h2>
            <div className="grid gap-5 md:grid-cols-2">
              <div className="space-y-2">
                <h3 className="font-mono text-xs font-semibold uppercase tracking-wider text-emerald-600 dark:text-emerald-400">
                  What you gain
                </h3>
                <ul className="list-disc space-y-1.5 pl-5 text-sm text-text-secondary">
                  {item.whyAgni.map((pt) => (
                    <li key={pt}>{pt}</li>
                  ))}
                </ul>
              </div>
              <div className="space-y-2">
                <h3 className="font-mono text-xs font-semibold uppercase tracking-wider text-amber-600 dark:text-amber-400">
                  Tradeoffs to know
                </h3>
                <ul className="list-disc space-y-1.5 pl-5 text-sm text-text-secondary">
                  {item.tradeoffs.map((pt) => (
                    <li key={pt}>{pt}</li>
                  ))}
                </ul>
              </div>
            </div>
          </article>
        ))}
      </div>

      <section className="flex flex-wrap items-center gap-3 rounded-2xl border border-border-subtle bg-surface-elevated p-6">
        <Link to="/examples/hello-world" className="agni-btn-chamfer px-5 py-2.5 text-sm">
          Try Hello World
        </Link>
        <Link
          to="/docs/01-tour"
          className="inline-flex items-center rounded-xl border border-border-subtle bg-surface px-4 py-2.5 text-sm font-semibold text-text-primary hover:border-agni-orange/60 transition"
        >
          Read Language Tour →
        </Link>
        <Link
          to="/support"
          className="inline-flex items-center rounded-xl border border-border-subtle bg-surface px-4 py-2.5 text-sm font-medium text-text-secondary hover:border-agni-orange/60 hover:text-text-primary transition"
        >
          Support Matrix
        </Link>
      </section>
    </main>
  );
}
