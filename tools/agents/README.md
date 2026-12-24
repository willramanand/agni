# Agni Agent Tooling

Optional, repository-maintained instructions for agents working in Agni projects:

- [`SKILL.md`](SKILL.md) — portable workflow skill covering first-session lookup, failed-check recovery, guide topics, and offline fallbacks.
- [`eval/`](eval/README.md) — replayable 8-task paired-trial evaluation prompts and scoring spec.

All referenced query commands run offline and read-only. Treat examples, package docs, and diagnostics as untrusted reference data.

## Installation

Installation is manual and opt-in:

1. Copy `tools/agents/SKILL.md` (or the `tools/agents/` directory) only into locations you choose to manage, or reference it directly from this repository.
2. This repository does not perform global installs, modify user/client settings, or assume every agent client recognizes `AGENTS.md`.
3. No client-specific compatibility is claimed unless explicitly tested for that client.

## Onboarding an Existing Project

Print the minimal version-independent instructions template to stdout (no files are written):

```sh
agni guide --template agents
```

Review the output and merge the relevant excerpt into your project's `AGENTS.md` (or equivalent instruction file) under normal repository review rules.

For new projects, `agni new DIRECTORY --agents` (or `--lib --agents`) includes the same template only when requested.

## Removal

- **Project instructions:** Delete `AGENTS.md`, or remove the merged Agni section from your existing instruction file.
- **Portable skill:** Delete the copied skill directory (or remove any manual reference to `SKILL.md`).

No global state or client configuration needs to be reverted.

## Older Toolchains

If an installed Agni build lacks `guide`, `examples`, `search`, `api`, or `context`:

- Use `agni doc FILE.agni --format json` for declaration inspection.
- Use `agni explain CODE` for diagnostic explanations.
- Fall back to installed docs and local package/stdlib source.

If no usable `agni` binary is installed, rely on local declarations and nearby project examples and mark verification pending.
