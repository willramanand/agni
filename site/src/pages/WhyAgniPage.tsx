import { useEffect } from "react";
import { Link } from "react-router-dom";
import { highlightCode } from "../lib/highlight.tsx";

const COMPARISONS = [
  {
    id: "c-cpp",
    from: "C / C++",
    whyAgni: [
      "Explicit move semantics, scoped borrows, and checked integer arithmetic catch common use-after-free and overflow bugs at compile or trap time.",
      "Typed `fails` / `try` results replace ad-hoc C error codes and unchecked C++ exceptions.",
      "Direct `extern C`, `export C`, and `agni bind-c` (libclang) keep C ABI interop straightforward.",
    ],
    tradeoffs: [
      "Much smaller ecosystem and fewer third-party libraries than established C and C++ ecosystems.",
      "C++ templates, classes, and headers do not bind directly; expose a C ABI boundary for C++ libraries.",
      "Prebuilt release archives currently target Windows x64 and Linux x64 only.",
    ],
  },
  {
    id: "rust",
    from: "Rust",
    whyAgni: [
      "Borrowing uses explicit `from` return-source clauses instead of named lifetime parameter syntax (`'a`).",
      "Familiar C-style loops and single-driver tooling (`agni`, `agni ui`).",
      "Checked arithmetic stays explicit with wrapping operators (`+%`, `*%`) when desired.",
    ],
    tradeoffs: [
      "Younger language and package ecosystem with far fewer packages than crates.io.",
      "Some advanced areas (const generics, async, ref structs) are currently marked limited in features.toml.",
    ],
  },
  {
    id: "go",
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
    id: "zig",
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
    id: "csharp",
    from: "C#",
    whyAgni: [
      "Compiles directly to standalone native binaries via LLVM without a managed GC runtime.",
      "Value-oriented structs, explicit heap ownership (`own T`), and direct C/native library calls.",
      "Familiar `var`/`let`, predictable struct layout, and `$` string interpolation.",
    ],
    tradeoffs: [
      "No runtime reflection, dynamic JIT, or massive BCL comparable to .NET.",
      "Tooling and IDE extensions (VS Code, Zed) are younger than Visual Studio / Rider.",
    ],
  },
];

const BORROW_SLICE_CODE = `fn head_slice(buf: &Buffer, n: usize): Slice<u8> from buf {
    return buf.data.as_slice()[0..n];
}`;

const FALLIBLE_CALL_CODE = `fn load_port(path: StringView): u16 fails ConfigError {
    match (fs::read_to_string(path)) {
        ok(text) => {
            return parse_port(text.view());
        }
        err(_) => {
            return err(ConfigError::MissingFile);
        }
    }
}`;

export function WhyAgniPage() {
  useEffect(() => {
    window.scrollTo({ top: 0 });
  }, []);

  return (
    <main id="main-content" className="mx-auto max-w-6xl px-4 py-10 sm:px-6 sm:py-14 space-y-10">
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
        <nav aria-label="Language comparisons" className="flex flex-wrap gap-2 pt-1">
          {COMPARISONS.map((item) => (
            <a
              key={item.id}
              href={`#${item.id}`}
              className="rounded-lg border border-border-subtle bg-surface-elevated px-3 py-1 font-mono text-xs text-text-secondary hover:border-agni-orange/60 hover:text-agni-orange transition"
            >
              {item.from}
            </a>
          ))}
          <a
            href="#task-comparisons"
            className="rounded-lg border border-border-subtle bg-surface-elevated px-3 py-1 font-mono text-xs text-text-secondary hover:border-agni-orange/60 hover:text-agni-orange transition"
          >
            Task comparisons
          </a>
        </nav>
      </section>

      <div className="space-y-5">
        {COMPARISONS.map((item) => (
          <article
            key={item.id}
            id={item.id}
            className="scroll-mt-24 rounded-2xl border border-border-subtle bg-surface-elevated p-6 space-y-4"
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

      <section id="task-comparisons" className="scroll-mt-24 space-y-5">
        <div className="space-y-1">
          <h2 className="font-display text-2xl font-bold text-text-primary">
            Task comparisons in Agni
          </h2>
          <p className="text-sm text-text-secondary">
            How Agni expresses two common systems-programming contracts compared with manual C
            discipline or lifetime-parameter syntax.
          </p>
        </div>

        <div className="grid gap-5 md:grid-cols-2">
          <article
            id="returning-a-borrow"
            className="scroll-mt-24 rounded-2xl border border-border-subtle bg-surface-elevated p-5 space-y-3"
          >
            <h3 className="font-display text-lg font-bold text-text-primary">
              Returning a borrowed slice with <code className="font-mono text-agni-orange">from</code>
            </h3>
            <pre className="overflow-x-auto rounded-xl border border-neutral-700 bg-neutral-900 p-4 font-mono text-xs leading-relaxed text-neutral-100">
              <code>{highlightCode(BORROW_SLICE_CODE, "agni")}</code>
            </pre>
            <p className="text-xs leading-relaxed text-text-secondary">
              Instead of naming a lifetime parameter like <code className="font-mono">&apos;a</code> or
              relying on caller comments in C, <code className="font-mono">from buf</code> ties the
              returned <code className="font-mono">Slice&lt;u8&gt;</code> directly to{" "}
              <code className="font-mono">buf</code>. Tradeoff: structs that store borrowed views
              must be declared <code className="font-mono">ref struct</code>, which cannot escape
              into owned heap storage.
            </p>
            <Link to="/docs/06-borrowing" className="inline-block text-xs font-semibold text-agni-orange hover:underline">
              Read Ch. 06 — Borrowing and from →
            </Link>
          </article>

          <article
            id="fallible-calls"
            className="scroll-mt-24 rounded-2xl border border-border-subtle bg-surface-elevated p-5 space-y-3"
          >
            <h3 className="font-display text-lg font-bold text-text-primary">
              Handling a fallible call with <code className="font-mono text-agni-orange">fails</code> /{" "}
              <code className="font-mono text-agni-orange">try</code>
            </h3>
            <pre className="overflow-x-auto rounded-xl border border-neutral-700 bg-neutral-900 p-4 font-mono text-xs leading-relaxed text-neutral-100">
              <code>{highlightCode(FALLIBLE_CALL_CODE, "agni")}</code>
            </pre>
            <p className="text-xs leading-relaxed text-text-secondary">
              The compiler rejects ignored <code className="font-mono">fails</code> results (
              <Link to="/errors/E0301" className="text-agni-orange hover:underline">
                E0301
              </Link>
              ) and keeps error propagation visible at every call site via{" "}
              <code className="font-mono">try</code> or exhaustive{" "}
              <code className="font-mono">match</code>. Tradeoff: more explicit signatures than
              unchecked exceptions when wiring deep call chains.
            </p>
            <Link to="/docs/09-errors" className="inline-block text-xs font-semibold text-agni-orange hover:underline">
              Read Ch. 09 — Errors: fails and try →
            </Link>
          </article>
        </div>
      </section>

      <section className="flex flex-wrap items-center gap-3 rounded-2xl border border-border-subtle bg-surface-elevated p-6">
        <Link to="/examples/basics-hello" className="agni-btn-chamfer px-5 py-2.5 text-sm">
          Try Hello World
        </Link>
        <Link
          to="/tour"
          className="inline-flex items-center rounded-xl border border-border-subtle bg-surface px-4 py-2.5 text-sm font-semibold text-text-primary hover:border-agni-orange/60 transition"
        >
          Take the Language Tour →
        </Link>
        <Link
          to="/docs"
          className="inline-flex items-center rounded-xl border border-border-subtle bg-surface px-4 py-2.5 text-sm font-medium text-text-secondary hover:border-agni-orange/60 hover:text-text-primary transition"
        >
          Technical Manual →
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
