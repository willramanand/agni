#pragma once

// Per-CGU build cache (fast-builds P1c 14b, D40 / D41). One object per CGU in a store shared by
// every cache slot, `<cache root>/objects/<key hex>.o`, and one manifest per slot (per output)
// that maps CGU keys to the keyed digest and size of the object built for them, plus a record of
// the executable last linked from them. The cache directory may sit in an untrusted checkout:
// keys, digests and the manifest MAC are keyed by the per-user secret (hash.hpp), the manifest is
// bounded and parsed strictly, and every reused object is re-hashed before it is linked.

#include "hash.hpp"

#include <cstdint>
#include <filesystem>
#include <optional>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace crux {
struct Program;
struct Partition;
struct ReachabilityOptions;
struct SummaryReachMap;
struct Type;

// Read bounds (untrusted input): CGU entries, recorded object size, manifest bytes. 2^20 CGUs =
// one per module of a million-module program (a representation limit, not a project cap); a
// build of more CGUs writes no manifest. The entry ceiling D60 retention keeps is 100000.
constexpr size_t manifest_entry_limit = size_t{1} << 20;
constexpr size_t manifest_retention_ceiling = 100000;
constexpr uint64_t object_size_limit = uint64_t{1} << 40;
// Bytes a manifest of `entries` entries can take: header + mac line + `entries` longest `cgu`
// lines ("cgu " + 64 + ' ' + 64 + ' ' + 13 digits + '\n' = 148) + the exe line.
constexpr size_t manifest_size_bound(size_t entries) {
    return 20 + 69 + entries * 148 + 69;
}
// D61: entries a build of `cgus` CGUs reads from its slot's manifest: a manifest written for at
// most twice as many CGUs, or with the retention ceiling (14.8 MB, under 16 MiB), whichever is
// more; never above manifest_entry_limit. A planted manifest in a checkout so costs at most
// ~16 MiB of reading for any program of <= 100000 CGUs and stays proportional to the program
// above that; a larger manifest (the program shrank by more than half) is a full miss and
// rewrite.
constexpr size_t manifest_read_entries(size_t cgus) {
    const size_t wanted = cgus > manifest_entry_limit / 2 ? manifest_entry_limit : 2 * cgus;
    const size_t floor = wanted > manifest_retention_ceiling ? wanted : manifest_retention_ceiling;
    return floor < manifest_entry_limit ? floor : manifest_entry_limit;
}

// Everything outside the program that shapes a CGU's object (D41).
struct CguKeyContext {
    std::string build_id;      // compiler sources + build settings (CRUX_BUILD_ID)
    std::string llvm_identity; // configured LLVM library: version, path, size, mtime
    std::string target_json;   // target_description_json of the selected target
    std::string triple;
    // P2 a6: opt_option() of the level ("-O0" / "-O1[..]" / "-O2"); keyed without the dash, so
    // O0 / O2 keep the keys they always had.
    std::string option = "-O0";
    bool trace_resources = false;
    bool emit_llvm = false;
    // H1.1 (D76): `none` / `lines` / `full`, and the remap list as `from=to` lines.
    std::string debug = "none";
    std::string remap = {};
    // H1.5 (D509): the sanitizer set (`address`); empty = off and keyed exactly as before.
    std::string sanitize = {};
    // H2.4a (D581): `on` / `off` when --unsafe-checks differs from the level's default; empty =
    // default and keyed exactly as before.
    std::string unsafe_checks = {};
    // RF2.a1: `shared` / `static` for a library build (shared on Windows = dllexport objects);
    // empty = executable and keyed exactly as before.
    std::string library = {};
    // P2 a3: the O2 CGU strategy (`whole` / `module`); keyed only when optimizing.
    std::string cgus = {};
    // V-003: --test / --bench builds emit the root-package test/bench table in the entry CGU.
    bool test_build = false;
    bool bench_build = false;
    // R10.3: LTO mode (`thin` when ThinLTO bitcode is emitted); empty = off (existing keys intact).
    std::string lto = {};
    // Phase 5A: codegen backend (`fast` vs `llvm`) so fast_x64 and LLVM objects never collide.
    std::string backend = {};
};
// The per-unit part of cgu_keys (raw 32-byte BLAKE3 of "crux-cgu-unit-4" and the unit's source,
// path, package, runtime path, module name, embeds, condition inputs, symbol import identities
// and each direct import's name, package and interface_surface_hash). P2 b4 summaries verify a
// skipped unit against it. Calls interface_surface_hash (single thread).
std::string unit_input_digest(const Program& program, size_t index,
                              uint64_t* source_bytes_hashed = nullptr);
// Perf Track 4: signature-only provider context digest for downstream CGUs that instantiate
// generics from or inline-copy from unit `index`. Excludes unreferenced private non-inline
// non-generic function bodies/helpers and private-body closures so private implementation edits
// leave downstream CGU keys unchanged.
std::string unit_provider_context_digest(const Program& program, size_t index);
// unit_input_digest per unit, computed once on first use (P2 b4: or taken from `precomputed`,
// the summary check's digests of this same program state) and shared by cgu_keys and copy_key.
// `source_bytes_hashed` (optional) grows by the source bytes hashed. Single thread.
class UnitInputs {
  public:
    explicit UnitInputs(const Program& program, uint64_t* source_bytes_hashed = nullptr,
                        const std::vector<std::string>* precomputed = nullptr);
    const std::string& operator()(size_t unit);
    uint64_t* bytes_hashed() const {
        return source_bytes_hashed;
    }

  private:
    const Program& program;
    uint64_t* source_bytes_hashed;
    const std::vector<std::string>* precomputed;
    std::vector<std::optional<std::string>> inputs;
};
// One key per CGU of `cgus`, in CGU order: keyed BLAKE3 under `secret` of "crux-cgu-11", the
// context (at O2 with the CGU strategy, P2 a3), and per unit the CGU lowers (one, or every unit for
// the whole-program CGU) its unit input (unit_input_digest: source path, package id, runtime path,
// module name, source bytes, condition inputs (H5.3a) plus the module name, package id and
// interface surface hash (P2 b5) of each direct import); for a unit CGU the same for each
// provider unit and the transitive layout of its instances' type arguments (PF1.a); for the entry
// CGU under --test/--bench the root-package test/bench table, otherwise the StartupHooks inputs;
// then the entry flag, bucket and bucket count. Fields are length-prefixed, so no two inputs share
// an encoding. A CGU of Partition::cross_unit_inline is looked up and stored under copy_key of
// this key instead (P2 a4). Calls interface_surface_hash (single thread).
std::vector<Digest> cgu_keys(const Digest& secret, const CguKeyContext& context,
                             const Program& program, const Partition& cgus, UnitInputs& inputs);
// P2 a4 (D-P2.31): the key of a CGU of Partition::cross_unit_inline (O2 per-module, D-P2.30),
// whose lowering copies bodies of other units it calls: keyed BLAKE3 of "crux-cgu-copy-1", its
// cgu_keys key `base`, and per name of `callees` (the other units' functions its lowering
// referenced, IrCounts::cross_unit_callees) the name and what codegen/cgu.hpp copied_from
// answers now: a copy -> the copied unit's unit input (+ for an instance the layout of its type
// arguments), a call -> the callee unit's interface surface hash, unknown name -> a marker.
// Lowering is a function of the base inputs and these answers, so the key a build computes from
// the callees recorded last time (CopyRecord) equals that build's key exactly when every answer
// is unchanged: a body edit rebuilds only the CGUs that copied from its unit. Single thread.
Digest copy_key(const Digest& secret, const Digest& base, const Program& program,
                const Partition& cgus, const std::vector<std::string>& callees, UnitInputs& inputs,
                size_t cgu_unit = SIZE_MAX);

// P2 a4 (D-P2.31) copy records, one file per slot (`<slot>/copies`) beside the manifest:
//   "crux-cgu-copies 1\n" "mac <hex64>\n" ("base <hex64> <count>\n" ("fn <name>\n"){count})*
// MAC = keyed BLAKE3 of "crux-cgu-copies-mac-1\n" + the bytes after the mac line, checked in
// constant time before any parsing. Per record: a cgu_keys key (hex lower case, bases distinct)
// and `count` (decimal, no leading zero) link names, strictly ascending, non-empty, without
// '\n'. A record only steers which copy_key a build tries: a forged or stale one can only miss.
struct CopyRecord {
    Digest base{};
    std::vector<std::string> callees;
};
// Bytes a copies file of a build of `cgus` CGUs may take: 64 KiB per CGU, at least 16 MiB.
size_t copies_size_bound(size_t cgus);
std::string format_copies(const Digest& secret, const std::vector<CopyRecord>& records);
// The records a build writes: `current` (this build's), then `previous` ones whose base is not
// current while the count stays within manifest_retention(cgus) and the text within
// copies_size_bound(cgus); nothing when `current` alone is over the bound.
std::optional<std::vector<CopyRecord>> next_copies(const std::vector<CopyRecord>& current,
                                                   const std::vector<CopyRecord>* previous,
                                                   size_t cgus);
// The records `bytes` hold, or nothing when they are not exactly a copies file MAC'd under
// `secret` of at most `max_bytes` bytes. Never throws on content.
std::optional<std::vector<CopyRecord>> parse_copies(const Digest& secret, std::string_view bytes,
                                                    size_t max_bytes);
// parse_copies of a regular file read with read_bounded(max_bytes); a missing, oversized,
// non-regular or unreadable file is nothing.
std::optional<std::vector<CopyRecord>>
read_copies(const Digest& secret, const std::filesystem::path& file, size_t max_bytes);
// P2 b1: unit_input_digest of every unit, in unit order, on up to `workers` threads. The
// interface-surface memo is filled first on the calling thread, so the workers only read it.
// Same bytes and `source_bytes_hashed` total as the serial loop; rethrows a worker's exception.
std::vector<std::string> unit_input_digests(const Program& program, size_t workers,
                                            uint64_t* source_bytes_hashed = nullptr);

// Keyed digest of a build product (object or executable): keyed BLAKE3 of "crux-file-1\n" +
// `bytes`. The domain prefix keeps a product digest from ever equalling a manifest MAC or key.
Digest product_digest(const Digest& secret, std::string_view bytes);
// product_digest of a file streamed from disk, if it is a regular file (not through a link)
// holding at most `limit` bytes; its size is returned with it.
struct FileDigest {
    Digest digest{};
    uint64_t size = 0;
};
std::optional<FileDigest> file_product_digest(const Digest& secret,
                                              const std::filesystem::path& file, uint64_t limit);
// Verify the runtime bytes at their final or staging path before publishing a copied program.
bool matches_dev_runtime(const Digest& secret, const std::filesystem::path& file,
                         const FileDigest& expected);
// The record the manifest keeps for an executable: keyed BLAKE3 of "crux-exe-1\n", the link
// identity (linker, environment, runtime, options), the CGU keys in link order and the
// executable's bytes. Any change to how or from what it would be linked changes the record, so
// a stale executable is relinked even when every object is reused. `product` (optional) gets the
// executable's file_product_digest from the same read (P2 b1).
std::optional<Digest> executable_record(const Digest& secret, std::string_view link_identity,
                                        const std::vector<Digest>& keys,
                                        const std::filesystem::path& executable,
                                        FileDigest* product = nullptr);
// Constant-time equality (MAC and digest comparisons).
bool digest_equal(const Digest& a, const Digest& b);

// D40 manifest, one per slot:
//   "crux-cgu-manifest 4\n" "mac <hex64>\n" ("cgu <key hex64> <digest hex64> <size>\n")* "exe
//   <hex64>\n"
// MAC = keyed BLAKE3 of "crux-cgu-manifest-mac-1\n" + the bytes after the mac line. Hex is lower
// case, 64 digits; size is decimal without leading zeros, <= object_size_limit; at most
// manifest_entry_limit entries, keys distinct.
struct ManifestEntry {
    Digest key{}, digest{};
    uint64_t size = 0;
};
struct Manifest {
    std::vector<ManifestEntry> cgus;
    Digest executable{};
};
// Nothing when `manifest` holds more than manifest_entry_limit entries: parse_manifest would
// refuse what it wrote, so the caller skips the write (and says so).
std::optional<std::string> format_manifest(const Digest& secret, const Manifest& manifest);
// D60: how many entries a slot's manifest keeps for a build of `cgus` CGUs: 4 x cgus, at least
// 4096, at most manifest_retention_ceiling (a manifest then holds max(CGUs, retention)
// entries).
size_t manifest_retention(size_t cgus);
// The manifest a build writes: `current` (this build's CGUs, CGU order), then the entries of
// `previous` (most recent first) whose keys are not current, while the count stays within
// manifest_retention. Earlier entries let a reverted edit reuse its old objects; each is still
// verified against the store before reuse.
Manifest next_manifest(const std::vector<ManifestEntry>& current, const Digest& executable,
                       const Manifest* previous);
// The manifest `bytes` hold, or nothing when they are not exactly a manifest MAC'd under `secret`
// (size <= manifest_size_bound(max_entries), MAC checked in constant time before any parsing,
// grammar, <= max_entries entries, duplicate keys). Never throws on content.
std::optional<Manifest> parse_manifest(const Digest& secret, std::string_view bytes,
                                       size_t max_entries = manifest_entry_limit);
// parse_manifest of a regular file read with read_bounded(manifest_size_bound(max_entries)); a
// missing, oversized, non-regular or unreadable file is nothing. The driver passes
// manifest_read_entries(CGUs) (D61).
std::optional<Manifest> read_manifest(const Digest& secret, const std::filesystem::path& file,
                                      size_t max_entries);

// P1c 15 (D42): one filesystem fact the frontend's result depends on (import probes, negative
// lookups included; canonical paths), logged while loading and replayed by the no-op fast path.
struct InputProbe {
    enum Kind : char {
        Exists = 'e',
        Regular = 'r',
        Directory = 'd',
        Canonical = 'c',
        WeaklyCanonical = 'w',
        Equivalent = 'q', // path and other name the same file
        DirListing = 'l'  // sorted immediate entries + type tags digest of directory
    };
    Kind kind = Exists;
    // Paths as UTF-8 bytes (probe_path_bytes); `other` only for Equivalent.
    std::string path, other;
    // "1" / "0" for the predicates, the path's UTF-8 bytes for the canonical kinds, "!" when the
    // query failed.
    std::string result;
    bool operator==(const InputProbe&) const = default;
};
std::string probe_path_bytes(const std::filesystem::path& path);
// Deterministic digest of immediate directory entries + type tags ("!empty" when empty, "!" on
// error).
std::string directory_listing_probe(const std::filesystem::path& dir);
// The probe's result now (same encoding as InputProbe::result); never throws on the filesystem.
std::string evaluate_probe(const InputProbe& probe);

// D42 / D64 no-op input manifest, one per build request (source, explicit output, options):
//   "crux-input-manifest 1\n" "mac <hex64>\n" "context <hex64>\n" "output <field>\n"
//   "cgus <hex64> <count>\n" "exe <hex64>\n" ("file <hex64> <size> <field>\n")+
//   ("probe <kind> <field> <field> <field>\n")* "end\n"
// field = "<decimal length>:<bytes>" (any bytes, newlines included). MAC = keyed BLAKE3 of
// "crux-input-manifest-mac-1\n" + the bytes after the mac line, checked in constant time before
// anything is parsed. The whole file is bounded by `max_bytes` (input_manifest_size_bound).
struct InputFile {
    std::string path;
    uint64_t size = 0;
    Digest digest{}; // product_digest of the bytes read
    bool operator==(const InputFile&) const = default;
};
struct InputManifest {
    Digest context{};      // input_context: toolchain, environment, options, source plan
    std::string output;    // the executable the build wrote
    Digest cgu_manifest{}; // product_digest of the slot's CGU manifest bytes
    uint64_t cgu_count = 0;
    Digest executable{};            // product_digest of the executable
    std::vector<InputFile> files;   // every source read, the entry first
    std::vector<InputProbe> probes; // in the order the frontend made them
    bool operator==(const InputManifest&) const = default;
};
// D64: the input manifest read / write bound: the metadata limit (256 MiB; the test-only
// AGNI_INTERNAL_METADATA_LIMIT lowers it). A manifest grows with the program (one line per source
// and probe, ~3 probes per import), so a fixed small bound would end no-op builds for large
// programs; memory stays proportional to the file actually read (read_bounded), and the MAC is
// checked before any parsing. A program whose manifest would exceed it writes none.
size_t input_manifest_size_bound();
// Keyed digest of the build context fields (length-prefixed, "crux-input-context-1").
Digest input_context(const Digest& secret, const std::vector<std::string>& fields);
// Nothing when the text would exceed `max_bytes` (the caller removes the stale manifest).
std::optional<std::string> format_input_manifest(const Digest& secret,
                                                 const InputManifest& manifest, size_t max_bytes);
// The manifest `bytes` hold, or nothing (size, MAC, exact grammar). Never throws on content.
std::optional<InputManifest> parse_input_manifest(const Digest& secret, std::string_view bytes,
                                                  size_t max_bytes);
// parse_input_manifest of a regular file read with read_bounded(max_bytes); nothing on any failure.
std::optional<InputManifest>
read_input_manifest(const Digest& secret, const std::filesystem::path& file, size_t max_bytes);

// Phase 3A: persisted, MAC-verified stat-index (`<cache_root>/stat-index.v1`) for fast
// unchanged-file digest validation. Strictly bypassed under `--verify-incremental` or
// `AGNI_INTERNAL_NO_STAT_CACHE=1`, and guarded by a 2-second racily-clean window on both
// record and lookup.
constexpr size_t stat_index_entry_limit = 65536;
constexpr size_t stat_index_max_bytes = size_t{8} << 20;        // 8 MiB
constexpr int64_t stat_index_racily_clean_ns = 2'000'000'000LL; // 2 seconds

struct FileStatMeta {
    uint64_t dev = 0;        // Windows: VolumeSerialNumber; POSIX: st_dev
    uint64_t file_id_lo = 0; // Windows: 128-bit FileId low / 64-bit FileIndex; POSIX: st_ino
    uint64_t file_id_hi = 0; // Windows: 128-bit FileId high (0 when 64-bit); POSIX: 0
    uint64_t size = 0;
    int64_t mtime_ns = 0; // nanoseconds since Unix epoch (WriteTime / st_mtim)
    int64_t ctime_ns = 0; // nanoseconds since Unix epoch (ChangeTime / st_ctim)
    bool operator==(const FileStatMeta&) const = default;
};

struct StatIndexEntry {
    std::string path; // normalized UTF-8 path key
    FileStatMeta stat{};
    Digest blake3_digest{};  // raw unkeyed BLAKE3 of file bytes
    Digest product_digest{}; // keyed BLAKE3 of "crux-file-1\n" + file bytes
    bool operator==(const StatIndexEntry&) const = default;
};

// Returns true when stat caching must be bypassed (`--verify-incremental` or
// `AGNI_INTERNAL_NO_STAT_CACHE=1`).
bool stat_index_bypassed();

// Queries regular-file metadata (refusing symlinks, directories, and mount points).
std::optional<FileStatMeta> query_file_stat(const std::filesystem::path& file);

// Pure formatting and strict MAC-verified parsing for `stat-index.v1` (unit-tested).
std::optional<std::string> format_stat_index(const Digest& secret,
                                             const std::vector<StatIndexEntry>& entries,
                                             size_t max_bytes = stat_index_max_bytes);
std::optional<std::vector<StatIndexEntry>>
parse_stat_index(const Digest& secret, std::string_view bytes,
                 size_t max_bytes = stat_index_max_bytes);

class StatIndex {
  public:
    StatIndex(const Digest& secret, std::filesystem::path file, bool bypass = false);
    ~StatIndex() = default;
    StatIndex(const StatIndex&) = delete;
    StatIndex& operator=(const StatIndex&) = delete;

    [[nodiscard]] bool bypassed() const {
        return bypass_;
    }
    // Thread-safe keyed `product_digest` lookup with 2s racily-clean guard and BLAKE3 fallback.
    // Optional per-caller accumulator counts bytes fed to BLAKE3 once, even for a dual hash.
    std::optional<FileDigest> product_digest_of(const std::filesystem::path& file, uint64_t limit,
                                                bool* hit = nullptr, uint64_t* streamed = nullptr);
    // Stat-only cache lookup (read-only): returns a cached regular-file digest iff `!bypass_`,
    // current stat matches a recorded clean entry outside the 2-second racily-clean window.
    std::optional<FileDigest>
    cached_product_digest(const std::filesystem::path& file, uint64_t limit,
                          std::optional<FileStatMeta>* observed_stat = nullptr) const;
    // Records an already-verified file digest into the stat index after matching pre/post stats.
    void seed_if_clean(const std::filesystem::path& file,
                       const std::optional<FileStatMeta>& st_before, std::string_view bytes,
                       const Digest& product_digest);
    // Thread-safe raw unkeyed BLAKE3 hex lookup with 2s racily-clean guard and BLAKE3 fallback.
    std::optional<std::string> raw_fingerprint_of(const std::filesystem::path& file,
                                                  uint64_t limit = object_size_limit,
                                                  bool* hit = nullptr);
    // Atomically persists `<cache_root>/stat-index.v1` when dirty and not bypassed (best effort).
    void save() const;
    [[nodiscard]] size_t size() const;

  private:
    struct DualResult {
        uint64_t size = 0;
        Digest raw{};
        Digest product{};
    };
    std::optional<DualResult> resolve(const std::filesystem::path& file, uint64_t limit, bool* hit,
                                      uint64_t* streamed = nullptr);

    Digest secret_{};
    std::filesystem::path file_;
    bool bypass_ = false;
    mutable std::shared_mutex mu_;
    std::unordered_map<std::string, StatIndexEntry> entries_;
    bool dirty_ = false;
};

// One per CGU. Count attempted reads even if the candidate fails validation.
struct ObjectReads {
    uint64_t bytes_streamed = 0;
    bool digest_hit = false;
};

// The shared object store, `<cache root>/objects`. Names are key hex digits only.
class ObjectStore {
  public:
    ObjectStore(std::filesystem::path directory, const Digest& secret);
    [[nodiscard]] std::filesystem::path path(const Digest& key) const;
    // Whether the stored object for `key` is a regular file (not a link) of exactly `size` bytes
    // whose product_digest is `digest`. When `stat_index` is provided and not bypassed, unchanged
    // objects whose metadata (device, file ID, size, mtime, ctime) matches a persisted MAC'd entry
    // outside the 2-second racily-clean mtime window are validated via `stat_index` without
    // re-reading the file; `--verify-incremental` (unless
    // `AGNI_INTERNAL_VERIFY_WITH_FAST_CACHES=1`) and `AGNI_INTERNAL_NO_STAT_CACHE=1` bypass
    // `stat_index` and force a full streaming BLAKE3 re-hash.
    [[nodiscard]] bool get(const Digest& key, const Digest& digest, uint64_t size,
                           StatIndex* stat_index = nullptr, ObjectReads* reads = nullptr) const;
    // Stores the object staged at `staged` (same volume, a unique per-build name) for `key`. An
    // entry that already verifies (get) is kept and `staged` stays where it is; otherwise
    // `staged` is renamed over the name (a damaged or planted entry is replaced, never written
    // through). Best effort: a failed rename (another process holds the name open on Windows)
    // leaves `staged` in place. Returns where the object now is, for the link.
    std::filesystem::path put(const Digest& key, const std::filesystem::path& staged,
                              const Digest& digest, uint64_t size) const;

  private:
    std::filesystem::path directory_;
    Digest secret_;
};

// L4.2b (D3.3): Bounded, MAC-authenticated partition & instance placement memoization, keyed
// per build by target/opt/strategy configuration plus ordered per-unit placement digests
// (masked declaration/template/non-plain context + canonical unit effect multiset).
constexpr size_t partition_memo_max_bytes = size_t{64} << 20;
constexpr size_t partition_memo_unit_limit = size_t{1} << 20;
constexpr size_t partition_memo_cgu_limit = size_t{1} << 20;
constexpr size_t partition_memo_instance_limit = size_t{1} << 20;
constexpr size_t partition_memo_fn_limit = size_t{1} << 22;

size_t partition_memo_size_bound(size_t units);
bool partition_memo_enabled();
std::optional<std::filesystem::path> partition_memo_directory();

struct MemoFnRef {
    uint32_t unit = 0;
    std::string link_name;
    bool operator==(const MemoFnRef&) const = default;
};

struct MemoInstanceSpec {
    uint32_t unit = 0;
    bool is_async_poll = false;
    std::string template_link_name;
    std::string link_name;
    std::vector<std::string> encoded_args;
    std::vector<std::string> layout_types;
    bool operator==(const MemoInstanceSpec&) const = default;
};

struct MemoCguSpec {
    uint32_t unit = 0;
    uint32_t bucket = 0;
    uint32_t buckets = 1;
    bool entry = false;
    bool whole_program = false;
    bool statics = false;
    bool instances = false;
    bool std_instances = false;
    std::vector<MemoFnRef> non_generic_fns;
    std::vector<uint32_t> placed_instances;
    std::vector<uint32_t> providers;
    std::vector<MemoFnRef> generic_providers;
    std::vector<std::string> layout_types;
    bool operator==(const MemoCguSpec&) const = default;
};

struct PartitionMemo {
    Digest slot_key{};
    Digest program_digest{};
    bool instances_owned = false;
    bool cross_unit_inline = false;
    bool reachability_pruned = false;
    uint64_t instances_placed = 0;
    std::vector<Digest> unit_inputs;
    std::vector<Digest> unit_placements;
    std::vector<std::string> exported_fns;
    std::vector<MemoFnRef> reached_extern_functions;
    std::vector<MemoFnRef> reached_extern_globals;
    std::vector<MemoFnRef> const_for_fns;
    std::vector<MemoInstanceSpec> instances;
    std::vector<MemoCguSpec> cgus;
    bool operator==(const PartitionMemo&) const = default;
};

struct PartitionMemoKeyInfo {
    Digest slot_key{};
    Digest program_digest{};
    std::vector<Digest> unit_inputs;
    std::vector<Digest> unit_placements;
};

std::string encode_memo_type(const Program& program, const Type& type);
std::optional<Type> decode_memo_type(const Program& program, std::string_view encoded);

Digest compute_partition_slot_key(const Digest& secret, const Program& program, int opt_level,
                                  const ReachabilityOptions& reach_opts);

PartitionMemoKeyInfo compute_partition_memo_key(const Digest& secret, const Program& program,
                                                int opt_level,
                                                const ReachabilityOptions& reach_opts,
                                                const SummaryReachMap* summary_reach,
                                                const PartitionMemo* candidate = nullptr);

std::optional<std::string> format_partition_memo(const Digest& secret, const PartitionMemo& memo);
std::optional<PartitionMemo> parse_partition_memo(const Digest& secret, std::string_view bytes,
                                                  size_t max_bytes = partition_memo_max_bytes);
std::optional<PartitionMemo>
read_partition_memo(const Digest& secret, const std::filesystem::path& file, size_t max_bytes);
bool write_partition_memo(const Digest& secret, const std::filesystem::path& dir,
                          const PartitionMemo& memo);

// --- L4.3 Instance Verdict Cache ---

constexpr size_t instance_verdict_max_bytes = size_t{64} << 20;
constexpr size_t instance_verdict_entry_limit = size_t{1} << 20;
constexpr size_t instance_verdict_dep_limit = size_t{1} << 16;

size_t instance_verdict_size_bound(size_t entries);
bool instance_verdict_cache_enabled();
std::optional<std::filesystem::path> instance_verdict_cache_directory();

enum class VerdictInvalidationReason : uint8_t {
    None = 0,
    Template,
    Substitution,
    Layout,
    ImplIdentity,
    ConstArg,
    ReceiverResult,
    Dependency,
};

struct InstanceVerdictKeyInputs {
    std::string instance_id;
    Digest slot_digest{};
    Digest template_digest{};
    Digest substitution_digest{};
    Digest layout_digest{};
    Digest impl_digest{};
    Digest const_digest{};
    Digest receiver_result_digest{};
    std::vector<Digest> dep_keys;

    Digest combined_key(const Digest& secret) const;
};

struct InstanceVerdictEntry {
    std::string instance_id;
    Digest verdict_key{};
    Digest template_digest{};
    Digest substitution_digest{};
    Digest layout_digest{};
    Digest impl_digest{};
    Digest const_digest{};
    Digest receiver_result_digest{};
    bool passed = true;
    bool is_async = false;
    std::vector<Digest> dep_keys;
    bool operator==(const InstanceVerdictEntry&) const = default;
};

struct InstanceVerdictCache {
    Digest slot_key{};
    std::vector<InstanceVerdictEntry> entries;
    bool operator==(const InstanceVerdictCache&) const = default;
};

struct InstanceVerdictStats {
    uint64_t total_instances = 0;
    uint64_t new_count = 0;
    uint64_t reused_count = 0;
    uint64_t invalidated_count = 0;
    uint64_t inv_template = 0;
    uint64_t inv_substitution = 0;
    uint64_t inv_layout = 0;
    uint64_t inv_impl = 0;
    uint64_t inv_const = 0;
    uint64_t inv_receiver_result = 0;
    uint64_t inv_dependency = 0;
    bool cache_loaded = false;
    bool tamper_fallback = false;
    bool written = false;
};

Digest compute_instance_verdict_slot_key(const Digest& secret, const Program& program,
                                         bool whole_program, bool cross_unit_inline,
                                         bool recheck_borrows);

std::optional<std::string> format_instance_verdict_cache(const Digest& secret,
                                                         const InstanceVerdictCache& cache);
std::optional<InstanceVerdictCache>
parse_instance_verdict_cache(const Digest& secret, std::string_view bytes,
                             size_t max_bytes = instance_verdict_max_bytes);
std::optional<InstanceVerdictCache> read_instance_verdict_cache(const Digest& secret,
                                                                const std::filesystem::path& file,
                                                                size_t max_bytes);
bool write_instance_verdict_cache(const Digest& secret, const std::filesystem::path& dir,
                                  const InstanceVerdictCache& cache);

// L4.4 (D3.3, docs/architecture/l4-3-l4-4-l4-9-incremental.md): 4-part split surface hash
// (`decl`, `layout`, `borrow_export`, `inline`) and per-dependency consumed bitmask + replacement
// sensitivity so importers invalidate only when a consumed facet or replace bit changes.
enum class SurfaceFacet : uint8_t {
    None = 0,
    Decl = 1u << 0,
    Layout = 1u << 1,
    BorrowExport = 1u << 2,
    Inline = 1u << 3,
    All = Decl | Layout | BorrowExport | Inline,
};
constexpr uint8_t surface_facet_mask(SurfaceFacet f) {
    return static_cast<uint8_t>(f);
}
constexpr bool valid_surface_mask(uint8_t mask) {
    return mask != 0 && (mask & ~surface_facet_mask(SurfaceFacet::All)) == 0;
}

struct SplitSurfaceHash {
    Digest decl{};
    Digest layout{};
    Digest borrow_export{};
    Digest inline_body{};
    bool operator==(const SplitSurfaceHash&) const = default;
};

struct SurfaceDependency {
    Digest unit_key{};
    uint8_t consumed_mask = 0; // non-zero subset of SurfaceFacet::All (1..15)
    bool replace_bit = false;  // preserves Function::replacement_calls sensitivity on borrow edits
    SplitSurfaceHash surface{};
    bool operator==(const SurfaceDependency&) const = default;
};

constexpr size_t surface_dep_entry_limit = size_t{1} << 20;
constexpr size_t surface_dep_max_bytes = size_t{64} << 20;
size_t surface_dep_size_bound(size_t entries);

struct SurfaceDepManifest {
    Digest slot_key{};
    std::vector<SurfaceDependency> deps;
    bool operator==(const SurfaceDepManifest&) const = default;
};

SplitSurfaceHash compute_split_surface_hash(std::string_view decl_text,
                                            std::string_view layout_text,
                                            std::string_view borrow_text,
                                            std::string_view inline_text);
uint8_t split_surface_changed_mask(const SplitSurfaceHash& prev, const SplitSurfaceHash& next);
bool surface_dependency_matches(const SurfaceDependency& recorded, const SplitSurfaceHash& upstream,
                                bool current_replace_bit);
Digest consumed_surface_digest(const Digest& secret, const Digest& unit_key, uint8_t consumed_mask,
                               bool replace_bit, const SplitSurfaceHash& upstream);
Digest combine_consumed_surface_key(const Digest& secret,
                                    const std::vector<SurfaceDependency>& deps);

std::optional<std::string> format_surface_deps(const Digest& secret,
                                               const SurfaceDepManifest& manifest);
std::optional<SurfaceDepManifest> parse_surface_deps(const Digest& secret, std::string_view bytes,
                                                     size_t max_bytes = surface_dep_max_bytes);
std::optional<SurfaceDepManifest>
read_surface_deps(const Digest& secret, const std::filesystem::path& file, size_t max_bytes);
bool write_surface_deps(const Digest& secret, const std::filesystem::path& dir,
                        const SurfaceDepManifest& manifest);

// L4.9 (docs/architecture/l4-3-l4-4-l4-9-incremental.md): upstream dependency surface record for
// per-package checked snapshots (`.cxpkgmod`), consuming ONLY the facets in `consumed_mask`.
struct PackageSnapshotDep {
    std::string package_id;
    Digest surface_key{};
    uint8_t consumed_mask = 0; // non-zero subset of SurfaceFacet::All (1..15)
    bool replace_bit = false;
    SplitSurfaceHash surface{};
    bool operator==(const PackageSnapshotDep&) const = default;
};

Digest package_surface_context_digest(const Digest& secret, std::string_view summary_context,
                                      std::string_view package_id,
                                      const std::filesystem::path& package_root,
                                      const std::vector<PackageSnapshotDep>& upstream_deps);
bool package_snapshot_deps_match(
    const std::vector<PackageSnapshotDep>& recorded,
    const std::unordered_map<std::string, std::pair<SplitSurfaceHash, bool>>& upstream_states);
bool write_regular_cache_file(const std::filesystem::path& dir, std::string_view name,
                              std::string_view label, std::string_view bytes);
std::optional<std::string> read_regular_cache_file(const std::filesystem::path& file,
                                                   std::string_view label, size_t max_bytes);
} // namespace crux
