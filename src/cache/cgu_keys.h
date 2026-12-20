#ifndef AGNI_SRC_CACHE_CGU_KEYS_H_
#define AGNI_SRC_CACHE_CGU_KEYS_H_

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "base/digest.h"

namespace crux {

struct Program;
struct Partition;

// Everything outside the program that shapes a CGU's object (D41).
struct CguKeyContext {
  std::string build_id;  // compiler sources + build settings (CRUX_BUILD_ID)
  std::string
      llvm_identity;  // configured LLVM library: version, path, size, mtime
  std::string target_json;  // target_description_json of the selected target
  std::string triple;
  // P2 a6: opt_option() of the level ("-O0" / "-O1[..]" / "-O2"); keyed without
  // the dash, so O0 / O2 keep the keys they always had.
  std::string option = "-O0";
  bool trace_resources = false;
  bool emit_llvm = false;
  // H1.1 (D76): `none` / `lines` / `full`, and the remap list as `from=to`
  // lines.
  std::string debug = "none";
  std::string remap = {};
  // H1.5 (D509): the sanitizer set (`address`); empty = off and keyed exactly
  // as before.
  std::string sanitize = {};
  // H2.4a (D581): `on` / `off` when --unsafe-checks differs from the level's
  // default; empty = default and keyed exactly as before.
  std::string unsafe_checks = {};
  // RF2.a1: `shared` / `static` for a library build (shared on Windows =
  // dllexport objects); empty = executable and keyed exactly as before.
  std::string library = {};
  // P2 a3: the O2 CGU strategy (`whole` / `module`); keyed only when
  // optimizing.
  std::string cgus = {};
  // V-003: --test / --bench builds emit the root-package test/bench table in
  // the entry CGU.
  bool test_build = false;
  bool bench_build = false;
  // R10.3: LTO mode (`thin` when ThinLTO bitcode is emitted); empty = off
  // (existing keys intact).
  std::string lto = {};
  // Phase 5A: codegen backend (`fast` vs `llvm`) so fast_x64 and LLVM objects
  // never collide.
  std::string backend = {};
};
// The per-unit part of cgu_keys (raw 32-byte BLAKE3 of "crux-cgu-unit-4" and
// the unit's source, path, package, runtime path, module name, embeds,
// condition inputs, symbol import identities and each direct import's name,
// package and interface_surface_hash). P2 b4 summaries verify a skipped unit
// against it. Calls interface_surface_hash (single thread).
std::string unit_input_digest(const Program& program, size_t index,
                              uint64_t* source_bytes_hashed = nullptr);
// Perf Track 4: signature-only provider context digest for downstream CGUs that
// instantiate generics from or inline-copy from unit `index`. Excludes
// unreferenced private non-inline non-generic function bodies/helpers and
// private-body closures so private implementation edits leave downstream CGU
// keys unchanged.
std::string unit_provider_context_digest(const Program& program, size_t index);
// unit_input_digest per unit, computed once on first use (P2 b4: or taken from
// `precomputed`, the summary check's digests of this same program state) and
// shared by cgu_keys and copy_key. `source_bytes_hashed` (optional) grows by
// the source bytes hashed. Single thread.
class UnitInputs {
 public:
  explicit UnitInputs(const Program& program,
                      uint64_t* source_bytes_hashed = nullptr,
                      const std::vector<std::string>* precomputed = nullptr);
  const std::string& operator()(size_t unit);
  uint64_t* bytes_hashed() const { return source_bytes_hashed; }

 private:
  const Program& program;
  uint64_t* source_bytes_hashed;
  const std::vector<std::string>* precomputed;
  std::vector<std::optional<std::string>> inputs;
};
// One key per CGU of `cgus`, in CGU order: keyed BLAKE3 under `secret` of
// "crux-cgu-11", the context (at O2 with the CGU strategy, P2 a3), and per unit
// the CGU lowers (one, or every unit for the whole-program CGU) its unit input
// (unit_input_digest: source path, package id, runtime path, module name,
// source bytes, condition inputs (H5.3a) plus the module name, package id and
// interface surface hash (P2 b5) of each direct import); for a unit CGU the
// same for each provider unit and the transitive layout of its instances' type
// arguments (PF1.a); for the entry CGU under --test/--bench the root-package
// test/bench table, otherwise the StartupHooks inputs; then the entry flag,
// bucket and bucket count. Fields are length-prefixed, so no two inputs share
// an encoding. A CGU of Partition::cross_unit_inline is looked up and stored
// under copy_key of this key instead (P2 a4). Calls interface_surface_hash
// (single thread).
std::vector<Digest> cgu_keys(const Digest& secret, const CguKeyContext& context,
                             const Program& program, const Partition& cgus,
                             UnitInputs& inputs);
// P2 a4 (D-P2.31): the key of a CGU of Partition::cross_unit_inline (O2
// per-module, D-P2.30), whose lowering copies bodies of other units it calls:
// keyed BLAKE3 of "crux-cgu-copy-1", its cgu_keys key `base`, and per name of
// `callees` (the other units' functions its lowering referenced,
// IrCounts::cross_unit_callees) the name and what partition/cross_unit.h CopiedFrom
// answers now: a copy -> the copied unit's unit input (+ for an instance the
// layout of its type arguments), a call -> the callee unit's interface surface
// hash, unknown name -> a marker. Lowering is a function of the base inputs and
// these answers, so the key a build computes from the callees recorded last
// time (CopyRecord) equals that build's key exactly when every answer is
// unchanged: a body edit rebuilds only the CGUs that copied from its unit.
// Single thread.
Digest copy_key(const Digest& secret, const Digest& base,
                const Program& program, const Partition& cgus,
                const std::vector<std::string>& callees, UnitInputs& inputs,
                size_t cgu_unit = SIZE_MAX);

// P2 b1: unit_input_digest of every unit, in unit order, on up to `workers`
// threads. The interface-surface memo is filled first on the calling thread, so
// the workers only read it. Same bytes and `source_bytes_hashed` total as the
// serial loop; rethrows a worker's exception.
std::vector<std::string> unit_input_digests(
    const Program& program, size_t workers,
    uint64_t* source_bytes_hashed = nullptr);

}  // namespace crux

#endif  // AGNI_SRC_CACHE_CGU_KEYS_H_
