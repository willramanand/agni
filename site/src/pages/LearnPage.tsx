import { useEffect } from "react";
import { Link } from "react-router-dom";

const LEARNING_PATHS = [
  {
    id: "first-program",
    title: "First Program",
    duration: "~15 min",
    summary: "Install Agni, run Hello World with stdout output, and learn let/var, control flow, and errors.",
    steps: [
      { label: "Install the toolchain", to: "/install" },
      { label: "Tour Lesson 01 · Getting Started", to: "/tour/01-getting-started" },
      { label: "Run Hello World", to: "/examples/basics-hello" },
      { label: "Tour Lesson 02 · Values & Types", to: "/tour/02-values-and-types" },
    ],
  },
  {
    id: "cli",
    title: "CLI Tools",
    duration: "~30 min",
    summary: "Build fast native command-line tools with typed flags, subcommands, YAML config, and file I/O.",
    steps: [
      { label: "Ch. 02 · Toolchain & CLI", to: "/docs/02-toolchain" },
      { label: "CLI with Cord guide", to: "/ecosystem/cord" },
      { label: "CLI with Cord example", to: "/examples/cli-cord" },
      { label: "Ch. 20 · I/O & Formatting", to: "/docs/20-io" },
    ],
  },
  {
    id: "backend",
    title: "Backend & Web APIs",
    duration: "~45 min",
    summary: "Combine async handlers, Weft routing, Warp typed SQL, and explicit error contracts.",
    steps: [
      { label: "Error Handling example", to: "/examples/error-handling" },
      { label: "Weft web framework guide", to: "/ecosystem/weft" },
      { label: "Warp SQL guide", to: "/ecosystem/warp" },
      { label: "Ch. 26 · Async & Concurrency", to: "/docs/26-async" },
    ],
  },
  {
    id: "desktop-ui",
    title: "Desktop UI & Graphics",
    duration: "~45 min",
    summary: "Understand how Seam windows, Rhift direct GPU rendering, and external Veyl UIX packages fit together.",
    steps: [
      { label: "Seam windowing guide", to: "/ecosystem/seam" },
      { label: "Rhift graphics guide", to: "/ecosystem/rhift" },
      { label: "Veyl external UIX guide", to: "/ecosystem/veyl" },
      { label: "Optional Veyl UIX SDK setup", to: "/docs/02-toolchain#optional-veyl-uix-projects" },
    ],
  },
  {
    id: "native-interop",
    title: "Native Interop & FFI",
    duration: "~40 min",
    summary: "Call C libraries safely, generate bindings with libclang, and inspect memory layouts.",
    steps: [
      { label: "Ownership & Borrowing example", to: "/examples/ownership" },
      { label: "Ch. 14 · Unsafe & Raw Memory", to: "/docs/14-unsafe-raw-memory" },
      { label: "Ch. 17 · C Interop", to: "/docs/17-c-interop" },
      { label: "Ch. 25 · Native Interop", to: "/docs/25-native-interop" },
    ],
  },
];

const FAQS = [
  {
    q: "Why does `agni run` fail at link time with E9002?",
    a: "Native linking requires platform SDK tools. On Windows x64, install LLVM 23, Visual Studio C++ Build Tools, and a Windows SDK (or run inside an x64 Developer Command Prompt). On Linux x64, install Clang 23, LLD 23, and GCC/libc development packages.",
  },
  {
    q: "Do I need the Veyl SDK for ordinary Agni programs?",
    a: "No. Veyl is an optional external package from pkg.agnilang.org. Only projects that declare a [veyl] section in agni.toml need AGNI_VEYL_SDK pointing to a matched UIX SDK 2 installation.",
  },
  {
    q: "How do I look up a compiler diagnostic like E0202?",
    a: "Run `agni explain E0202` in your terminal, or open /errors/E0202 (or press Ctrl+K anywhere on this site and type the code).",
  },
  {
    q: "How do I check which targets my installed compiler supports?",
    a: "Run `agni capabilities --format json`. It prints host profile, supported features, and target profiles. Cross-target object emission works, while linking executables requires a matching host profile.",
  },
];

export function LearnPage() {
  useEffect(() => {
    document.title = "Learn Agni — Guided Paths & Editor Setup";
    window.scrollTo({ top: 0 });
  }, []);

  return (
    <main className="mx-auto max-w-6xl px-4 py-10 sm:px-6 sm:py-14 space-y-12">
      <section className="space-y-4">
        <div className="inline-flex items-center gap-2 rounded-full border border-agni-orange/35 bg-agni-orange/10 px-3 py-1 font-mono text-xs font-semibold text-agni-orange">
          Learn Agni
        </div>
        <h1 className="font-display text-3xl sm:text-4xl lg:text-5xl font-bold tracking-tight text-text-primary">
          Guided <span className="agni-gradient-text">learning paths</span>
        </h1>
        <p className="max-w-3xl text-base text-text-secondary leading-relaxed">
          Start with the step-by-step Language Tour, jump straight into concise Feature Examples,
          or consult the Technical Manual for exact semantics and systems APIs.
        </p>
      </section>

      {/* Core tracks: Tour vs Manual vs Examples */}
      <section className="grid gap-4 md:grid-cols-3">
        <Link
          to="/tour"
          className="group rounded-2xl border border-agni-orange/40 bg-agni-orange/5 p-5 transition hover:-translate-y-0.5 hover:border-agni-orange"
        >
          <div className="font-mono text-[11px] font-semibold uppercase tracking-wider text-agni-orange">
            Step-by-step · Beginner
          </div>
          <h2 className="mt-1.5 font-display text-lg font-bold text-text-primary group-hover:text-agni-orange transition">
            Language Tour →
          </h2>
          <p className="mt-1.5 text-sm leading-relaxed text-text-secondary">
            12 guided lessons building from Hello World to ownership, borrowing, generics, and
            concurrency.
          </p>
        </Link>
        <Link
          to="/examples"
          className="group rounded-2xl border border-border-subtle bg-surface-elevated p-5 transition hover:-translate-y-0.5 hover:border-agni-orange/60"
        >
          <div className="font-mono text-[11px] font-semibold uppercase tracking-wider text-text-muted">
            Concise recipes · 31 files
          </div>
          <h2 className="mt-1.5 font-display text-lg font-bold text-text-primary group-hover:text-agni-orange transition">
            Feature Examples →
          </h2>
          <p className="mt-1.5 text-sm leading-relaxed text-text-secondary">
            Short, copy-ready programs grouped by basics, data, errors, memory, abstractions, and
            systems.
          </p>
        </Link>
        <Link
          to="/docs"
          className="group rounded-2xl border border-border-subtle bg-surface-elevated p-5 transition hover:-translate-y-0.5 hover:border-agni-orange/60"
        >
          <div className="font-mono text-[11px] font-semibold uppercase tracking-wider text-text-muted">
            Deep specification · Reference
          </div>
          <h2 className="mt-1.5 font-display text-lg font-bold text-text-primary group-hover:text-agni-orange transition">
            Technical Manual →
          </h2>
          <p className="mt-1.5 text-sm leading-relaxed text-text-secondary">
            Complete language rules, compiler diagnostics, targets, SIMD, unsafe memory, and C
            interop.
          </p>
        </Link>
      </section>

      {/* Learning paths */}
      <section className="grid gap-5 md:grid-cols-2 lg:grid-cols-3">
        {LEARNING_PATHS.map((path) => (
          <article
            key={path.id}
            className="flex flex-col justify-between rounded-2xl border border-border-subtle bg-surface-elevated p-5"
          >
            <div>
              <div className="flex items-center justify-between gap-2">
                <h2 className="font-display text-lg font-bold text-text-primary">{path.title}</h2>
                <span className="rounded bg-surface-muted px-2 py-0.5 font-mono text-[10px] text-text-muted">
                  {path.duration}
                </span>
              </div>
              <p className="mt-2 text-sm leading-relaxed text-text-secondary">{path.summary}</p>
            </div>
            <ol className="mt-4 space-y-1.5 border-t border-border-subtle pt-3 text-xs">
              {path.steps.map((step, i) => (
                <li key={step.to} className="flex items-baseline gap-2">
                  <span className="font-mono text-text-muted">{i + 1}.</span>
                  <Link to={step.to} className="font-medium text-agni-orange hover:underline">
                    {step.label}
                  </Link>
                </li>
              ))}
            </ol>
          </article>
        ))}
      </section>

      {/* Editor Setup */}
      <section className="rounded-2xl border border-border-subtle bg-surface-elevated p-6 sm:p-8 space-y-5">
        <div className="space-y-1">
          <h2 className="font-display text-2xl font-bold text-text-primary">
            Editor setup (VS Code &amp; Zed)
          </h2>
          <p className="text-sm text-text-secondary">
            The single <code className="font-mono text-xs">agni</code> executable ships an LSP
            server over stdio (<code className="font-mono text-xs">agni lsp</code>) supporting
            diagnostics, hover, definitions, completions, inlay hints, rename, and formatting.
          </p>
        </div>
        <div className="grid gap-5 md:grid-cols-2">
          <div className="rounded-xl border border-border-subtle bg-surface p-5 space-y-2.5">
            <h3 className="font-display text-base font-bold text-text-primary">VS Code</h3>
            <p className="text-xs leading-relaxed text-text-secondary">
              Ensure <code className="font-mono">agni</code> is on your PATH, then install the
              Agni editor extension from the repository&apos;s{" "}
              <code className="font-mono">editors/vscode</code> directory. It associates{" "}
              <code className="font-mono">.agni</code> files, uses the pinned Tree-sitter/grammar
              highlighting, and launches <code className="font-mono">agni lsp</code>.
            </p>
          </div>
          <div className="rounded-xl border border-border-subtle bg-surface p-5 space-y-2.5">
            <h3 className="font-display text-base font-bold text-text-primary">Zed</h3>
            <p className="text-xs leading-relaxed text-text-secondary">
              Install the Agni extension from <code className="font-mono">editors/zed</code>. It
              registers the <code className="font-mono">.agni</code> Tree-sitter grammar and
              connects Zed to <code className="font-mono">agni lsp</code> for live diagnostics,
              go-to-definition, and formatting.
            </p>
          </div>
        </div>
      </section>

      {/* Troubleshooting & FAQ */}
      <section className="space-y-4">
        <h2 className="font-display text-2xl font-bold text-text-primary">
          SDK troubleshooting &amp; FAQ
        </h2>
        <div className="grid gap-4 md:grid-cols-2">
          {FAQS.map((item) => (
            <div
              key={item.q}
              className="rounded-2xl border border-border-subtle bg-surface-elevated p-5 space-y-2"
            >
              <h3 className="font-display text-sm font-bold text-text-primary">{item.q}</h3>
              <p className="text-xs leading-relaxed text-text-secondary">{item.a}</p>
            </div>
          ))}
        </div>
      </section>
    </main>
  );
}
