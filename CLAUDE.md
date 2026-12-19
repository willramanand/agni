# Agni compiler and standard library

Before creating a branch, follow the [repository branch-naming rule](AGENTS.md).
Use a purpose-based name such as `feat-project-policy` or `fix-glyph-atlas-bounds`.
Omit assistant names and use the same branch name across coordinated repositories.

## Building Agni

Build the `agni` target for file and project commands. See [Build the toolchain](README.md#build-the-toolchain)
for host prerequisites and [build identity](docs/architecture/build-identity.md) for the internal formatter
bootstrap, CMake settings and identity checks.

## Changes requested by consumer projects

Do not change the compiler, std or first-party libraries just because one project (ProjectThoth, vortex-crux, veyl,
rhift, an agni-packages package, ...) asks or would find it convenient. Change them only when the request exposes an
actual gap that would affect any user, or something users of a language / std / library absolutely expect.

- Ask: would any user hit this or expect this? Yes → fix it here, with a test; the commit body states the general
  case, not the project. No → it is the app's job: answer with the pattern to use on existing pieces, or propose the
  general version a library would offer instead.
- Bugs, soundness holes and security issues always count as general.
- std stays building blocks (small, general primitives); opinionated framework / policy code belongs in packages.

## Complexity Review Gate (`AS-21`, Spec §1 F1–F8)

Before landing any new language feature, type-system rule, or core stdlib abstraction, verify the 6-point F1–F8 gate in `docs/Agni_Language_Spec.md` (§1):
1. **Demand (`F8`):** Real consumer counts, failing scenario fixture, or soundness requirement.
2. **Simpler alternatives (`F1`–`F2`):** Keep current rule, compose existing rules, or library API rejected with reason.
3. **Rule interactions (`F3`):** Local reasoning, ownership/borrowing/async safety, and Inference-Publication Rule preserved.
4. **Runtime & build cost (`F1`, `F4`):** Observable runtime cost explicit; matched A/B build/borrow cost within F4 (`<=1%` edit, `<=5%` borrow).
5. **Diagnostics & migration (`F5`–`F6`):** Registered error/lint code, fix-it where mechanical, and migration path.
6. **Net complexity (`F2`, `F7`):** Single C++ implementation path; note what existing complexity is removed or frozen in exchange.
