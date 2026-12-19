# Branch naming

When creating a branch for long-running work, use a lowercase, hyphenated name
that describes the change. This repository rule overrides any default assistant
prefix. If the user explicitly names a branch for the task, use that name.

Choose the prefix that best describes the work.

| Purpose | Example |
| --- | --- |
| New functionality | `feat-project-policy` |
| Bug fix | `fix-glyph-atlas-bounds` |
| Restructuring | `refactor-shader-loading` |
| Performance | `perf-reduce-parser-allocations` |
| Documentation | `docs-branch-naming` |
| Tests | `test-window-events` |
| Continuous integration | `ci-validate-packages` |
| Build tooling | `build-update-llvm` |
| Maintenance | `chore-refresh-dependencies` |
| Release preparation | `release-agni-0-9-0` |

Do not include assistant names such as `codex/`, `claude/` or `gemini/` in
branch names. For a coordinated change across Agni and Agni Packages, use the
same descriptive branch name in both repositories.
