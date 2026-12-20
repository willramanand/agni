#include "cache/snapshot/package_store.h"
#include "cache/snapshot/package_surface.h"
#include "cache/snapshot/snapshot_store.h"
#include "cache/snapshot/pointer_lookup.h"
#include "cache/snapshot/model_reader.h"
#include "cache/snapshot/model_writer.h"
#include "cache/snapshot/references.h"
#include "cache/snapshot/binary.h"
#include "cache/snapshot/format.h"
#include "cache/snapshot/program_tables.h"

#include "base/digest.h"
#include "base/string_hash.h"
#include "capability_graph.hpp"
#include "config.hpp"
#include "daemon.hpp"
#include "daemon_cache.hpp"
#include "hash.hpp"
#include "language/capabilities.h"
#include "language/lang_items.h"
#include "model/annotation.h"
#include "model/arena.h"
#include "model/ast.h"
#include "model/body_checks.h"
#include "model/declarations.h"
#include "model/function.h"
#include "model/generic_param.h"
#include "model/module.h"
#include "model/program.h"
#include "model/storage_layout.h"
#include "model/store_plan.h"
#include "model/surface_hash.h"
#include "model/traits.h"
#include "model/type.h"
#include "model/type_name.h"
#include "model/unit.h"
#include "model/wide_constant.h"
#include "platform/environment.h"
#include "platform/file_stat.h"
#include "platform/files.h"
#include "sema/substitution.h"
#include "source/package_spelling.h"
#include "source/shipped_std.h"
#include "source/source_file.h"
#include "source/source_limits.h"
#include "source/span.h"
#include "target.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace crux {
namespace fs = std::filesystem;

using snapshot_internal::AstReader;
using snapshot_internal::AstWriter;
using snapshot_internal::PtrLookup;
using snapshot_internal::normalize_display_dots;
using snapshot_internal::resolve_unit_fn;

using snapshot_internal::BinReader;
using snapshot_internal::BinWriter;
using snapshot_internal::ProgramTablesBlob;
using snapshot_internal::RawProgramEntry;
using snapshot_internal::all_reqs_live;
using snapshot_internal::append_u32_le;
using snapshot_internal::decode_program_tables;
using snapshot_internal::encode_program_tables;
using snapshot_internal::max_vec_items;
using snapshot_internal::merge_raw_entries;
using snapshot_internal::read_u32_le_raw;

namespace {

constexpr std::string_view snapshot_mac_domain = "crux-std-cxmod-mac-1\n";
constexpr std::string_view snapshot_ctx_domain = "crux-std-cxmod-ctx-1\n";
constexpr std::string_view snapshot_manifest_domain = "crux-std-cxmod-manifest-1\n";
constexpr std::string_view pkg_snapshot_mac_domain = "crux-pkg-cxpkgmod-mac-1\n";
constexpr std::string_view pkg_snapshot_ctx_domain = "crux-pkg-cxpkgmod-ctx-1\n";

bool ascii_iequals(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) {
        return false;
    }
    for (size_t i = 0; i < a.size(); ++i) {
        const auto ca = static_cast<unsigned char>(a[i]);
        const auto cb = static_cast<unsigned char>(b[i]);
        const auto la = (ca >= 'A' && ca <= 'Z') ? static_cast<unsigned char>(ca - 'A' + 'a') : ca;
        const auto lb = (cb >= 'A' && cb <= 'Z') ? static_cast<unsigned char>(cb - 'A' + 'a') : cb;
        if (la != lb) {
            return false;
        }
    }
    return true;
}

Digest compute_snapshot_mac(const Digest& secret, std::string_view header16,
                            std::string_view payload) {
    Hasher h(secret);
    h.update(snapshot_mac_domain).update(header16).update(payload);
    return h.digest();
}

bool is_builtin_nominal(std::string_view name) {
    if (name == "void" || name == "bool" || name == "char" || name == "never") {
        return true;
    }
    if (Type{std::string(name)}.bits() != 0) {
        return true;
    }
    if (name.starts_with("Simd<")) {
        return true;
    }
    return false;
}

// Extracts every `shipped_std` module referenced by `type` (returns false if it references any
// non-std nominal or interface type!).
bool collect_type_std_modules(
    const Type& t, const Program& program, const PtrLookup& ptrs,
    const std::unordered_set<std::string>& pure_nominals,
    const std::unordered_map<std::string, std::set<std::string>>& instance_deps,
    std::set<std::string>& out_mods) {
    if (t.form == Type::Parameter) {
        // A checked parameter may have come from a non-root user module. Its scope is
        // persisted both on the leaf and in instance names, so only ship std binders.
        if (!t.parameter_scope.empty()) {
            const auto& scope = t.parameter_scope.str();
            const auto split = scope.rfind(':');
            if (split == std::string::npos) {
                return false;
            }
            auto origin = scope.substr(0, split);
            if (!ptrs.knows_module(origin)) {
                return false;
            }
            out_mods.insert(std::move(origin));
        }
        return true;
    }
    if (t.form == Type::Named) {
        const std::string& n = t.name.str();
        // A checked const generic argument (e.g. the 8 in SmallList<T, 8>) is
        // encoded as a named type but contributes no module dependency.
        if (const_argument(t) || is_builtin_nominal(n)) {
            if (t.element && !collect_type_std_modules(*t.element, program, ptrs, pure_nominals,
                                                       instance_deps, out_mods)) {
                return false;
            }
            return true;
        }
        if (const auto it = ptrs.nominal_to_mod.find(n); it != ptrs.nominal_to_mod.end()) {
            out_mods.insert(it->second);
            return true;
        }
        if (pure_nominals.contains(n)) {
            if (const auto dit = instance_deps.find(n); dit != instance_deps.end()) {
                out_mods.insert(dit->second.begin(), dit->second.end());
            }
            return true;
        }
        return false;
    }
    if (t.form == Type::Interface) {
        if (t.params) {
            for (const auto& p : *t.params) {
                if (!collect_type_std_modules(p, program, ptrs, pure_nominals, instance_deps,
                                              out_mods)) {
                    return false;
                }
            }
            if (t.element && !collect_type_std_modules(*t.element, program, ptrs, pure_nominals,
                                                       instance_deps, out_mods)) {
                return false;
            }
            return true;
        }
        const std::string& n = t.name.str();
        const auto dot = n.rfind('.');
        if (dot != std::string::npos) {
            const std::string mod = n.substr(0, dot);
            if (ptrs.knows_module(mod)) {
                out_mods.insert(mod);
                return true;
            }
        }
        return false;
    }
    if (t.element && !collect_type_std_modules(*t.element, program, ptrs, pure_nominals,
                                               instance_deps, out_mods)) {
        return false;
    }
    if (t.error && !collect_type_std_modules(*t.error, program, ptrs, pure_nominals, instance_deps,
                                             out_mods)) {
        return false;
    }
    if (t.params) {
        for (const auto& p : *t.params) {
            if (!collect_type_std_modules(p, program, ptrs, pure_nominals, instance_deps,
                                          out_mods)) {
                return false;
            }
        }
    }
    return true;
}

std::string_view trim_ascii_ws(std::string_view s) {
    while (!s.empty() &&
           (s.front() == ' ' || s.front() == '\t' || s.front() == '\n' || s.front() == '\r')) {
        s.remove_prefix(1);
    }
    while (!s.empty() &&
           (s.back() == ' ' || s.back() == '\t' || s.back() == '\n' || s.back() == '\r')) {
        s.remove_suffix(1);
    }
    return s;
}

std::vector<std::string_view> split_top_level_args(std::string_view s) {
    std::vector<std::string_view> parts;
    size_t depth = 0;
    size_t start = 0;
    for (size_t i = 0; i < s.size(); ++i) {
        const char c = s[i];
        if (c == '<' || c == '(' || c == '[') {
            ++depth;
        } else if ((c == '>' || c == ')' || c == ']') && depth > 0) {
            --depth;
        } else if (c == ',' && depth == 0) {
            parts.push_back(trim_ascii_ws(s.substr(start, i - start)));
            start = i + 1;
        }
    }
    if (start <= s.size()) {
        const auto tail = trim_ascii_ws(s.substr(start));
        if (!tail.empty()) {
            parts.push_back(tail);
        }
    }
    return parts;
}

bool is_const_literal_arg(std::string_view s) {
    if (s.empty()) {
        return false;
    }
    if (s == "true" || s == "false") {
        return true;
    }
    size_t i = (s[0] == '-' || s[0] == '+') ? 1 : 0;
    if (i >= s.size()) {
        return false;
    }
    for (; i < s.size(); ++i) {
        if (s[i] < '0' || s[i] > '9') {
            return false;
        }
    }
    return true;
}

bool is_simple_ident(std::string_view s) {
    if (s.empty()) {
        return false;
    }
    const unsigned char c0 = static_cast<unsigned char>(s[0]);
    if (!((c0 >= 'A' && c0 <= 'Z') || (c0 >= 'a' && c0 <= 'z') || c0 == '_')) {
        return false;
    }
    for (size_t i = 1; i < s.size(); ++i) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
              c == '_')) {
            return false;
        }
    }
    return true;
}

bool collect_target_key_std_modules(
    const std::string& raw_target, const PtrLookup& ptrs,
    const std::unordered_set<std::string>& pure_nominals,
    const std::unordered_map<std::string, std::set<std::string>>& instance_deps,
    std::set<std::string>& out_mods, size_t depth = 0, bool allow_type_param = false) {
    if (depth > 64) {
        return false;
    }
    const std::string_view tv = trim_ascii_ws(raw_target);
    if (tv.empty()) {
        return false;
    }
    const std::string target = normalize_display_dots(tv);
    if (const auto it = ptrs.nominal_to_mod.find(target); it != ptrs.nominal_to_mod.end()) {
        out_mods.insert(it->second);
        return true;
    }
    if (pure_nominals.contains(target)) {
        if (const auto dit = instance_deps.find(target); dit != instance_deps.end()) {
            out_mods.insert(dit->second.begin(), dit->second.end());
        }
        return true;
    }
    if (is_builtin_nominal(target) || target == "Slice" || target == "SliceMut" ||
        target == "Option" || target == "Result" || target == "void" || target == "never" ||
        target == "Self" || is_const_literal_arg(tv)) {
        return true;
    }
    // Strip reference / ownership / pointer / const prefixes recursively.
    for (const std::string_view prefix :
         {"&mut ", "&", "own ", "const ", "*mut ", "*const ", "*"}) {
        if (tv.starts_with(prefix)) {
            return collect_target_key_std_modules(std::string(tv.substr(prefix.size())), ptrs,
                                                  pure_nominals, instance_deps, out_mods, depth + 1,
                                                  allow_type_param);
        }
    }
    // Optional suffix `T?`
    if (tv.size() > 1 && tv.back() == '?') {
        return collect_target_key_std_modules(std::string(tv.substr(0, tv.size() - 1)), ptrs,
                                              pure_nominals, instance_deps, out_mods, depth + 1,
                                              allow_type_param);
    }
    // Array suffix `T[N]`
    if (tv.size() > 2 && tv.back() == ']') {
        size_t d = 0;
        for (size_t i = tv.size(); i-- > 0;) {
            if (tv[i] == ']') {
                ++d;
            } else if (tv[i] == '[') {
                --d;
                if (d == 0) {
                    return collect_target_key_std_modules(std::string(tv.substr(0, i)), ptrs,
                                                          pure_nominals, instance_deps, out_mods,
                                                          depth + 1, allow_type_param);
                }
            }
        }
    }
    // Tuple `(A, B, ...)`
    if (tv.size() >= 2 && tv.front() == '(' && tv.back() == ')') {
        const auto elems = split_top_level_args(tv.substr(1, tv.size() - 2));
        for (const auto e : elems) {
            if (!collect_target_key_std_modules(std::string(e), ptrs, pure_nominals, instance_deps,
                                                out_mods, depth + 1, allow_type_param)) {
                return false;
            }
        }
        return true;
    }
    // Composite generic / wrapper `Base<Arg1, Arg2, ...>` (e.g. `Slice<T>`, `SliceMut<T>`,
    // `Option<T>`, `Result<T, E>`, `std.collection.ArrayList<T>`)
    if (tv.back() == '>') {
        size_t d = 0;
        size_t lt = std::string_view::npos;
        for (size_t i = tv.size(); i-- > 0;) {
            if (tv[i] == '>') {
                ++d;
            } else if (tv[i] == '<') {
                --d;
                if (d == 0) {
                    lt = i;
                    break;
                }
            }
        }
        if (lt != std::string_view::npos && lt > 0) {
            const std::string base(trim_ascii_ws(tv.substr(0, lt)));
            if (!collect_target_key_std_modules(base, ptrs, pure_nominals, instance_deps, out_mods,
                                                depth + 1, allow_type_param)) {
                return false;
            }
            const auto args = split_top_level_args(tv.substr(lt + 1, tv.size() - lt - 2));
            for (const auto a : args) {
                if (!collect_target_key_std_modules(std::string(a), ptrs, pure_nominals,
                                                    instance_deps, out_mods, depth + 1,
                                                    allow_type_param)) {
                    return false;
                }
            }
            return true;
        }
    }
    if (allow_type_param && is_simple_ident(tv)) {
        return true;
    }
    return false;
}

bool collect_args_text_std_modules(
    std::string_view args_text, const PtrLookup& ptrs,
    const std::unordered_set<std::string>& pure_nominals,
    const std::unordered_map<std::string, std::set<std::string>>& instance_deps,
    std::set<std::string>& out_mods) {
    const auto trimmed = trim_ascii_ws(args_text);
    if (trimmed.empty()) {
        return true;
    }
    for (const auto arg : split_top_level_args(trimmed)) {
        if (!collect_target_key_std_modules(std::string(arg), ptrs, pure_nominals, instance_deps,
                                            out_mods, 0, true)) {
            return false;
        }
    }
    return true;
}

std::vector<std::string> to_sorted_vec(const std::set<std::string>& s) {
    return {s.begin(), s.end()};
}

bool valid_export_token(std::string_view s) {
    if (s.empty() || s.size() > 4096) {
        return false;
    }
    return s.find('\0') == std::string_view::npos && s.find('\x1f') == std::string_view::npos;
}

bool valid_export_rel_path(std::string_view p) {
    if (!valid_export_token(p) || p.front() == '/' || p.find('\\') != std::string_view::npos ||
        p.find(':') != std::string_view::npos) {
        return false;
    }
    size_t start = 0;
    while (start <= p.size()) {
        const size_t slash = p.find('/', start);
        const std::string_view comp =
            slash == std::string_view::npos ? p.substr(start) : p.substr(start, slash - start);
        if (comp.empty() || comp == "." || comp == "..") {
            return false;
        }
        if (slash == std::string_view::npos) {
            break;
        }
        start = slash + 1;
    }
    return true;
}

void write_source_stamp(BinWriter& w, const auto& file) {
    w.raw_str(file.rel_path);
    if constexpr (requires { file.runtime_path; }) {
        w.raw_str(file.runtime_path);
    }
    w.bytes(file.source_blake3.data(), hash_size);
    w.u64(file.stat.dev);
    w.u64(file.stat.file_id_lo);
    w.u64(file.stat.file_id_hi);
    w.u64(file.stat.size);
    w.i64(file.stat.mtime_ns);
    w.i64(file.stat.ctime_ns);
    w.i64(file.stored_at_ns);
}

bool read_source_stamp(BinReader& r, auto& file) {
    file.rel_path = r.raw_str();
    if constexpr (requires { file.runtime_path; }) {
        file.runtime_path = r.raw_str();
    }
    if (r.failed || !valid_export_rel_path(file.rel_path) ||
        !r.read_bytes(file.source_blake3.data(), hash_size)) {
        return false;
    }
    file.stat.dev = r.u64();
    file.stat.file_id_lo = r.u64();
    file.stat.file_id_hi = r.u64();
    file.stat.size = r.u64();
    file.stat.mtime_ns = r.i64();
    file.stat.ctime_ns = r.i64();
    file.stored_at_ns = r.i64();
    return !r.failed;
}

std::string make_export_key(std::string_view from_module, std::string_view symbol_name) {
    std::string key;
    key.reserve(from_module.size() + 1 + symbol_name.size());
    key.append(from_module);
    key.push_back('\x1f');
    key.append(symbol_name);
    return key;
}

Digest compute_manifest_digest(const std::vector<StdSnapshotUnitIndex>& units,
                               const std::vector<StdSnapshotExportRoute>& routes) {
    Hasher h;
    h.update(snapshot_manifest_domain);
    for (const auto& u : units) {
        h.update(std::to_string(u.rel_path.size())).update(":").update(u.rel_path).update(":");
        h.update(u.source_blake3.data(), u.source_blake3.size()).update("\n");
    }
    h.update("routes:").update(std::to_string(routes.size())).update("\n");
    for (const auto& route : routes) {
        h.update(std::to_string(route.from_module.size()))
            .update(":")
            .update(route.from_module)
            .update(":")
            .update(std::to_string(route.symbol_name.size()))
            .update(":")
            .update(route.symbol_name)
            .update("->")
            .update(route.target_module)
            .update(":")
            .update(route.target_symbol)
            .update(":")
            .update(std::to_string(route.hops.size()))
            .update("\n");
        for (const auto& hop : route.hops) {
            h.update(hop.rel_path).update(":");
            h.update(hop.source_blake3.data(), hop.source_blake3.size()).update("\n");
        }
    }
    return h.digest();
}

} // namespace

// ============================================================================
// Public API
// ============================================================================

bool std_snapshot_enabled() {
    if (const auto val = AgniEnv("STD_SNAPSHOT")) {
        if (ascii_iequals(*val, "off") || *val == "0" || ascii_iequals(*val, "false")) {
            return false;
        }
    }
    return true;
}

int64_t std_snapshot_now_ns() {
    const auto now = std::chrono::system_clock::now().time_since_epoch();
    return std::chrono::duration_cast<std::chrono::nanoseconds>(now).count();
}

namespace {
bool snapshot_stat_is_clean(const FileStatMeta& st, int64_t now_ns) {
    if (st.file_id_lo == 0 && st.file_id_hi == 0) {
        return false;
    }
    const int64_t newest_ns = std::max(st.mtime_ns, st.ctime_ns);
    if (st.mtime_ns <= 0 || newest_ns <= 0 || newest_ns > now_ns) {
        return false;
    }
    return (now_ns - newest_ns) >= stat_index_racily_clean_ns;
}
} // namespace

Digest std_snapshot_context_digest(std::string_view std_summary_context, const fs::path& std_root) {
    Hasher h;
    h.update(snapshot_ctx_domain);
    h.update(std::to_string(std_snapshot_version)).update("\n");
    h.update(std::to_string(std_summary_context.size()))
        .update(":")
        .update(std_summary_context)
        .update("\n");
    const std::string root_str = std_root.generic_string();
    h.update(std::to_string(root_str.size())).update(":").update(root_str).update("\n");
    if (strict_capability_promises_enabled()) {
        h.update("strict_cap_promises=1\n");
    }
    return h.digest();
}

bool StdSnapshot::decode_unit(size_t snap_idx, const fs::path& canonical_path, Source& out_source,
                              Module& out_module, std::vector<Span>& out_inactive_spans,
                              StdSnapshotUnitFixups& out_fixups) const {
    if (snap_idx >= units.size()) {
        return false;
    }
    const auto& u = units[snap_idx];
    const std::string_view raw = raw_view();
    if (static_cast<size_t>(u.source_offset) + u.source_size > raw.size() ||
        static_cast<size_t>(u.blob_offset) + u.blob_size > raw.size()) {
        return false;
    }
    out_source.path = canonical_path.string();
    out_source.text.assign(raw.data() + u.source_offset, u.source_size);
    out_source.index_lines();

    BinReader reader(raw.data() + u.blob_offset, u.blob_size);
    if (!reader.read_string_table()) {
        return false;
    }
    out_fixups = {};
    out_inactive_spans.clear();
    out_module = Module{};
    auto arena = ensure_arena(out_module);
    {
        AstArenaScope scope(arena.get());
        AstReader ar{reader, &out_fixups, nullptr, nullptr};
        ar.read_unit_blob(out_module, out_inactive_spans);
    }
    if (reader.failed || reader.remaining() != 0) {
        return false;
    }
    // Rebuild constant_index and alias_index for O(1) lookup by user units.
    out_module.constant_index = std::make_unique<StringUnorderedMap<size_t>>();
    out_module.alias_index = std::make_unique<StringUnorderedMap<size_t>>();
    out_module.constant_index->reserve(out_module.constants.size());
    out_module.alias_index->reserve(out_module.aliases.size());
    for (size_t i = 0; i < out_module.constants.size(); ++i) {
        (*out_module.constant_index)[out_module.constants[i].name] = i;
    }
    for (size_t i = 0; i < out_module.aliases.size(); ++i) {
        (*out_module.alias_index)[out_module.aliases[i].name] = i;
    }
    return true;
}

std::optional<StdSnapshot> parse_std_snapshot(const Digest& secret,
                                              const Digest& expected_context_digest,
                                              std::string bytes, size_t max_bytes) {
    if (bytes.size() < std_snapshot_header_bytes || bytes.size() > max_bytes) {
        return std::nullopt;
    }
    if (std::memcmp(bytes.data(), std_snapshot_magic, sizeof(std_snapshot_magic)) != 0) {
        return std::nullopt;
    }
    const uint32_t version = read_u32_le_raw(bytes.data() + 8);
    const uint32_t flags = read_u32_le_raw(bytes.data() + 12);
    if (version != std_snapshot_version || flags != 0) {
        return std::nullopt;
    }
    Digest recorded_mac{};
    std::memcpy(recorded_mac.data(), bytes.data() + 16, hash_size);
    const std::string_view header16(bytes.data(), 16);
    const std::string_view payload(bytes.data() + std_snapshot_header_bytes,
                                   bytes.size() - std_snapshot_header_bytes);
    // Authenticate entire header + payload in constant time BEFORE parsing any payload byte!
    const Digest computed_mac = compute_snapshot_mac(secret, header16, payload);
    if (!digest_equal(recorded_mac, computed_mac)) {
        return std::nullopt;
    }

    if (daemon_is_server_process()) {
        if (auto cached = daemon_lookup_std_snapshot(secret, expected_context_digest, computed_mac,
                                                     bytes.size())) {
            return cached;
        }
    }

    BinReader r(payload.data(), payload.size());
    StdSnapshot snap;
    if (!r.read_bytes(snap.context_digest.data(), hash_size) ||
        !r.read_bytes(snap.manifest_digest.data(), hash_size)) {
        return std::nullopt;
    }
    if (!digest_equal(snap.context_digest, expected_context_digest)) {
        return std::nullopt;
    }
    snap.prog_offset = r.u32();
    snap.prog_size = r.u32();
    const size_t unit_count = r.count(std_snapshot_max_units, 32);
    if (r.failed || static_cast<uint64_t>(snap.prog_offset) + snap.prog_size > bytes.size() ||
        snap.prog_offset < std_snapshot_header_bytes) {
        return std::nullopt;
    }
    snap.units.resize(unit_count);
    snap.by_rel_path.reserve(unit_count);
    snap.by_module_name.reserve(unit_count);
    for (size_t i = 0; i < unit_count; ++i) {
        auto& u = snap.units[i];
        u.module_name = r.raw_str();
        if (!read_source_stamp(r, u)) {
            return std::nullopt;
        }
        const size_t dep_n = r.count(std_snapshot_max_units, 1);
        if (r.failed) {
            return std::nullopt;
        }
        u.dep_modules.resize(dep_n);
        for (size_t j = 0; j < dep_n; ++j) {
            u.dep_modules[j] = r.raw_str();
        }
        u.source_offset = r.u32();
        u.source_size = r.u32();
        u.blob_offset = r.u32();
        u.blob_size = r.u32();
        if (r.failed || u.module_name.empty() || u.source_offset < std_snapshot_header_bytes ||
            u.blob_offset < std_snapshot_header_bytes ||
            static_cast<uint64_t>(u.source_offset) + u.source_size > bytes.size() ||
            static_cast<uint64_t>(u.blob_offset) + u.blob_size > bytes.size()) {
            return std::nullopt;
        }
        if (i > 0 && !(snap.units[i - 1].module_name < u.module_name)) {
            return std::nullopt;
        }
        if (!snap.by_rel_path.emplace(u.rel_path, i).second ||
            !snap.by_module_name.emplace(u.module_name, i).second) {
            return std::nullopt;
        }
    }
    const size_t route_count = r.count(std_snapshot_max_export_routes, 16);
    if (r.failed) {
        return std::nullopt;
    }
    snap.export_routes.resize(route_count);
    snap.by_export_key.reserve(route_count);
    for (size_t i = 0; i < route_count; ++i) {
        auto& route = snap.export_routes[i];
        route.from_module = r.raw_str();
        route.symbol_name = r.raw_str();
        route.target_module = r.raw_str();
        route.target_symbol = r.raw_str();
        if (r.failed || !valid_export_token(route.from_module) ||
            !valid_export_token(route.symbol_name) || !valid_export_token(route.target_module) ||
            !valid_export_token(route.target_symbol) ||
            !snap.by_module_name.contains(route.target_module)) {
            return std::nullopt;
        }
        const size_t hop_n = r.count(std_snapshot_max_export_hops, 48);
        if (r.failed || hop_n == 0) {
            return std::nullopt;
        }
        route.hops.resize(hop_n);
        for (size_t j = 0; j < hop_n; ++j) {
            auto& hop = route.hops[j];
            hop.module_name = r.raw_str();
            if (!read_source_stamp(r, hop)) {
                return std::nullopt;
            }
            hop.source_size = r.u32();
            if (r.failed || !valid_export_token(hop.module_name)) {
                return std::nullopt;
            }
        }
        if (i > 0) {
            const auto& prev = snap.export_routes[i - 1];
            if (std::tie(prev.from_module, prev.symbol_name) >=
                std::tie(route.from_module, route.symbol_name)) {
                return std::nullopt;
            }
        }
        if (!snap.by_export_key.emplace(make_export_key(route.from_module, route.symbol_name), i)
                 .second) {
            return std::nullopt;
        }
    }
    if (r.failed) {
        return std::nullopt;
    }
    if (!digest_equal(snap.manifest_digest,
                      compute_manifest_digest(snap.units, snap.export_routes))) {
        return std::nullopt;
    }
    if (daemon_is_server_process()) {
        auto pt_blob = std::make_shared<ProgramTablesBlob>();
        const std::string_view prog_bytes(bytes.data() + snap.prog_offset, snap.prog_size);
        if (decode_program_tables(prog_bytes, *pt_blob)) {
            snap.decoded_prog_tables = std::move(pt_blob);
        }
        const size_t raw_size = bytes.size();
        snap.shared_raw_bytes = std::make_shared<const std::string>(std::move(bytes));
        daemon_store_std_snapshot(secret, expected_context_digest, computed_mac, raw_size, snap);
    } else {
        snap.raw_bytes = std::move(bytes);
    }
    return snap;
}

bool verify_std_snapshot_file_fresh(const Digest& expected_blake3,
                                    const FileStatMeta& expected_stat, uint32_t expected_size,
                                    int64_t stored_at_ns, const fs::path& full_path, int64_t now_ns,
                                    FileStatMeta& out_stat) {
    const auto st = query_file_stat(full_path);
    if (!st) {
        return false;
    }
    out_stat = *st;
    if (*st == expected_stat && snapshot_stat_is_clean(*st, now_ns) && stored_at_ns > 0 &&
        (stored_at_ns - std::max(st->mtime_ns, st->ctime_ns)) >= stat_index_racily_clean_ns) {
        return true;
    }
    // Inside the 2s racily-clean window or mtime/ctime drifted: verify exact file bytes via BLAKE3.
    if (st->size != expected_size) {
        return false;
    }
    const auto read = ReadBounded(full_path, source_size_limit());
    if (read.status != BoundedRead::kOk || read.text.size() != expected_size) {
        return false;
    }
    Hasher h;
    h.update(read.text);
    return digest_equal(h.digest(), expected_blake3);
}

bool verify_std_snapshot_unit_fresh(const StdSnapshotUnitIndex& entry, const fs::path& full_path,
                                    int64_t now_ns, FileStatMeta& out_stat) {
    return verify_std_snapshot_file_fresh(entry.source_blake3, entry.stat, entry.source_size,
                                          entry.stored_at_ns, full_path, now_ns, out_stat);
}

bool attach_std_async_poll(Program& program, StdSnapshotUnitFixups::AsyncFnFixup& fixup) {
    if (!fixup.fn || !fixup.poll || !fixup.fn->async_function || fixup.fn->async_poll) {
        return false;
    }
    fixup.poll->async_body = fixup.fn;
    fixup.fn->async_poll = fixup.poll.get();
    program.async_polls.push_back(std::move(fixup.poll));
    return true;
}

size_t hydrate_snapshot_impl(Program& program, const StdSnapshot& snapshot,
                             std::string_view pkg_id_filter, bool strict_completeness) {
    auto hydration = std::move(program.snapshot_hydration);
    program.snapshot_hydration.reset();

    const bool pkg_mode = !pkg_id_filter.empty();
    auto is_target_unit = [&](size_t idx, const Unit& u) {
        return pkg_mode ? (!u.shipped_std && u.package_id == pkg_id_filter)
                        : (u.shipped_std && idx > 0);
    };

    const bool saved_has_const_for = program.has_const_for;
    const size_t saved_std_res_pos = program.std_result_positions;
    const size_t saved_alias_res_pos = program.alias_result_positions;
    const size_t saved_type_name_bytes = program.type_name_bytes_full;
    const size_t saved_inst_name_bytes = program.instance_name_bytes;
    const bool saved_had_structures = (program.structures != nullptr);
    const bool saved_had_enums = (program.enumerations != nullptr);
    const bool saved_had_layouts = (program.nominal_layouts != nullptr);
    const bool saved_had_depths = (program.nominal_depths != nullptr);
    const bool saved_had_body_checks = (program.non_root_body_checks != nullptr);
    const size_t saved_async_polls_size = program.async_polls.size();
    const size_t saved_closure_envs_size = program.closure_environments.size();
    const size_t saved_struct_insts_size = program.structure_instances.size();
    const size_t saved_enum_insts_size = program.enumeration_instances.size();
    const size_t saved_tuples_size = program.tuple_structures.size();
    const size_t saved_results_size = program.result_shapes.size();
    const size_t saved_cfor_size =
        program.non_root_body_checks ? program.non_root_body_checks->const_for_reqs.size() : 0;
    const size_t saved_gedge_size =
        program.non_root_body_checks ? program.non_root_body_checks->generic_edges.size() : 0;
    const size_t saved_sassert_size =
        program.non_root_body_checks ? program.non_root_body_checks->static_assert_reqs.size() : 0;
    std::vector<std::function<void()>> undo_steps;

    auto abort_all = [&](const char* why = nullptr) -> size_t {
        if (why &&
            EnvironmentValue("AGNI_INTERNAL_TRACE_PKG_SNAP") == std::optional<std::string>("1")) {
            std::fprintf(stderr, "[pkg-snap] abort_all: %s\n", why);
        }
        for (auto it = undo_steps.rbegin(); it != undo_steps.rend(); ++it) {
            (*it)();
        }
        program.async_polls.resize(saved_async_polls_size);
        program.closure_environments.resize(saved_closure_envs_size);
        program.structure_instances.resize(saved_struct_insts_size);
        program.enumeration_instances.resize(saved_enum_insts_size);
        program.tuple_structures.resize(saved_tuples_size);
        program.result_shapes.resize(saved_results_size);
        if (!saved_had_body_checks) {
            program.non_root_body_checks.reset();
        } else if (program.non_root_body_checks) {
            program.non_root_body_checks->const_for_reqs.resize(saved_cfor_size);
            program.non_root_body_checks->generic_edges.resize(saved_gedge_size);
            program.non_root_body_checks->static_assert_reqs.resize(saved_sassert_size);
        }
        if (!saved_had_structures) {
            program.structures.reset();
        }
        if (!saved_had_enums) {
            program.enumerations.reset();
        }
        if (!saved_had_layouts) {
            program.nominal_layouts.reset();
        }
        if (!saved_had_depths) {
            program.nominal_depths.reset();
        }
        program.has_const_for = saved_has_const_for;
        program.std_result_positions = saved_std_res_pos;
        program.alias_result_positions = saved_alias_res_pos;
        program.type_name_bytes_full = saved_type_name_bytes;
        program.instance_name_bytes = saved_inst_name_bytes;

        for (size_t i = 0; i < program.units.size(); ++i) {
            auto& u = program.units[i];
            if (!pkg_mode || is_target_unit(i, *u)) {
                u->snapshot_hydrated = false;
            }
        }
        program.has_snapshot_hydrated =
            std::any_of(program.units.begin(), program.units.end(),
                        [](const auto& u) { return u && u->snapshot_hydrated; });
        if (pkg_mode && program.has_snapshot_hydrated && hydration) {
            program.snapshot_hydration = std::move(hydration);
        }
        return 0;
    };

    if (!hydration || hydration->any_stale_on_disk ||
        hydration->unit_fixups.size() != program.units.size()) {
        return abort_all();
    }

    // 1. Propagate transitive validity in dependency post-order (`program.order`).
    //    All-or-nothing atomicity: if ANY unit that was decoded from the snapshot cannot be
    //    hydrated (missing fixup or unhydrated dependency), cancel hydration cleanly.
    for (const size_t idx : program.order) {
        auto& u = *program.units[idx];
        // Package and std snapshots share the loader's fixup table. Leave
        // other packages pending for their own pass in dependency order.
        if (!u.snapshot_hydrated || (pkg_mode && !is_target_unit(idx, u)) ||
            (!pkg_mode && idx > 0 && !u.shipped_std && !u.package_id.empty())) {
            continue;
        }
        if (!is_target_unit(idx, u) || !hydration->unit_fixups[idx]) {
            return abort_all();
        }
        for (const auto& [_, dep_idx] : u.imports) {
            if (dep_idx >= program.units.size()) {
                return abort_all();
            }
            const auto& dep = *program.units[dep_idx];
            if (is_target_unit(dep_idx, dep) ? !dep.snapshot_hydrated : !pkg_mode) {
                return abort_all();
            }
        }
        for (const auto& [_, sym] : u.imported_symbols) {
            if (sym.unit >= program.units.size()) {
                return abort_all();
            }
            const auto& dep = *program.units[sym.unit];
            if (is_target_unit(sym.unit, dep) ? !dep.snapshot_hydrated : !pkg_mode) {
                return abort_all();
            }
        }
    }

    // Build `live_by_mod` for hydrated target units (plus live upstream units in package mode).
    StringUnorderedMap<size_t> live_by_mod;
    size_t hydrated_count = 0;
    for (size_t i = 0; i < program.units.size(); ++i) {
        const auto& u = *program.units[i];
        if (u.snapshot_hydrated && is_target_unit(i, u)) {
            if (u.module.name.empty() || !snapshot.find_module(u.module.name)) {
                return abort_all();
            }
            live_by_mod.emplace(u.module.name, i);
            ++hydrated_count;
        }
    }
    if (hydrated_count == 0) {
        program.snapshot_hydration = std::move(hydration);
        return 0;
    }
    if (pkg_mode) {
        for (size_t i = 0; i < program.units.size(); ++i) {
            const auto& u = *program.units[i];
            if (!is_target_unit(i, u) && !u.module.name.empty()) {
                live_by_mod.try_emplace(u.module.name, i);
            }
        }
    }

    // Helpers to resolve references into `live_by_mod`.
    auto resolve_unit = [&](const SnapUnitRef& ref) -> Unit* {
        if (ref.module_name.empty()) {
            return nullptr;
        }
        const auto it = live_by_mod.find(ref.module_name);
        return it == live_by_mod.end() ? nullptr : program.units[it->second].get();
    };
    auto resolve_iface = [&](const SnapIfaceRef& ref) -> std::pair<Unit*, const Interface*> {
        if (ref.module_name.empty()) {
            return {nullptr, nullptr};
        }
        const auto it = live_by_mod.find(ref.module_name);
        if (it == live_by_mod.end()) {
            return {nullptr, nullptr};
        }
        Unit* u = program.units[it->second].get();
        if (ref.iface_idx >= u->module.interfaces.size()) {
            return {nullptr, nullptr};
        }
        return {u, &u->module.interfaces[ref.iface_idx]};
    };
    auto resolve_fn = [&](const SnapFnRef& ref) -> Function* {
        if (ref.kind == 0 || ref.module_name.empty()) {
            return nullptr;
        }
        const auto it = live_by_mod.find(ref.module_name);
        if (it == live_by_mod.end()) {
            return nullptr;
        }
        Unit* u = program.units[it->second].get();
        return resolve_unit_fn(*u, ref);
    };
    auto resolve_const = [&](const SnapConstRef& ref) -> const Constant* {
        if (ref.module_name.empty()) {
            return nullptr;
        }
        const auto it = live_by_mod.find(ref.module_name);
        if (it == live_by_mod.end()) {
            return nullptr;
        }
        const Unit& u = *program.units[it->second];
        return ref.const_idx < u.module.constants.size() ? &u.module.constants[ref.const_idx]
                                                         : nullptr;
    };

    auto save_map_write = [&](auto& mp, const auto& key, auto new_val) {
        const auto it = mp.find(key);
        if (it == mp.end()) {
            undo_steps.emplace_back([&mp, k = key]() { mp.erase(k); });
            mp.emplace(key, std::move(new_val));
        } else {
            auto prev = it->second;
            undo_steps.emplace_back(
                [&mp, k = key, prev = std::move(prev)]() mutable { mp[k] = std::move(prev); });
            it->second = std::move(new_val);
        }
    };

    // G5.0: attach every hydrated async fn's poll first, so kind-3 fn refs (an `await` of a
    // generic async fn's instance names its poll) resolve in any unit's fixups below.
    for (size_t i = 0; i < program.units.size(); ++i) {
        if (!program.units[i]->snapshot_hydrated || !is_target_unit(i, *program.units[i])) {
            continue;
        }
        for (auto& a : hydration->unit_fixups[i]->async_fns) {
            Function* fn_ptr = a.fn;
            if (!attach_std_async_poll(program, a)) {
                return abort_all();
            }
            undo_steps.emplace_back([fn_ptr]() { fn_ptr->async_poll = nullptr; });
        }
    }

    // 2. Apply all per-unit pointer fixups and populate base structures/enumerations/sealed/const.
    if (!program.structures) {
        program.structures = std::make_unique<StringUnorderedMap<Structure*>>();
    }
    if (!program.enumerations) {
        program.enumerations = std::make_unique<StringUnorderedMap<Enumeration*>>();
    }
    if (!program.nominal_layouts) {
        program.nominal_layouts = std::make_unique<StringUnorderedMap<StorageLayout>>();
    }
    if (!program.nominal_depths) {
        program.nominal_depths = std::make_unique<StringUnorderedMap<size_t>>();
    }

    for (size_t i = 0; i < program.units.size(); ++i) {
        if (!program.units[i]->snapshot_hydrated || !is_target_unit(i, *program.units[i])) {
            continue;
        }
        auto& u = *program.units[i];
        const auto& fx = *hydration->unit_fixups[i];

        for (auto& g : u.module.globals) {
            if (g.is_static) {
                g.unit = i;
            }
        }
        for (const auto& mod_name : fx.implicit_import_modules) {
            if (Unit* im = resolve_unit({mod_name})) {
                u.implicit_import_uses.push_back(&im->module);
            } else {
                return abort_all();
            }
        }
        for (const auto& f : fx.struct_destructors) {
            Function* fn = resolve_fn(f.fn);
            if (!fn || f.struct_idx >= u.module.structures.size()) {
                return abort_all();
            }
            u.module.structures[f.struct_idx].destructor = fn;
        }
        for (const auto& f : fx.struct_generic_units) {
            Unit* gu = resolve_unit(f.unit);
            if (!gu || f.struct_idx >= u.module.structures.size()) {
                return abort_all();
            }
            u.module.structures[f.struct_idx].generic_unit = gu;
        }
        for (const auto& f : fx.struct_closures) {
            Function* fn = resolve_fn(f.fn);
            if (!fn || f.struct_idx >= u.module.structures.size()) {
                return abort_all();
            }
            u.module.structures[f.struct_idx].closure = fn;
        }
        for (const auto& f : fx.enum_destructors) {
            Function* fn = resolve_fn(f.fn);
            if (!fn || f.enum_idx >= u.module.enumerations.size()) {
                return abort_all();
            }
            u.module.enumerations[f.enum_idx].destructor = fn;
        }
        for (const auto& f : fx.enum_generic_units) {
            Unit* gu = resolve_unit(f.unit);
            if (!gu || f.enum_idx >= u.module.enumerations.size()) {
                return abort_all();
            }
            u.module.enumerations[f.enum_idx].generic_unit = gu;
        }
        for (const auto& f : fx.generic_param_ifaces) {
            f.param->interfaces.clear();
            f.param->interfaces.reserve(f.ifaces.size());
            for (const auto& ref : f.ifaces) {
                const auto resolved = resolve_iface(ref);
                if (!resolved.second) {
                    return abort_all();
                }
                f.param->interfaces.push_back(resolved);
            }
        }
        for (const auto& f : fx.value_requirements) {
            auto& site = *f.requirement;
            site.unit = resolve_unit(f.unit);
            if (!site.unit || site.span.start >= site.span.end ||
                site.span.end > site.unit->source->text.size()) {
                return abort_all();
            }
        }
        for (const auto& f : fx.result_members) {
            const auto* target = resolve_fn(f.target);
            if (!target || f.member->parameter >= target->generics.size()) {
                return abort_all();
            }
            f.member->target = target;
        }
        for (const auto& f : fx.fn_ptrs) {
            if (!f.bound_iface.module_name.empty()) {
                f.fn->bound_interface = resolve_iface(f.bound_iface).second;
                if (!f.fn->bound_interface) {
                    return abort_all();
                }
            }
            if (!f.dyn_iface.module_name.empty()) {
                f.fn->dyn_interface = resolve_iface(f.dyn_iface).second;
                if (!f.fn->dyn_interface) {
                    return abort_all();
                }
            }
            if (f.default_template.kind != 0) {
                f.fn->default_template = resolve_fn(f.default_template);
                if (!f.fn->default_template) {
                    return abort_all();
                }
            }
        }
        for (const auto& f : fx.expr_ptrs) {
            if (!f.bound_iface.module_name.empty()) {
                f.expr->bound_interface = resolve_iface(f.bound_iface).second;
                if (!f.expr->bound_interface) {
                    return abort_all();
                }
            }
            if (!f.dyn_iface.module_name.empty()) {
                f.expr->dyn_interface = resolve_iface(f.dyn_iface).second;
                if (!f.expr->dyn_interface) {
                    return abort_all();
                }
            }
            if (f.instance_call) {
                Function* g = resolve_fn(f.instance_call->first);
                if (!g) {
                    return abort_all();
                }
                auto ic = std::make_shared<InstanceCall>();
                ic->generic = g;
                ic->args = f.instance_call->second;
                f.expr->instance_call = std::move(ic);
            }
            if (f.has_dyn_slot_calls) {
                auto vec = std::make_shared<std::vector<std::shared_ptr<const InstanceCall>>>();
                vec->resize(f.dyn_slot_calls.size());
                for (size_t k = 0; k < f.dyn_slot_calls.size(); ++k) {
                    if (f.dyn_slot_calls[k]) {
                        Function* g = resolve_fn(f.dyn_slot_calls[k]->first);
                        if (!g) {
                            return abort_all();
                        }
                        auto ic = std::make_shared<InstanceCall>();
                        ic->generic = g;
                        ic->args = f.dyn_slot_calls[k]->second;
                        (*vec)[k] = std::move(ic);
                    }
                }
                f.expr->dyn_slot_calls = std::move(vec);
            }
        }

        // Register unit's declared structures, enumerations, sealed methods, const_functions.
        for (auto& st : u.module.structures) {
            if (!st.poisoned && !st.type.name.empty()) {
                save_map_write(*program.structures, st.type.name, &st);
            }
        }
        for (auto& en : u.module.enumerations) {
            if (!en.poisoned && !en.type.name.empty()) {
                save_map_write(*program.enumerations, en.type.name, &en);
            }
        }
        for (auto& fn : u.module.functions) {
            if (fn.const_fn && !fn.poisoned) {
                save_map_write(program.const_functions, fn.link_name, &fn);
            }
            if (fn.sealed_builtin && !fn.poisoned) {
                const auto dot = fn.name.rfind('.');
                if (dot != std::string::npos) {
                    std::string method = fn.name.substr(dot + 1);
                    auto& bucket = program.sealed_methods[method];
                    if (std::ranges::find(bucket, &fn) == bucket.end()) {
                        const size_t prev_sz = bucket.size();
                        bucket.push_back(&fn);
                        undo_steps.emplace_back([&program, method = std::move(method), prev_sz]() {
                            if (prev_sz == 0) {
                                program.sealed_methods.erase(method);
                            } else if (auto it = program.sealed_methods.find(method);
                                       it != program.sealed_methods.end()) {
                                it->second.resize(prev_sz);
                            }
                        });
                    }
                }
            }
        }
    }

    // 3. Decode & hydrate Program-level tables filtered strictly to `live_by_mod`.
    ProgramTablesBlob pt_storage;
    const ProgramTablesBlob* pt_ptr = nullptr;
    if (snapshot.raw_bytes.empty() && snapshot.decoded_prog_tables) {
        pt_ptr = static_cast<const ProgramTablesBlob*>(snapshot.decoded_prog_tables.get());
    } else {
        const std::string_view raw = snapshot.raw_view();
        if (static_cast<size_t>(snapshot.prog_offset) + snapshot.prog_size > raw.size()) {
            return abort_all();
        }
        const std::string_view prog_bytes(raw.data() + snapshot.prog_offset, snapshot.prog_size);
        if (!decode_program_tables(prog_bytes, pt_storage)) {
            return abort_all();
        }
        pt_ptr = &pt_storage;
    }
    const ProgramTablesBlob& pt = *pt_ptr;

    program.has_const_for = program.has_const_for || pt.has_const_for;
    // Each dependency is hydrated separately. Never publish package costs back
    // into the shared std snapshot when this graph imports more std modules.
    if (pt.alias_result_positions > SIZE_MAX - program.alias_result_positions) {
        return abort_all();
    }
    if (!pkg_mode) {
        program.std_result_positions += static_cast<size_t>(pt.alias_result_positions);
    }
    program.alias_result_positions += static_cast<size_t>(pt.alias_result_positions);
    program.type_name_bytes_full += static_cast<size_t>(pt.type_name_bytes_spent);

    Unit* fallback_std_unit = nullptr;
    for (size_t i = 0; i < program.units.size(); ++i) {
        if (program.units[i]->snapshot_hydrated && is_target_unit(i, *program.units[i])) {
            fallback_std_unit = program.units[i].get();
            break;
        }
    }

    auto decode_struct_list = [&](const std::vector<RawProgramEntry>& src,
                                  std::vector<std::unique_ptr<Structure>>& dst,
                                  bool count_name_bytes, bool is_tuple_list = false) -> bool {
        for (const auto& entry : src) {
            if (!all_reqs_live(entry.req_modules, live_by_mod)) {
                continue;
            }
            BinReader br(entry.payload.data(), entry.payload.size());
            if (!br.read_string_table()) {
                return false;
            }
            auto made = std::make_unique<Structure>();
            AstReader ar{br, nullptr, &live_by_mod, &program};
            ar.read_structure(*made, true, 0, is_tuple_list ? fallback_std_unit : nullptr);
            if (br.failed || br.remaining() != 0) {
                return false;
            }
            if (program.structures->contains(made->type.name)) {
                continue;
            }
            if (count_name_bytes) {
                program.instance_name_bytes += made->type.name.str().size();
            }
            save_map_write(*program.structures, made->type.name, made.get());
            dst.push_back(std::move(made));
        }
        return true;
    };
    auto decode_enum_list = [&](const std::vector<RawProgramEntry>& src,
                                std::vector<std::unique_ptr<Enumeration>>& dst,
                                bool count_name_bytes, bool key_by_name) -> bool {
        for (const auto& entry : src) {
            if (!all_reqs_live(entry.req_modules, live_by_mod)) {
                continue;
            }
            BinReader br(entry.payload.data(), entry.payload.size());
            if (!br.read_string_table()) {
                return false;
            }
            auto made = std::make_unique<Enumeration>();
            AstReader ar{br, nullptr, &live_by_mod, &program};
            ar.read_enumeration(*made, true, 0);
            if (br.failed || br.remaining() != 0) {
                return false;
            }
            if (key_by_name && fallback_std_unit && !live_by_mod.contains(made->module_name)) {
                made->module_name = fallback_std_unit->module.name;
            }
            const auto& ekey = key_by_name ? TypeName(made->name) : made->type.name;
            if (program.enumerations->contains(ekey)) {
                continue;
            }
            if (count_name_bytes) {
                program.instance_name_bytes += made->type.name.str().size();
            }
            save_map_write(*program.enumerations, ekey, made.get());
            dst.push_back(std::move(made));
        }
        return true;
    };

    // Closure envs first: a generic closure's env instance resolves its template by name.
    if (!decode_struct_list(pt.closure_environments, program.closure_environments, false) ||
        !decode_struct_list(pt.struct_instances, program.structure_instances, true) ||
        !decode_enum_list(pt.enum_instances, program.enumeration_instances, true, false) ||
        !decode_struct_list(pt.tuple_structures, program.tuple_structures, true, true) ||
        !decode_enum_list(pt.result_shapes, program.result_shapes, false, true)) {
        return abort_all();
    }
    // G5.0: link each hydrated async fn to its operation type (decoded just above as a
    // `closure_environments` entry whose `async_fn` already names that fn).
    for (size_t i = 0; i < program.units.size(); ++i) {
        if (!program.units[i]->snapshot_hydrated || !is_target_unit(i, *program.units[i])) {
            continue;
        }
        for (const auto& a : hydration->unit_fixups[i]->async_fns) {
            const auto found = program.structures->find(a.op.env_name);
            Structure* op = found == program.structures->end() ? nullptr : found->second;
            if (!op || op->async_fn != a.fn || op->instance_of ||
                op->module_name != a.op.module_name) {
                return abort_all();
            }
            Function* fn_ptr = a.fn;
            fn_ptr->async_op = op;
            undo_steps.emplace_back([fn_ptr]() { fn_ptr->async_op = nullptr; });
        }
    }

    // Nominal layouts & depths for hydrated structures / enumerations.
    for (const auto& [k, lay] : pt.nominal_layouts) {
        if (k.empty() || lay.align == 0) {
            return abort_all();
        }
        if (program.structures->contains(k) || program.enumerations->contains(k)) {
            save_map_write(*program.nominal_layouts, k, lay);
        }
    }
    for (const auto& [k, d] : pt.nominal_depths) {
        if (k.empty()) {
            return abort_all();
        }
        if (program.structures->contains(k) || program.enumerations->contains(k)) {
            save_map_write(*program.nominal_depths, k, static_cast<size_t>(d));
        }
    }

    // Conformances
    for (const auto& entry : pt.conformances) {
        if (!all_reqs_live(entry.req_modules, live_by_mod)) {
            continue;
        }
        BinReader br(entry.payload.data(), entry.payload.size());
        if (!br.read_string_table()) {
            return abort_all();
        }
        AstReader ar{br, nullptr, &live_by_mod, &program};
        const auto iface = resolve_iface(ar.read_iface_ref()).second;
        const std::string target = br.str();
        const size_t head_count = br.count(max_vec_items, 2);
        if (br.failed || !iface) {
            return abort_all();
        }
        Program::ConformanceHeads heads;
        for (size_t h = 0; h < head_count; ++h) {
            const auto specialization = br.str();
            const size_t pn = br.count(max_vec_items, 1);
            if (br.failed || !pn || heads.contains(specialization)) {
                return abort_all();
            }
            auto& conditions = heads[specialization];
            conditions.resize(pn);
            for (auto& bounds : conditions) {
                const size_t bn = br.count(max_vec_items, 2);
                if (br.failed) {
                    return abort_all();
                }
                bounds.resize(bn);
                for (auto& [bound, arguments] : bounds) {
                    bound = resolve_iface(ar.read_iface_ref()).second;
                    const size_t n = br.count(max_vec_items, 4);
                    if (br.failed || !bound || n > bound->generics.size()) {
                        return abort_all();
                    }
                    arguments.resize(n);
                    for (auto& argument : arguments) {
                        ar.read_type(argument, false);
                        if (br.failed) {
                            return abort_all();
                        }
                    }
                }
            }
        }
        if (br.remaining() != 0) {
            return abort_all();
        }
        if (program.conformances.emplace(iface, target).second) {
            undo_steps.emplace_back(
                [&program, iface, t = target]() { program.conformances.erase({iface, t}); });
        }
        if (!heads.empty()) {
            auto ckey = std::pair{iface, target};
            const auto cit = program.conformance_conditions.find(ckey);
            if (cit == program.conformance_conditions.end()) {
                undo_steps.emplace_back(
                    [&program, ckey]() { program.conformance_conditions.erase(ckey); });
            } else {
                auto prev_heads = std::make_shared<Program::ConformanceHeads>(cit->second);
                undo_steps.emplace_back(
                    [&program, ckey, prev_heads = std::move(prev_heads)]() mutable {
                        program.conformance_conditions[ckey] = std::move(*prev_heads);
                    });
            }
            program.conformance_conditions[ckey].merge(heads);
            if (!heads.empty()) {
                return abort_all();
            }
        }
    }
    for (const auto& entry : pt.associated_types) {
        if (!all_reqs_live(entry.req_modules, live_by_mod)) {
            continue;
        }
        BinReader br(entry.payload.data(), entry.payload.size());
        if (!br.read_string_table()) {
            return abort_all();
        }
        AstReader ar{br, nullptr, &live_by_mod, &program};
        const auto iface = resolve_iface(ar.read_iface_ref()).second;
        const std::string target = br.str();
        const size_t n = br.count(max_vec_items, 4);
        if (br.failed || !iface) {
            return abort_all();
        }
        auto akey = std::pair{iface, target};
        const auto ait = program.associated_types.find(akey);
        if (ait == program.associated_types.end()) {
            undo_steps.emplace_back([&program, akey]() { program.associated_types.erase(akey); });
        } else {
            auto prev_mp = std::make_shared<std::decay_t<decltype(ait->second)>>(ait->second);
            undo_steps.emplace_back([&program, akey, prev_mp = std::move(prev_mp)]() mutable {
                program.associated_types[akey] = std::move(*prev_mp);
            });
        }
        auto& mp = program.associated_types[akey];
        for (size_t i = 0; i < n; ++i) {
            std::string aname = br.str();
            Type t;
            ar.read_type(t, false);
            if (br.failed) {
                return abort_all();
            }
            mp.emplace(std::move(aname), std::move(t));
        }
    }
    for (const auto& entry : pt.associated_consts) {
        if (!all_reqs_live(entry.req_modules, live_by_mod)) {
            continue;
        }
        BinReader br(entry.payload.data(), entry.payload.size());
        if (!br.read_string_table()) {
            return abort_all();
        }
        AstReader ar{br, nullptr, &live_by_mod, &program};
        const auto iface = resolve_iface(ar.read_iface_ref()).second;
        const std::string target = br.str();
        const size_t n = br.count(max_vec_items, 2);
        if (br.failed || !iface) {
            return abort_all();
        }
        auto ackey = std::pair{iface, target};
        const auto acit = program.associated_consts.find(ackey);
        if (acit == program.associated_consts.end()) {
            undo_steps.emplace_back(
                [&program, ackey]() { program.associated_consts.erase(ackey); });
        } else {
            auto prev_mp = std::make_shared<std::decay_t<decltype(acit->second)>>(acit->second);
            undo_steps.emplace_back([&program, ackey, prev_mp = std::move(prev_mp)]() mutable {
                program.associated_consts[ackey] = std::move(*prev_mp);
            });
        }
        auto& mp = program.associated_consts[ackey];
        for (size_t i = 0; i < n; ++i) {
            std::string cname = br.str();
            const Constant* c = resolve_const(ar.read_const_ref());
            if (br.failed || !c) {
                return abort_all();
            }
            mp.emplace(std::move(cname), c);
        }
    }
    for (const auto& entry : pt.conformance_methods) {
        if (!all_reqs_live(entry.req_modules, live_by_mod)) {
            continue;
        }
        BinReader br(entry.payload.data(), entry.payload.size());
        if (!br.read_string_table()) {
            return abort_all();
        }
        AstReader ar{br, nullptr, &live_by_mod, &program};
        const auto iface = resolve_iface(ar.read_iface_ref()).second;
        const std::string target = br.str();
        const std::string args_text = br.str();
        const std::string req = br.str();
        Function* fn = resolve_fn(ar.read_fn_ref());
        Unit* home = resolve_unit(ar.read_unit_ref());
        if (br.failed || !iface || !fn || !home) {
            return abort_all();
        }
        auto mkey = std::tuple{iface, target, args_text, req};
        if (program.conformance_methods.emplace(mkey, std::pair{fn, &home->module}).second) {
            undo_steps.emplace_back(
                [&program, mkey = std::move(mkey)]() { program.conformance_methods.erase(mkey); });
        }
    }
    for (const auto& entry : pt.conformance_homes) {
        if (!all_reqs_live(entry.req_modules, live_by_mod)) {
            continue;
        }
        BinReader br(entry.payload.data(), entry.payload.size());
        if (!br.read_string_table()) {
            return abort_all();
        }
        AstReader ar{br, nullptr, &live_by_mod, &program};
        const auto iface = resolve_iface(ar.read_iface_ref()).second;
        const std::string target = br.str();
        const std::string args_text = br.str();
        Unit* home = resolve_unit(ar.read_unit_ref());
        if (br.failed || !iface || !home) {
            return abort_all();
        }
        auto hkey = std::tuple{iface, target, args_text};
        if (program.conformance_homes.emplace(hkey, &home->module).second) {
            undo_steps.emplace_back(
                [&program, hkey = std::move(hkey)]() { program.conformance_homes.erase(hkey); });
        }
    }
    // Union-merged `Structure::interface_methods` (covers both module-owned structures and
    // instantiated structures; cross-module impls like `std.path` -> `StringView impl PathLike`
    // hydrate cleanly whenever both the struct and home module are live).
    for (const auto& entry : pt.struct_interface_methods) {
        if (!all_reqs_live(entry.req_modules, live_by_mod)) {
            continue;
        }
        BinReader br(entry.payload.data(), entry.payload.size());
        if (!br.read_string_table()) {
            return abort_all();
        }
        AstReader ar{br, nullptr, &live_by_mod, &program};
        const std::string struct_name = br.str();
        std::string method_name = br.str();
        Function* fn = resolve_fn(ar.read_fn_ref());
        Unit* home = resolve_unit(ar.read_unit_ref());
        if (br.failed || !fn || !home) {
            return abort_all();
        }
        const auto sit = program.structures->find(struct_name);
        if (sit == program.structures->end() || !sit->second) {
            return abort_all();
        }
        auto& st = *sit->second;
        const bool had_map = (st.interface_methods != nullptr);
        if (!had_map) {
            st.interface_methods =
                std::make_unique<std::map<std::string, std::pair<Function*, const Module*>>>();
        }
        auto mit = st.interface_methods->find(method_name);
        if (mit == st.interface_methods->end()) {
            undo_steps.emplace_back([st_ptr = &st, had_map, method_name]() {
                if (!had_map) {
                    st_ptr->interface_methods.reset();
                } else if (st_ptr->interface_methods) {
                    st_ptr->interface_methods->erase(method_name);
                }
            });
            st.interface_methods->emplace(std::move(method_name), std::pair{fn, &home->module});
        } else {
            auto prev_pair = mit->second;
            undo_steps.emplace_back([st_ptr = &st, method_name, prev_pair]() {
                if (st_ptr->interface_methods) {
                    (*st_ptr->interface_methods)[method_name] = prev_pair;
                }
            });
            mit->second = {fn, &home->module};
        }
    }

    // Non-root body checks (`const for`, generic call edges, deferred `static_assert`).
    auto checks = program.non_root_body_checks ? program.non_root_body_checks
                                               : std::make_shared<ProgramBodyChecks>();
    for (const auto& entry : pt.const_for_reqs) {
        if (!all_reqs_live(entry.req_modules, live_by_mod)) {
            continue;
        }
        BinReader br(entry.payload.data(), entry.payload.size());
        if (!br.read_string_table()) {
            return abort_all();
        }
        AstReader ar{br, nullptr, &live_by_mod, &program};
        ProgramConstForReq req;
        req.fn = resolve_fn(ar.read_fn_ref());
        ar.read_type(req.target, false);
        ar.read_generic_param(req.bound);
        req.loop_span = br.span();
        req.site_module = br.str();
        req.is_enum = br.b();
        if (br.failed || !req.fn) {
            return abort_all();
        }
        checks->const_for_reqs.push_back(std::move(req));
    }
    for (const auto& entry : pt.generic_edges) {
        if (!all_reqs_live(entry.req_modules, live_by_mod)) {
            continue;
        }
        BinReader br(entry.payload.data(), entry.payload.size());
        if (!br.read_string_table()) {
            return abort_all();
        }
        AstReader ar{br, nullptr, &live_by_mod, &program};
        ProgramGenericCallEdge edge;
        edge.caller = resolve_fn(ar.read_fn_ref());
        edge.callee = resolve_fn(ar.read_fn_ref());
        const size_t n = br.count(max_vec_items, 3);
        if (br.failed || !edge.caller || !edge.callee) {
            return abort_all();
        }
        edge.args.resize(n);
        for (size_t i = 0; i < n; ++i) {
            ar.read_type(edge.args[i], false);
        }
        if (br.failed) {
            return abort_all();
        }
        checks->generic_edges.push_back(std::move(edge));
    }
    for (const auto& entry : pt.static_assert_reqs) {
        if (!all_reqs_live(entry.req_modules, live_by_mod)) {
            continue;
        }
        BinReader br(entry.payload.data(), entry.payload.size());
        if (!br.read_string_table()) {
            return abort_all();
        }
        AstReader ar{br, nullptr, &live_by_mod, &program};
        ProgramStaticAssertReq req;
        req.fn = resolve_fn(ar.read_fn_ref());
        auto cond = ar.read_opt_expr();
        req.message = br.str();
        req.site_module = br.str();
        if (br.failed || !req.fn || !cond) {
            return abort_all();
        }
        req.owned_condition = to_shared_expr(std::move(cond));
        req.condition = req.owned_condition.get();
        checks->static_assert_reqs.push_back(std::move(req));
    }
    program.non_root_body_checks = std::move(checks);

    if (strict_completeness) {
        auto has_conf = [&](const Interface* iface, const std::string& tgt) -> bool {
            if (program.conformances.contains({iface, tgt})) {
                return true;
            }
            if (const auto pipe = tgt.find('|'); pipe != std::string::npos) {
                return program.conformances.contains({iface, tgt.substr(0, pipe)});
            }
            return false;
        };
        for (size_t i = 0; i < program.units.size(); ++i) {
            const auto& u = *program.units[i];
            if (!u.snapshot_hydrated || !is_target_unit(i, u)) {
                continue;
            }
            for (const auto& st : u.module.structures) {
                if (!st.poisoned && st.generics.empty() && !st.type.name.empty()) {
                    const std::string& nm = st.type.name.str();
                    if (!program.nominal_layouts->contains(nm) ||
                        !program.nominal_depths->contains(nm)) {
                        return abort_all(("missing_struct_layout_or_depth:" + nm).c_str());
                    }
                }
            }
            for (const auto& en : u.module.enumerations) {
                if (!en.poisoned && en.generics.empty() && !en.type.name.empty()) {
                    const std::string& nm = en.type.name.str();
                    if (!program.nominal_layouts->contains(nm) ||
                        !program.nominal_depths->contains(nm)) {
                        return abort_all(("missing_enum_layout_or_depth:" + nm).c_str());
                    }
                }
            }
            for (const auto& fn : u.module.functions) {
                if (fn.async_function && !fn.poisoned) {
                    if (!fn.async_op || !fn.async_poll) {
                        return abort_all("missing_async_wiring");
                    }
                }
            }
        }
        for (const auto& [key, _] : program.associated_types) {
            if (!has_conf(key.first, key.second)) {
                return abort_all(("missing_conf_for_assoc_type:" + key.second).c_str());
            }
        }
        for (const auto& [key, _] : program.associated_consts) {
            if (!has_conf(key.first, key.second)) {
                return abort_all(("missing_conf_for_assoc_const:" + key.second).c_str());
            }
        }
        for (const auto& [key, _] : program.conformance_conditions) {
            if (!has_conf(key.first, key.second)) {
                return abort_all(("missing_conf_for_cond:" + key.second).c_str());
            }
        }
        for (const auto& [key, _] : program.conformance_homes) {
            const auto& [iface, tgt, args_text] = key;
            bool found = has_conf(iface, tgt);
            if (!found && !args_text.empty()) {
                std::string full_tgt;
                full_tgt.reserve(tgt.size() + 1 + args_text.size());
                full_tgt.append(tgt);
                full_tgt.push_back('|');
                full_tgt.append(args_text);
                found = has_conf(iface, full_tgt);
            }
            if (!found) {
                std::string msg = "missing_conf_for_home:";
                msg.append(tgt);
                msg.push_back('|');
                msg.append(args_text);
                return abort_all(msg.c_str());
            }
        }
    }

    program.has_snapshot_hydrated = program.has_snapshot_hydrated || (hydrated_count > 0);
    if (hydrated_count > 0 && hydration) {
        for (size_t i = 0; i < program.units.size() && i < hydration->unit_fixups.size(); ++i) {
            if (program.units[i] && is_target_unit(i, *program.units[i])) {
                hydration->unit_fixups[i].reset();
            }
        }
        const bool has_pending_fixups = [&]() {
            for (size_t i = 0; i < program.units.size() && i < hydration->unit_fixups.size(); ++i) {
                if (program.units[i] && program.units[i]->snapshot_hydrated &&
                    hydration->unit_fixups[i]) {
                    return true;
                }
            }
            return false;
        }();
        if (has_pending_fixups) {
            program.snapshot_hydration = std::move(hydration);
        } else if (!hydration->export_routes.empty()) {
            auto keep_routes = std::make_shared<StdSnapshotHydration>();
            keep_routes->export_routes = std::move(hydration->export_routes);
            program.snapshot_hydration = std::move(keep_routes);
        }
    }

    return hydrated_count;
}

size_t hydrate_std_snapshot_program(Program& program, const StdSnapshot& snapshot) {
    return hydrate_snapshot_impl(program, snapshot, {}, false);
}

std::optional<std::string>
serialize_snapshot_impl(const Digest& secret, const Digest& context_digest, const Program& program,
                        const fs::path& root_dir, const PtrLookup& ptrs,
                        const std::vector<size_t>& owned_unit_indices,
                        const StdSnapshot* existing_to_merge, bool is_pkg_mode) {
    const bool trace_pkg = is_pkg_mode && EnvironmentValue("AGNI_INTERNAL_TRACE_PKG_SNAP") ==
                                              std::optional<std::string>("1");
    auto fail_snap = [&](const char* why) -> std::optional<std::string> {
        if (trace_pkg) {
            std::fprintf(stderr, "[pkg-snap] fail_snap: %s\n", why);
        }
        return std::nullopt;
    };
    if (ptrs.std_modules.empty() || owned_unit_indices.empty() ||
        owned_unit_indices.size() > std_snapshot_max_units) {
        return fail_snap("empty_or_too_many_units");
    }

    const bool strict_std_audit =
        !is_pkg_mode &&
        EnvironmentValue("AGNI_INTERNAL_STD_SNAPSHOT_STRICT") == std::optional<std::string>("1");

    // Refuse if any owned unit had diagnostics, warnings, summary-skipped bodies or embeds â€”
    // a snapshot must be 100% clean, complete, and self-contained.
    std::vector<size_t> valid_unit_indices;
    valid_unit_indices.reserve(owned_unit_indices.size());
    for (const size_t i : owned_unit_indices) {
        const auto& u = *program.units[i];
        if (!u.source || !u.source->diagnostics.empty() || !u.source->warnings.empty() ||
            (!is_pkg_mode && !u.embedded.empty()) || !u.module.embeds.empty() ||
            !u.module.condition_blocks.empty()) {
            return fail_snap("unit_not_clean_or_embeds");
        }
        const auto refuse_async = [&](const Function& f, const char* why) {
            if (strict_std_audit) {
                std::fprintf(stderr, "internal: std.cxmod refuses %s: %s `%s`\n",
                             u.module.name.c_str(), why, f.name.c_str());
                std::fflush(stderr);
                std::_Exit(70);
            }
            return std::nullopt;
        };
        for (const auto& f : u.module.functions) {
            if (f.summary_skipped || f.lazy_body.end != 0) {
                return fail_snap("lazy_or_skipped_fn");
            }
            if (f.async_body || (f.async_function != (f.async_op && f.async_poll))) {
                return refuse_async(f, "async fn with incomplete wiring");
            }
        }
        for (const auto& fp : u.module.synthesized_methods) {
            if (fp && (fp->summary_skipped || fp->lazy_body.end != 0)) {
                return fail_snap("lazy_synth");
            }
            if (fp && fp->async_function) {
                return refuse_async(*fp, "synthesized async method");
            }
        }
        valid_unit_indices.push_back(i);
    }

    auto touches_owned = [&](const std::set<std::string>& deps) -> bool {
        if (!is_pkg_mode) {
            return true;
        }
        for (const auto& d : deps) {
            if (ptrs.std_modules.contains(d)) {
                return true;
            }
        }
        return false;
    };

    // 1. Serialize each fresh owned unit into a self-contained blob.
    struct UnitRecord {
        StdSnapshotUnitIndex index;
        std::string source_bytes;
        std::string blob_bytes;
    };
    std::map<std::string, UnitRecord> merged_units;
    const int64_t now_ns = std_snapshot_now_ns();

    for (const size_t idx : valid_unit_indices) {
        const auto& u = *program.units[idx];
        std::error_code ec;
        const fs::path rel = fs::path(u.source->path).lexically_relative(root_dir);
        if (rel.empty() || *rel.begin() == "..") {
            return fail_snap("bad_rel_path");
        }
        FileStatMeta st{};
        if (u.read_stat) {
            st = *u.read_stat;
        } else if (auto q = query_file_stat(fs::path(u.source->path))) {
            st = *q;
        } else {
            return fail_snap("no_stat");
        }
        if (st.size != u.source->text.size()) {
            return fail_snap("stat_size_mismatch");
        }

        BinWriter bw;
        AstWriter aw{bw, ptrs, true};
        aw.write_unit_blob(u, is_pkg_mode);
        if (!aw.ok || bw.failed) {
            if (EnvironmentValue("AGNI_INTERNAL_TRACE_PKG_SNAP") ==
                std::optional<std::string>("1")) {
                std::fprintf(stderr, "[pkg-snap] drop unit blob: %s\n", u.module.name.c_str());
            }
            return std::nullopt;
        }

        UnitRecord rec;
        rec.index.module_name = u.module.name;
        rec.index.rel_path = rel.generic_string();
        rec.index.runtime_path = u.runtime_path;
        Hasher sh;
        sh.update(u.source->text);
        rec.index.source_blake3 = sh.digest();
        rec.index.stat = st;
        rec.index.stored_at_ns = now_ns;
        std::set<std::string> deps;
        for (const auto& [_, dep_idx] : u.imports) {
            if (dep_idx < program.units.size() &&
                ptrs.std_modules.contains(program.units[dep_idx]->module.name)) {
                deps.insert(program.units[dep_idx]->module.name);
            }
        }
        for (const auto& [_, sym] : u.imported_symbols) {
            if (sym.unit < program.units.size() &&
                ptrs.std_modules.contains(program.units[sym.unit]->module.name)) {
                deps.insert(program.units[sym.unit]->module.name);
            }
        }
        rec.index.dep_modules = to_sorted_vec(deps);
        rec.source_bytes = u.source->text;
        rec.blob_bytes = bw.finish_with_strings();
        merged_units.emplace(rec.index.module_name, std::move(rec));
    }

    // 2. Classify pure-`shipped_std` instances / tuples / closure envs / result shapes (fixpoint).
    std::unordered_set<std::string> pure_nominals;
    std::unordered_map<std::string, std::set<std::string>> instance_deps;
    for (const auto& [n, m] : ptrs.nominal_to_mod) {
        pure_nominals.insert(n);
        instance_deps[n].insert(m);
    }

    std::vector<const Structure*> keep_struct_insts;
    std::vector<const Enumeration*> keep_enum_insts;
    std::vector<const Structure*> keep_tuples;
    std::vector<const Structure*> keep_closures;
    std::vector<const Enumeration*> keep_results;

    std::unordered_set<const void*> added;
    bool grew = true;
    while (grew) {
        grew = false;
        for (const auto& s : program.structure_instances) {
            if (!s || added.contains(s.get()) || s->poisoned) {
                continue;
            }
            if (!s->instance_of) {
                continue;
            }
            // A generic closure's env instance (`$closure0$env<R, F>`) needs its env template
            // kept first (its `instance_of` is written by name, resolved after env decode).
            const auto env = ptrs.closure_env_to_mod.find(s->instance_of);
            const bool of_env = env != ptrs.closure_env_to_mod.end();
            if (of_env ? !added.contains(s->instance_of)
                       : !ptrs.struct_to_ref.contains(s->instance_of)) {
                continue;
            }
            const bool parametric = s->type.traits && s->type.traits->parametric;
            // In package mode `units[0]` is the package's entry module, not an ephemeral root.
            if (!is_pkg_mode && parametric && s->root_made && !s->non_root_used) {
                continue;
            }
            std::set<std::string> deps;
            if (of_env) {
                deps = instance_deps[s->instance_of->type.name.str()];
                deps.insert(env->second);
            } else {
                deps.insert(ptrs.struct_to_ref.at(s->instance_of).module_name);
            }
            bool ok = true;
            for (const auto& a : s->instance_args) {
                if (!collect_type_std_modules(a, program, ptrs, pure_nominals, instance_deps,
                                              deps)) {
                    ok = false;
                    break;
                }
            }
            if (ok) {
                added.insert(s.get());
                pure_nominals.insert(s->type.name.str());
                instance_deps[s->type.name.str()] = std::move(deps);
                keep_struct_insts.push_back(s.get());
                grew = true;
            }
        }
        for (const auto& e : program.enumeration_instances) {
            if (!e || added.contains(e.get()) || e->poisoned) {
                continue;
            }
            if (!e->instance_of || !ptrs.enum_to_ref.contains(e->instance_of)) {
                continue;
            }
            const bool parametric = e->type.traits && e->type.traits->parametric;
            if (!is_pkg_mode && parametric && e->root_made && !e->non_root_used) {
                continue;
            }
            std::set<std::string> deps;
            deps.insert(ptrs.enum_to_ref.at(e->instance_of).module_name);
            bool ok = true;
            for (const auto& a : e->instance_args) {
                if (!collect_type_std_modules(a, program, ptrs, pure_nominals, instance_deps,
                                              deps)) {
                    ok = false;
                    break;
                }
            }
            if (ok) {
                added.insert(e.get());
                pure_nominals.insert(e->type.name.str());
                instance_deps[e->type.name.str()] = std::move(deps);
                keep_enum_insts.push_back(e.get());
                grew = true;
            }
        }
        for (const auto& t : program.tuple_structures) {
            if (!t || added.contains(t.get()) || t->poisoned) {
                continue;
            }
            const bool parametric = t->type.traits && t->type.traits->parametric;
            if (!is_pkg_mode && parametric && t->root_made && !t->non_root_used) {
                continue;
            }
            std::set<std::string> deps;
            bool ok = true;
            for (const auto& fld : t->fields) {
                if (!collect_type_std_modules(fld.type, program, ptrs, pure_nominals, instance_deps,
                                              deps)) {
                    ok = false;
                    break;
                }
            }
            if (ok) {
                added.insert(t.get());
                pure_nominals.insert(t->type.name.str());
                instance_deps[t->type.name.str()] = std::move(deps);
                keep_tuples.push_back(t.get());
                grew = true;
            }
        }
        for (const auto& c : program.closure_environments) {
            if (!c || added.contains(c.get()) || c->poisoned) {
                continue;
            }
            // A closure's env or, G5.0, an async fn's operation type.
            const Function* owner = c->closure ? c->closure : c->async_fn;
            if (!owner || !ptrs.fn_to_ref.contains(owner)) {
                continue;
            }
            std::set<std::string> deps;
            deps.insert(ptrs.fn_to_ref.at(owner).module_name);
            bool ok = true;
            for (const auto& fld : c->fields) {
                if (!collect_type_std_modules(fld.type, program, ptrs, pure_nominals, instance_deps,
                                              deps)) {
                    ok = false;
                    break;
                }
            }
            if (ok) {
                added.insert(c.get());
                pure_nominals.insert(c->type.name.str());
                instance_deps[c->type.name.str()] = std::move(deps);
                keep_closures.push_back(c.get());
                grew = true;
            }
        }
        for (const auto& rs : program.result_shapes) {
            if (!rs || added.contains(rs.get()) || rs->poisoned || rs->post_check_only) {
                continue;
            }
            if (!ptrs.std_modules.contains(rs->module_name) &&
                rs->import_phase == Program::phase_never) {
                continue;
            }
            std::set<std::string> deps;
            if (!collect_type_std_modules(rs->type, program, ptrs, pure_nominals, instance_deps,
                                          deps)) {
                continue;
            }
            added.insert(rs.get());
            pure_nominals.insert(rs->name);
            instance_deps[rs->name] = std::move(deps);
            keep_results.push_back(rs.get());
            grew = true;
        }
    }

    // Std-pure instances (std template, std-only args) left out only because their template has
    // no snapshot ref: a warm build would miss them (the `$closure0$env<R, F>` E0102 class).
    std::vector<std::string> unwritable;
    const auto audit_instance = [&](const void* inst, const std::string& name,
                                    const std::string& template_module, bool parametric,
                                    bool root_made, bool non_root_used,
                                    const std::vector<Type>& args) {
        if (added.contains(inst) || (!is_pkg_mode && parametric && root_made && !non_root_used) ||
            !ptrs.std_modules.contains(template_module)) {
            return;
        }
        std::set<std::string> deps;
        for (const auto& a : args) {
            if (!collect_type_std_modules(a, program, ptrs, pure_nominals, instance_deps, deps)) {
                return;
            }
        }
        unwritable.push_back(name);
    };
    for (const auto& s : program.structure_instances) {
        if (s && !s->poisoned && s->instance_of) {
            audit_instance(s.get(), s->type.name.str(), s->instance_of->module_name,
                           s->type.traits && s->type.traits->parametric, s->root_made,
                           s->non_root_used, s->instance_args);
        }
    }
    for (const auto& e : program.enumeration_instances) {
        if (e && !e->poisoned && e->instance_of) {
            audit_instance(e.get(), e->type.name.str(), e->instance_of->module_name,
                           e->type.traits && e->type.traits->parametric, e->root_made,
                           e->non_root_used, e->instance_args);
        }
    }

    // 3. Serialize Program-level tables into `ProgramTablesBlob`.
    ProgramTablesBlob pt;
    pt.has_const_for = program.has_const_for;
    // Persist strictly `shipped_std` budget spend so union-merged snapshots never accumulate
    // user/root `alias_result_positions` or `type_name_bytes_spent` across projects.
    pt.alias_result_positions = is_pkg_mode ? 0 : program.std_result_positions;
    uint64_t std_type_name_bytes = 0;
    std::unordered_set<std::string> owned_nominals;
    for (const size_t idx : valid_unit_indices) {
        const auto& u = *program.units[idx];
        if (is_pkg_mode) {
            if (u.package_result_positions > SIZE_MAX - pt.alias_result_positions) {
                return fail_snap("result_budget_overflow");
            }
            pt.alias_result_positions += u.package_result_positions;
        }
        for (const auto& st : u.module.structures) {
            std_type_name_bytes += st.type.name.str().size();
            owned_nominals.insert(st.type.name.str());
        }
        for (const auto& en : u.module.enumerations) {
            std_type_name_bytes += en.type.name.str().size();
            owned_nominals.insert(en.type.name.str());
        }
    }
    for (const Structure* s : keep_struct_insts) {
        std_type_name_bytes += s->type.name.str().size();
    }
    for (const Enumeration* e : keep_enum_insts) {
        std_type_name_bytes += e->type.name.str().size();
    }
    for (const Structure* s : keep_tuples) {
        std_type_name_bytes += s->type.name.str().size();
    }
    for (const Structure* s : keep_closures) {
        std_type_name_bytes += s->type.name.str().size();
    }
    for (const Enumeration* rs : keep_results) {
        std_type_name_bytes += rs->name.size();
    }
    pt.type_name_bytes_spent = std_type_name_bytes;

    // Closure envs before struct instances: an env instance whose template entry was not
    // written is dropped (its by-name ref would fail every hydrate -> abort_all).
    std::unordered_set<const Structure*> written_envs;
    for (const Structure* s : keep_closures) {
        std::set<std::string> deps = instance_deps[s->type.name.str()];
        if (!touches_owned(deps)) {
            continue;
        }
        BinWriter bw;
        AstWriter aw{bw, ptrs, true, &deps};
        aw.write_structure(*s, true);
        if (!aw.ok || bw.failed) {
            continue;
        }
        written_envs.insert(s);
        owned_nominals.insert(s->type.name.str());
        pt.closure_environments.push_back(
            {s->type.name.str(), to_sorted_vec(deps), bw.finish_with_strings()});
    }
    // G5.0: a std async fn's unit blob names its operation type by name; without that entry
    // every hydrate of the unit aborts (a permanent warm miss). Refuse to publish instead; under
    // the STRICT audit fail loudly with the dropped operation types.
    std::unordered_set<std::string> std_async_ops;
    // `<op>|<Iface>` / `<op>|<Iface>.<Assoc>` written below, for the STRICT audit (review S2).
    std::unordered_set<std::string> op_tables_written;
    // keep_closures (a vector) drives the walk, not the pointer-keyed written_envs: iteration
    // order never depends on allocation addresses.
    for (const Structure* s : keep_closures) {
        if (s->async_fn && written_envs.contains(s)) {
            std_async_ops.insert(s->type.name.str());
        }
    }
    {
        std::vector<std::string> dropped_ops;
        // (Synthesized methods are never async: the unit refusal above rejects one that is.)
        for (const size_t idx : valid_unit_indices) {
            for (const auto& f : program.units[idx]->module.functions) {
                if (f.async_function && !written_envs.contains(f.async_op)) {
                    dropped_ops.push_back(f.async_op->type.name.str());
                }
            }
        }
        if (!dropped_ops.empty()) {
            if (strict_std_audit) {
                std::string names;
                for (const auto& n : dropped_ops) {
                    names += (names.empty() ? "" : ", ") + n;
                }
                std::fprintf(stderr,
                             "internal: std.cxmod drops %zu std async operation type(s) it cannot "
                             "write: %s\n",
                             dropped_ops.size(), names.c_str());
                std::fflush(stderr);
                std::_Exit(70);
            }
            return std::nullopt;
        }
    }
    // A package may have reused a concrete instance from a warm std or upstream
    // snapshot. The consuming build can start with a cold or narrower snapshot.
    // Keep the same concrete instances as a fresh check so reachability sees
    // their destructors. The loader coalesces by name after upstream hydration.
    // Parametric instances still belong to the modules defining their parameters.
    for (const Structure* s : keep_struct_insts) {
        if (ptrs.closure_env_to_mod.contains(s->instance_of) &&
            !written_envs.contains(s->instance_of)) {
            unwritable.push_back(s->type.name.str());
            continue;
        }
        std::set<std::string> deps = instance_deps[s->type.name.str()];
        const bool parametric = s->type.traits && s->type.traits->parametric;
        if (is_pkg_mode && parametric && (s->snapshot_hydrated || !touches_owned(deps))) {
            continue;
        }
        BinWriter bw;
        AstWriter aw{bw, ptrs, true, &deps};
        aw.write_structure(*s, true);
        if (!aw.ok || bw.failed) {
            unwritable.push_back(s->type.name.str());
            continue;
        }
        owned_nominals.insert(s->type.name.str());
        pt.struct_instances.push_back(
            {s->type.name.str(), to_sorted_vec(deps), bw.finish_with_strings()});
    }
    for (const Enumeration* e : keep_enum_insts) {
        std::set<std::string> deps = instance_deps[e->type.name.str()];
        const bool parametric = e->type.traits && e->type.traits->parametric;
        if (is_pkg_mode && parametric && (e->snapshot_hydrated || !touches_owned(deps))) {
            continue;
        }
        BinWriter bw;
        AstWriter aw{bw, ptrs, true, &deps};
        aw.write_enumeration(*e, true);
        if (!aw.ok || bw.failed) {
            unwritable.push_back(e->type.name.str());
            continue;
        }
        owned_nominals.insert(e->type.name.str());
        pt.enum_instances.push_back(
            {e->type.name.str(), to_sorted_vec(deps), bw.finish_with_strings()});
    }
    for (const Structure* s : keep_tuples) {
        std::set<std::string> deps = instance_deps[s->type.name.str()];
        // A reused tuple's fallback unit can be std even if the tuple occurs in
        // this package's API. Fresh tuples retain their real creator below:
        // pulling in tuples from a fresh std check would preempt its trait pass.
        const bool parametric = s->type.traits && s->type.traits->parametric;
        bool pkg_keep_tuple =
            (s->snapshot_hydrated && !parametric) || touches_owned(deps) || deps.empty();
        if (!pkg_keep_tuple && s->generic_unit) {
            if (const auto uit = ptrs.unit_to_mod.find(s->generic_unit);
                uit != ptrs.unit_to_mod.end()) {
                pkg_keep_tuple = ptrs.std_modules.contains(uit->second);
            }
        }
        if (is_pkg_mode && (!pkg_keep_tuple || (s->snapshot_hydrated && parametric))) {
            continue;
        }
        BinWriter bw;
        AstWriter aw{bw, ptrs, true, &deps};
        aw.write_structure(*s, true);
        if (!aw.ok || bw.failed) {
            continue;
        }
        owned_nominals.insert(s->type.name.str());
        pt.tuple_structures.push_back(
            {s->type.name.str(), to_sorted_vec(deps), bw.finish_with_strings()});
    }
    // Debug assert (lanes / tests): a std-pure instance the snapshot cannot carry is a warm-build
    // miss waiting to happen; fail loudly instead of publishing without it.
    if (!unwritable.empty() && strict_std_audit) {
        std::string names;
        for (const auto& n : unwritable) {
            names += (names.empty() ? "" : ", ") + n;
        }
        std::fprintf(stderr, "internal: std.cxmod drops %zu std instance(s) it cannot write: %s\n",
                     unwritable.size(), names.c_str());
        std::fflush(stderr);
        std::_Exit(70);
    }
    for (const Enumeration* rs : keep_results) {
        std::set<std::string> deps = instance_deps[rs->name];
        const bool parametric = rs->type.traits && rs->type.traits->parametric;
        if (is_pkg_mode && parametric && (rs->snapshot_hydrated || !touches_owned(deps))) {
            continue;
        }
        const std::string norm_mod =
            ptrs.std_modules.contains(rs->module_name)
                ? rs->module_name
                : (deps.empty() ? (is_pkg_mode ? *ptrs.std_modules.begin() : std::string("std"))
                                : *deps.begin());
        BinWriter bw;
        AstWriter aw{bw, ptrs, true, &deps};
        aw.write_enumeration(*rs, true, &norm_mod);
        if (!aw.ok || bw.failed) {
            continue;
        }
        owned_nominals.insert(rs->name);
        pt.result_shapes.push_back({rs->name, to_sorted_vec(deps), bw.finish_with_strings()});
    }

    if (program.nominal_layouts) {
        for (const auto& [k, lay] : *program.nominal_layouts) {
            if (is_pkg_mode ? owned_nominals.contains(k) : pure_nominals.contains(k)) {
                pt.nominal_layouts.emplace(k, lay);
            }
        }
    }
    if (program.nominal_depths) {
        for (const auto& [k, d] : *program.nominal_depths) {
            if (is_pkg_mode ? owned_nominals.contains(k) : pure_nominals.contains(k)) {
                pt.nominal_depths.emplace(k, d);
            }
        }
    }

    // Track which (iface, target[, args_text]) conformances are owned by `shipped_std` via
    // `conformance_homes`, mapping to their defining home module(s) so cross-module stdlib
    // conformances NEVER leak when their home module is not imported!
    std::map<std::tuple<const Interface*, std::string, std::string>, std::string> std_homes_exact;
    std::map<std::pair<const Interface*, std::string>, std::set<std::string>> std_homes_pair;
    for (const auto& [key, home] : program.conformance_homes) {
        const auto& [iface, target, args_text] = key;
        const auto iit = ptrs.iface_to_ref.find(iface);
        const auto mit = ptrs.mod_to_name.find(home);
        if (iit == ptrs.iface_to_ref.end() || mit == ptrs.mod_to_name.end()) {
            continue;
        }
        std::set<std::string> deps{iit->second.module_name, mit->second};
        if (!collect_target_key_std_modules(target, ptrs, pure_nominals, instance_deps, deps) ||
            !collect_args_text_std_modules(args_text, ptrs, pure_nominals, instance_deps, deps)) {
            continue;
        }
        std_homes_exact.emplace(std::tuple{iface, target, args_text}, mit->second);
        std_homes_pair[{iface, target}].insert(mit->second);
        BinWriter bw;
        AstWriter aw{bw, ptrs, true, &deps};
        aw.write_iface_ref(iface);
        bw.str(target);
        bw.str(args_text);
        aw.write_mod_ref(home);
        if (!aw.ok || bw.failed) {
            continue;
        }
        if (touches_owned(deps)) {
            std::string k = iit->second.module_name;
            k.push_back('#');
            k += std::to_string(iit->second.iface_idx);
            k.push_back('|');
            k += target;
            k.push_back('|');
            k += args_text;
            pt.conformance_homes.push_back(
                {std::move(k), to_sorted_vec(deps), bw.finish_with_strings()});
        }
    }

    auto split_target_args = [](const std::string& full_target, std::string& base_target,
                                std::string& args_text) -> bool {
        if (const auto pipe = full_target.find('|'); pipe != std::string::npos) {
            base_target = full_target.substr(0, pipe);
            args_text = full_target.substr(pipe + 1);
            return true;
        }
        base_target = full_target;
        args_text.clear();
        return false;
    };
    auto lookup_conformance_homes = [&](const Interface* iface, const std::string& base_target,
                                        const std::string& args_text, bool has_args,
                                        bool allow_direct_nominal) -> std::vector<std::string> {
        std::vector<std::string> homes;
        if (has_args) {
            if (const auto it = std_homes_exact.find({iface, base_target, args_text});
                it != std_homes_exact.end()) {
                homes.push_back(it->second);
                return homes;
            }
        }
        if (const auto pit = std_homes_pair.find({iface, base_target});
            pit != std_homes_pair.end() && !pit->second.empty()) {
            homes.assign(pit->second.begin(), pit->second.end());
            return homes;
        }
        if (allow_direct_nominal &&
            (ptrs.nominal_to_mod.contains(base_target) || pure_nominals.contains(base_target))) {
            homes.emplace_back(); // empty = owned directly by the nominal's own module
        }
        return homes;
    };

    for (const auto& [iface, target] : program.conformances) {
        const auto iit = ptrs.iface_to_ref.find(iface);
        if (iit == ptrs.iface_to_ref.end()) {
            continue;
        }
        std::string base_target, args_text;
        const bool has_args = split_target_args(target, base_target, args_text);
        const auto homes = lookup_conformance_homes(iface, base_target, args_text, has_args, true);
        if (homes.empty()) {
            continue;
        }
        std::set<std::string> base_deps{iit->second.module_name};
        if (!collect_target_key_std_modules(base_target, ptrs, pure_nominals, instance_deps,
                                            base_deps) ||
            !collect_args_text_std_modules(args_text, ptrs, pure_nominals, instance_deps,
                                           base_deps)) {
            continue;
        }
        for (const auto& home_mod : homes) {
            std::set<std::string> deps = base_deps;
            if (!home_mod.empty()) {
                deps.insert(home_mod);
            }
            BinWriter bw;
            AstWriter aw{bw, ptrs, true, &deps};
            aw.write_iface_ref(iface);
            bw.str(target);
            // Keep a conformance and its head in one entry. A partial hydration
            // must never restore a conditional implementation without its bounds.
            const auto heads = program.conformance_conditions.find({iface, target});
            std::vector<const Program::ConformanceHeads::value_type*> local_heads;
            if (heads != program.conformance_conditions.end()) {
                for (const auto& head : heads->second) {
                    const auto owner = std_homes_exact.find({iface, target, head.first});
                    if (owner == std_homes_exact.end()) {
                        // Coherence permits a user module to add a specialization
                        // for its own operand even when target and interface ship.
                        const auto registered =
                            program.conformance_homes.find({iface, target, head.first});
                        if (registered != program.conformance_homes.end() &&
                            std::ranges::any_of(program.units, [&](const auto& unit) {
                                return !ptrs.std_modules.contains(unit->module.name) &&
                                       &unit->module == registered->second;
                            })) {
                            continue;
                        }
                        if (EnvironmentValue("AGNI_INTERNAL_TRACE_PKG_SNAP") ==
                            std::optional<std::string>("1")) {
                            std::fprintf(stderr, "[pkg-snap] drop conf head missing owner: %s|%s\n",
                                         target.c_str(), head.first.c_str());
                        }
                        return std::nullopt;
                    }
                    if (owner->second == home_mod) {
                        local_heads.push_back(&head);
                    }
                }
                if (home_mod.empty() && local_heads.empty()) {
                    // A direct nominal fallback must not invent an unconditional
                    // implementation when the only head belongs to the user.
                    continue;
                }
            }
            bw.varu(local_heads.size());
            for (const auto* head : local_heads) {
                bw.str(head->first);
                bw.varu(head->second.size());
                for (const auto& bounds : head->second) {
                    bw.varu(bounds.size());
                    for (const auto& [bound, arguments] : bounds) {
                        aw.write_iface_ref(bound);
                        bw.varu(arguments.size());
                        for (const auto& argument : arguments) {
                            if (!collect_type_std_modules(argument, program, ptrs, pure_nominals,
                                                          instance_deps, deps)) {
                                if (EnvironmentValue("AGNI_INTERNAL_TRACE_PKG_SNAP") ==
                                    std::optional<std::string>("1")) {
                                    std::fprintf(stderr, "[pkg-snap] drop conf arg collect: %s\n",
                                                 target.c_str());
                                }
                                return std::nullopt;
                            }
                            aw.write_type(argument);
                        }
                    }
                }
            }
            if (!aw.ok || bw.failed) {
                if (EnvironmentValue("AGNI_INTERNAL_TRACE_PKG_SNAP") ==
                    std::optional<std::string>("1")) {
                    std::fprintf(stderr, "[pkg-snap] drop conf aw: %s\n", target.c_str());
                }
                return std::nullopt;
            }
            std::string k = iit->second.module_name + "#" + std::to_string(iit->second.iface_idx) +
                            "|" + target;
            if (!home_mod.empty()) {
                k += "|@" + home_mod;
            }
            if (touches_owned(deps)) {
                pt.conformances.push_back({k, to_sorted_vec(deps), bw.finish_with_strings()});
            }
            if (!has_args && std_async_ops.contains(base_target)) {
                op_tables_written.insert(base_target + "|" + iface->name);
            }
        }
    }

    for (const auto& [key, mp] : program.associated_types) {
        const auto& [iface, target] = key;
        const auto iit = ptrs.iface_to_ref.find(iface);
        if (iit == ptrs.iface_to_ref.end()) {
            continue;
        }
        std::string base_target, args_text;
        const bool has_args = split_target_args(target, base_target, args_text);
        auto homes = lookup_conformance_homes(iface, base_target, args_text, has_args, false);
        if (homes.empty() && !has_args && std_async_ops.contains(base_target)) {
            // G5.0: an async fn's operation type gets its `Operation.Output` / `Iterator.Item`
            // from the checker (no conformance statement, so no home): owned by the op itself.
            homes.emplace_back();
        }
        if (homes.empty()) {
            continue;
        }
        std::set<std::string> base_deps{iit->second.module_name};
        if (!collect_target_key_std_modules(base_target, ptrs, pure_nominals, instance_deps,
                                            base_deps) ||
            !collect_args_text_std_modules(args_text, ptrs, pure_nominals, instance_deps,
                                           base_deps) ||
            !touches_owned(base_deps)) {
            continue;
        }
        bool ok = true;
        for (const auto& [_, t] : mp) {
            if (!collect_type_std_modules(t, program, ptrs, pure_nominals, instance_deps,
                                          base_deps)) {
                ok = false;
                break;
            }
        }
        if (!ok) {
            continue;
        }
        for (const auto& home_mod : homes) {
            std::set<std::string> deps = base_deps;
            if (!home_mod.empty()) {
                deps.insert(home_mod);
            }
            BinWriter bw;
            AstWriter aw{bw, ptrs, true, &deps};
            aw.write_iface_ref(iface);
            bw.str(target);
            bw.varu(mp.size());
            for (const auto& [aname, t] : mp) {
                bw.str(aname);
                aw.write_type(t);
            }
            if (!aw.ok || bw.failed) {
                continue;
            }
            std::string k = iit->second.module_name + "#" + std::to_string(iit->second.iface_idx) +
                            "|" + target;
            if (!home_mod.empty()) {
                k += "|@" + home_mod;
            }
            pt.associated_types.push_back({k, to_sorted_vec(deps), bw.finish_with_strings()});
            if (!has_args && std_async_ops.contains(base_target)) {
                for (const auto& [aname, _] : mp) {
                    std::string table_key = base_target;
                    table_key += '|';
                    table_key += iface->name;
                    table_key += '.';
                    table_key += aname;
                    op_tables_written.insert(std::move(table_key));
                }
            }
        }
    }
    // G5.0 review S2: a std operation type without its conformance or associated type is a
    // warm-build type error waiting to happen; the STRICT audit names every gap.
    if (strict_std_audit) {
        std::vector<std::string> gaps;
        for (const Structure* s : keep_closures) {
            if (!s->async_fn || !written_envs.contains(s)) {
                continue;
            }
            const std::string name = s->type.name.str();
            const std::string conformance_key = name + "|Operation";
            const std::string assoc_key = conformance_key + ".Output";
            if (!op_tables_written.contains(conformance_key)) {
                gaps.push_back(name + " (conformance Operation)");
            }
            if (!op_tables_written.contains(assoc_key)) {
                gaps.push_back(name + " (associated type Operation.Output)");
            }
        }
        if (!gaps.empty()) {
            std::sort(gaps.begin(), gaps.end());
            std::string names;
            for (const auto& n : gaps) {
                names += (names.empty() ? "" : ", ") + n;
            }
            std::fprintf(stderr,
                         "internal: std.cxmod drops %zu std async operation table entr(ies): %s\n",
                         gaps.size(), names.c_str());
            std::fflush(stderr);
            std::_Exit(70);
        }
    }

    for (const auto& [key, mp] : program.associated_consts) {
        const auto& [iface, target] = key;
        const auto iit = ptrs.iface_to_ref.find(iface);
        if (iit == ptrs.iface_to_ref.end()) {
            continue;
        }
        std::string base_target, args_text;
        const bool has_args = split_target_args(target, base_target, args_text);
        const auto homes = lookup_conformance_homes(iface, base_target, args_text, has_args, false);
        if (homes.empty()) {
            continue;
        }
        std::set<std::string> base_deps{iit->second.module_name};
        if (!collect_target_key_std_modules(base_target, ptrs, pure_nominals, instance_deps,
                                            base_deps) ||
            !collect_args_text_std_modules(args_text, ptrs, pure_nominals, instance_deps,
                                           base_deps) ||
            !touches_owned(base_deps)) {
            continue;
        }
        bool ok = true;
        for (const auto& [_, c] : mp) {
            const auto cit = ptrs.const_to_ref.find(c);
            if (cit == ptrs.const_to_ref.end()) {
                ok = false;
                break;
            }
            base_deps.insert(cit->second.module_name);
        }
        if (!ok) {
            continue;
        }
        for (const auto& home_mod : homes) {
            std::set<std::string> deps = base_deps;
            if (!home_mod.empty()) {
                deps.insert(home_mod);
            }
            BinWriter bw;
            AstWriter aw{bw, ptrs, true, &deps};
            aw.write_iface_ref(iface);
            bw.str(target);
            bw.varu(mp.size());
            for (const auto& [cname, c] : mp) {
                bw.str(cname);
                aw.write_const_ref(c);
            }
            if (!aw.ok || bw.failed) {
                continue;
            }
            std::string k = iit->second.module_name + "#" + std::to_string(iit->second.iface_idx) +
                            "|" + target;
            if (!home_mod.empty()) {
                k += "|@" + home_mod;
            }
            pt.associated_consts.push_back({k, to_sorted_vec(deps), bw.finish_with_strings()});
        }
    }

    for (const auto& [key, val] : program.conformance_methods) {
        const auto& [iface, target, args_text, req] = key;
        const auto& [fn, home] = val;
        const auto iit = ptrs.iface_to_ref.find(iface);
        const auto fit = ptrs.fn_to_ref.find(fn);
        const auto mit = ptrs.mod_to_name.find(home);
        if (iit == ptrs.iface_to_ref.end() || fit == ptrs.fn_to_ref.end() ||
            mit == ptrs.mod_to_name.end()) {
            continue;
        }
        std::set<std::string> deps{iit->second.module_name, fit->second.module_name, mit->second};
        if (!collect_target_key_std_modules(target, ptrs, pure_nominals, instance_deps, deps) ||
            !collect_args_text_std_modules(args_text, ptrs, pure_nominals, instance_deps, deps) ||
            !touches_owned(deps)) {
            continue;
        }
        BinWriter bw;
        AstWriter aw{bw, ptrs, true, &deps};
        aw.write_iface_ref(iface);
        bw.str(target);
        bw.str(args_text);
        bw.str(req);
        aw.write_fn_ref(fn);
        aw.write_mod_ref(home);
        if (!aw.ok || bw.failed) {
            continue;
        }
        std::string k = iit->second.module_name;
        k.push_back('#');
        k += std::to_string(iit->second.iface_idx);
        k.push_back('|');
        k += target;
        k.push_back('|');
        k += args_text;
        k.push_back('|');
        k += req;
        pt.conformance_methods.push_back(
            {std::move(k), to_sorted_vec(deps), bw.finish_with_strings()});
    }

    // Union-merged `Structure::interface_methods` for all module-owned stdlib structures and
    // pure-stdlib instantiated structures/tuples/closures.
    auto emit_struct_iface_methods = [&](const Structure& st,
                                         const std::set<std::string>& struct_deps) {
        if (!st.interface_methods || st.type.name.empty()) {
            return;
        }
        const std::string struct_name = st.type.name.str();
        for (const auto& [mname, pair] : *st.interface_methods) {
            const auto fit = pair.first ? ptrs.fn_to_ref.find(pair.first) : ptrs.fn_to_ref.end();
            const auto mit =
                pair.second ? ptrs.mod_to_name.find(pair.second) : ptrs.mod_to_name.end();
            if (fit == ptrs.fn_to_ref.end() || mit == ptrs.mod_to_name.end()) {
                continue;
            }
            std::set<std::string> deps = struct_deps;
            deps.insert(fit->second.module_name);
            deps.insert(mit->second);
            BinWriter bw;
            AstWriter aw{bw, ptrs, true, &deps};
            bw.str(struct_name);
            bw.str(mname);
            aw.write_fn_ref(pair.first);
            aw.write_mod_ref(pair.second);
            if (!aw.ok || bw.failed) {
                continue;
            }
            std::string k = struct_name;
            k.push_back('|');
            k += mname;
            k.push_back('|');
            k += mit->second;
            pt.struct_interface_methods.push_back(
                {std::move(k), to_sorted_vec(deps), bw.finish_with_strings()});
        }
    };
    for (const size_t idx : valid_unit_indices) {
        const auto& u = *program.units[idx];
        const std::set<std::string> u_deps{u.module.name};
        for (const auto& st : u.module.structures) {
            emit_struct_iface_methods(st, u_deps);
        }
    }
    for (const Structure* s : keep_struct_insts) {
        const auto& deps = instance_deps[s->type.name.str()];
        if (!is_pkg_mode || (owned_nominals.contains(s->type.name.str()) && touches_owned(deps))) {
            emit_struct_iface_methods(*s, deps);
        }
    }
    for (const Structure* s : keep_tuples) {
        const auto& deps = instance_deps[s->type.name.str()];
        if (!is_pkg_mode || (owned_nominals.contains(s->type.name.str()) && touches_owned(deps))) {
            emit_struct_iface_methods(*s, deps);
        }
    }
    for (const Structure* s : keep_closures) {
        const auto& deps = instance_deps[s->type.name.str()];
        if (!is_pkg_mode || (owned_nominals.contains(s->type.name.str()) && touches_owned(deps))) {
            emit_struct_iface_methods(*s, deps);
        }
    }

    if (program.non_root_body_checks) {
        const auto& checks = *program.non_root_body_checks;
        for (size_t idx = 0; idx < checks.const_for_reqs.size(); ++idx) {
            const auto& req = checks.const_for_reqs[idx];
            const auto fit = ptrs.fn_to_ref.find(req.fn);
            if (fit == ptrs.fn_to_ref.end() || !ptrs.std_modules.contains(req.site_module)) {
                continue;
            }
            std::set<std::string> deps{fit->second.module_name, req.site_module};
            if (!collect_type_std_modules(req.target, program, ptrs, pure_nominals, instance_deps,
                                          deps)) {
                continue;
            }
            for (const auto& [_, bi] : req.bound.interfaces) {
                if (const auto bit = ptrs.iface_to_ref.find(bi); bit != ptrs.iface_to_ref.end()) {
                    deps.insert(bit->second.module_name);
                }
            }
            BinWriter bw;
            AstWriter aw{bw, ptrs, true, &deps};
            aw.write_fn_ref(req.fn);
            aw.write_type(req.target);
            aw.write_generic_param(req.bound);
            bw.span(req.loop_span);
            bw.str(req.site_module);
            bw.b(req.is_enum);
            if (!aw.ok || bw.failed) {
                continue;
            }
            const std::string k = fit->second.module_name + ":" + std::to_string(fit->second.kind) +
                                  ":" + std::to_string(fit->second.fn_idx) + ":" +
                                  std::to_string(req.loop_span.start) + ":" + req.bound.name;
            pt.const_for_reqs.push_back({k, to_sorted_vec(deps), bw.finish_with_strings()});
        }
        for (size_t idx = 0; idx < checks.generic_edges.size(); ++idx) {
            const auto& edge = checks.generic_edges[idx];
            const auto caller_it = ptrs.fn_to_ref.find(edge.caller);
            const auto callee_it = ptrs.fn_to_ref.find(edge.callee);
            if (caller_it == ptrs.fn_to_ref.end() || callee_it == ptrs.fn_to_ref.end()) {
                continue;
            }
            std::set<std::string> deps{caller_it->second.module_name,
                                       callee_it->second.module_name};
            bool ok = touches_owned(deps);
            for (const auto& a : edge.args) {
                if (!collect_type_std_modules(a, program, ptrs, pure_nominals, instance_deps,
                                              deps)) {
                    ok = false;
                    break;
                }
            }
            if (!ok) {
                continue;
            }
            BinWriter bw;
            AstWriter aw{bw, ptrs, true, &deps};
            aw.write_fn_ref(edge.caller);
            aw.write_fn_ref(edge.callee);
            bw.varu(edge.args.size());
            for (const auto& a : edge.args) {
                aw.write_type(a);
            }
            if (!aw.ok || bw.failed) {
                continue;
            }
            const std::string payload = bw.finish_with_strings();
            Hasher kh;
            kh.update(payload);
            const std::string k =
                caller_it->second.module_name + ":" + std::to_string(caller_it->second.kind) + ":" +
                std::to_string(caller_it->second.fn_idx) + "->" + callee_it->second.module_name +
                ":" + std::to_string(callee_it->second.kind) + ":" +
                std::to_string(callee_it->second.fn_idx) + ":" + kh.hex_digest();
            pt.generic_edges.push_back({k, to_sorted_vec(deps), payload});
        }
        for (size_t idx = 0; idx < checks.static_assert_reqs.size(); ++idx) {
            const auto& req = checks.static_assert_reqs[idx];
            const auto fit = ptrs.fn_to_ref.find(req.fn);
            if (fit == ptrs.fn_to_ref.end() || !req.condition ||
                !ptrs.std_modules.contains(req.site_module)) {
                continue;
            }
            std::set<std::string> deps{fit->second.module_name, req.site_module};
            BinWriter bw;
            AstWriter aw{bw, ptrs, true, &deps};
            aw.write_fn_ref(req.fn);
            aw.write_opt_expr(req.condition);
            bw.str(req.message);
            bw.str(req.site_module);
            if (!aw.ok || bw.failed) {
                continue;
            }
            const std::string k = fit->second.module_name + ":" + std::to_string(fit->second.kind) +
                                  ":" + std::to_string(fit->second.fn_idx) + ":" +
                                  std::to_string(req.condition->span.start) + ":" + req.message;
            pt.static_assert_reqs.push_back({k, to_sorted_vec(deps), bw.finish_with_strings()});
        }
    }

    // 4. Optional union-merge of untouched valid units & Program tables from `existing_to_merge`.
    if (existing_to_merge && digest_equal(existing_to_merge->context_digest, context_digest)) {
        for (const auto& eu : existing_to_merge->units) {
            if (merged_units.contains(eu.module_name)) {
                continue;
            }
            if (merged_units.size() >= std_snapshot_max_units) {
                break;
            }
            FileStatMeta dummy{};
            const fs::path full = root_dir / fs::path(eu.rel_path);
            if (!verify_std_snapshot_unit_fresh(eu, full, now_ns, dummy)) {
                continue;
            }
            const std::string_view existing_raw = existing_to_merge->raw_view();
            if (static_cast<size_t>(eu.source_offset) + eu.source_size > existing_raw.size() ||
                static_cast<size_t>(eu.blob_offset) + eu.blob_size > existing_raw.size()) {
                continue;
            }
            UnitRecord rec;
            rec.index = eu;
            rec.source_bytes.assign(existing_raw.data() + eu.source_offset, eu.source_size);
            rec.blob_bytes.assign(existing_raw.data() + eu.blob_offset, eu.blob_size);
            merged_units.emplace(eu.module_name, std::move(rec));
        }

        // Keep only existing-only units whose transitive `dep_modules` are all in `merged_units`.
        bool pruned = true;
        while (pruned) {
            pruned = false;
            for (auto it = merged_units.begin(); it != merged_units.end();) {
                bool deps_ok = true;
                for (const auto& d : it->second.index.dep_modules) {
                    if (!merged_units.contains(d)) {
                        deps_ok = false;
                        break;
                    }
                }
                if (!deps_ok) {
                    it = merged_units.erase(it);
                    pruned = true;
                } else {
                    ++it;
                }
            }
        }

        const std::string_view existing_raw = existing_to_merge->raw_view();
        if (static_cast<size_t>(existing_to_merge->prog_offset) + existing_to_merge->prog_size <=
            existing_raw.size()) {
            ProgramTablesBlob ept_storage;
            const ProgramTablesBlob* ept_ptr = nullptr;
            if (existing_to_merge->raw_bytes.empty() && existing_to_merge->decoded_prog_tables) {
                ept_ptr = static_cast<const ProgramTablesBlob*>(
                    existing_to_merge->decoded_prog_tables.get());
            } else {
                const std::string_view ebytes(existing_raw.data() + existing_to_merge->prog_offset,
                                              existing_to_merge->prog_size);
                if (decode_program_tables(ebytes, ept_storage)) {
                    ept_ptr = &ept_storage;
                }
            }
            if (ept_ptr) {
                const ProgramTablesBlob& ept = *ept_ptr;
                std::unordered_set<std::string> valid_mods;
                valid_mods.reserve(merged_units.size());
                for (const auto& [m, _] : merged_units) {
                    valid_mods.insert(m);
                }
                pt.has_const_for = pt.has_const_for || ept.has_const_for;
                pt.alias_result_positions =
                    std::max(pt.alias_result_positions, ept.alias_result_positions);
                pt.type_name_bytes_spent =
                    std::max(pt.type_name_bytes_spent, ept.type_name_bytes_spent);
                merge_raw_entries(pt.struct_instances, ept.struct_instances, valid_mods);
                merge_raw_entries(pt.enum_instances, ept.enum_instances, valid_mods);
                merge_raw_entries(pt.tuple_structures, ept.tuple_structures, valid_mods);
                merge_raw_entries(pt.closure_environments, ept.closure_environments, valid_mods);
                merge_raw_entries(pt.result_shapes, ept.result_shapes, valid_mods);
                for (const auto& [k, lay] : ept.nominal_layouts) {
                    pt.nominal_layouts.try_emplace(k, lay);
                }
                for (const auto& [k, d] : ept.nominal_depths) {
                    pt.nominal_depths.try_emplace(k, d);
                }
                merge_raw_entries(pt.conformances, ept.conformances, valid_mods);
                merge_raw_entries(pt.associated_types, ept.associated_types, valid_mods);
                merge_raw_entries(pt.associated_consts, ept.associated_consts, valid_mods);
                merge_raw_entries(pt.conformance_methods, ept.conformance_methods, valid_mods);
                merge_raw_entries(pt.conformance_homes, ept.conformance_homes, valid_mods);
                merge_raw_entries(pt.struct_interface_methods, ept.struct_interface_methods,
                                  valid_mods);
                merge_raw_entries(pt.const_for_reqs, ept.const_for_reqs, valid_mods);
                merge_raw_entries(pt.generic_edges, ept.generic_edges, valid_mods);
                merge_raw_entries(pt.static_assert_reqs, ept.static_assert_reqs, valid_mods);
            }
        }
    }

    // 5. Assemble final binary file:
    //    [48B header (magic + version + flags + MAC)]
    //    [context_digest (32B) + manifest_digest (32B) + prog_offset (4B) + prog_size (4B)]
    //    [unit_index_table]
    //    [program_tables_blob]
    //    [unit source_bytes & blob_bytes ...]
    const std::string prog_blob = encode_program_tables(pt);
    std::vector<UnitRecord*> ordered;
    ordered.reserve(merged_units.size());
    std::vector<StdSnapshotUnitIndex> manifest_units;
    manifest_units.reserve(merged_units.size());
    for (auto& [_, rec] : merged_units) {
        ordered.push_back(&rec);
        manifest_units.push_back(rec.index);
    }
    std::map<std::pair<std::string, std::string>, StdSnapshotExportRoute> merged_routes;
    if (program.snapshot_hydration) {
        for (const auto& route : program.snapshot_hydration->export_routes) {
            if (merged_units.contains(route.target_module) && !route.hops.empty() &&
                route.hops.size() <= std_snapshot_max_export_hops) {
                merged_routes.insert_or_assign({route.from_module, route.symbol_name}, route);
            }
        }
    }
    if (existing_to_merge) {
        for (const auto& route : existing_to_merge->export_routes) {
            if (merged_units.contains(route.target_module) && !route.hops.empty() &&
                route.hops.size() <= std_snapshot_max_export_hops) {
                merged_routes.try_emplace({route.from_module, route.symbol_name}, route);
            }
        }
    }
    std::vector<StdSnapshotExportRoute> ordered_routes;
    ordered_routes.reserve(std::min(merged_routes.size(), std_snapshot_max_export_routes));
    for (auto& [_, route] : merged_routes) {
        if (ordered_routes.size() >= std_snapshot_max_export_routes) {
            break;
        }
        ordered_routes.push_back(std::move(route));
    }

    const Digest manifest_digest = compute_manifest_digest(manifest_units, ordered_routes);

    // Compute exact index table size first using fixed-width u32 offsets so offsets are known!
    auto build_index_body = [&](uint32_t prog_off,
                                const std::vector<std::pair<uint32_t, uint32_t>>& src_offs,
                                const std::vector<std::pair<uint32_t, uint32_t>>& blob_offs) {
        BinWriter w;
        w.bytes(context_digest.data(), hash_size);
        w.bytes(manifest_digest.data(), hash_size);
        w.u32(prog_off);
        w.u32(static_cast<uint32_t>(prog_blob.size()));
        w.varu(ordered.size());
        for (size_t i = 0; i < ordered.size(); ++i) {
            const auto& idx = ordered[i]->index;
            w.raw_str(idx.module_name);
            write_source_stamp(w, idx);
            w.varu(idx.dep_modules.size());
            for (const auto& d : idx.dep_modules) {
                w.raw_str(d);
            }
            w.u32(src_offs[i].first);
            w.u32(src_offs[i].second);
            w.u32(blob_offs[i].first);
            w.u32(blob_offs[i].second);
        }
        w.varu(ordered_routes.size());
        for (const auto& route : ordered_routes) {
            w.raw_str(route.from_module);
            w.raw_str(route.symbol_name);
            w.raw_str(route.target_module);
            w.raw_str(route.target_symbol);
            w.varu(route.hops.size());
            for (const auto& hop : route.hops) {
                w.raw_str(hop.module_name);
                write_source_stamp(w, hop);
                w.u32(hop.source_size);
            }
        }
        return std::move(w.buf);
    };

    std::vector<std::pair<uint32_t, uint32_t>> src_offs(ordered.size(), {0, 0});
    std::vector<std::pair<uint32_t, uint32_t>> blob_offs(ordered.size(), {0, 0});
    const std::string dry_index = build_index_body(0, src_offs, blob_offs);

    uint64_t cursor = std_snapshot_header_bytes + dry_index.size();
    if (cursor + prog_blob.size() > std_snapshot_max_bytes) {
        return fail_snap("prog_blob_too_big");
    }
    const auto prog_off = static_cast<uint32_t>(cursor);
    cursor += prog_blob.size();
    for (size_t i = 0; i < ordered.size(); ++i) {
        const auto ssz = ordered[i]->source_bytes.size();
        const auto bsz = ordered[i]->blob_bytes.size();
        if (cursor + ssz + bsz > std_snapshot_max_bytes) {
            return fail_snap("unit_blob_too_big");
        }
        src_offs[i] = {static_cast<uint32_t>(cursor), static_cast<uint32_t>(ssz)};
        cursor += ssz;
        blob_offs[i] = {static_cast<uint32_t>(cursor), static_cast<uint32_t>(bsz)};
        cursor += bsz;
    }
    const std::string final_index = build_index_body(prog_off, src_offs, blob_offs);
    if (final_index.size() != dry_index.size()) {
        return fail_snap("index_size_drift");
    }

    std::string out;
    out.reserve(static_cast<size_t>(cursor));
    out.append(std_snapshot_magic, sizeof(std_snapshot_magic));
    append_u32_le(out, std_snapshot_version);
    append_u32_le(out, 0u);
    out.append(hash_size, '\0'); // MAC placeholder at bytes 16..47
    out.append(final_index);
    out.append(prog_blob);
    for (const auto* rec : ordered) {
        out.append(rec->source_bytes);
        out.append(rec->blob_bytes);
    }
    if (out.size() > std_snapshot_max_bytes) {
        return std::nullopt;
    }

    const Digest mac =
        compute_snapshot_mac(secret, std::string_view(out.data(), 16),
                             std::string_view(out.data() + std_snapshot_header_bytes,
                                              out.size() - std_snapshot_header_bytes));
    std::memcpy(out.data() + 16, mac.data(), hash_size);
    return out;
}

std::optional<std::string> serialize_std_snapshot(const Digest& secret,
                                                  const Digest& context_digest,
                                                  const Program& program, const fs::path& std_root,
                                                  const StdSnapshot* existing_to_merge) {
    if (!program.phases_complete || !program.borrows_checked || program.units.empty() ||
        program.units[0]->shipped_std || std_root.empty()) {
        return std::nullopt;
    }
    const PtrLookup ptrs = PtrLookup::build(program);
    std::vector<size_t> std_unit_indices;
    for (size_t i = 1; i < program.units.size(); ++i) {
        if (program.units[i]->shipped_std) {
            std_unit_indices.push_back(i);
        }
    }
    return serialize_snapshot_impl(secret, context_digest, program, std_root, ptrs,
                                   std_unit_indices, existing_to_merge, false);
}

Digest package_snapshot_context_digest(std::string_view summary_context,
                                       std::string_view package_id, const fs::path& package_root,
                                       const std::vector<PackageSnapshotDep>& upstream_deps) {
    Hasher h;
    h.update(pkg_snapshot_ctx_domain);
    h.update(std::to_string(std_snapshot_version)).update("\n");
    h.update(std::to_string(pkg_snapshot_version)).update("\n");
    h.update(std::to_string(summary_context.size()))
        .update(":")
        .update(summary_context)
        .update("\n");
    h.update(std::to_string(package_id.size())).update(":").update(package_id).update("\n");
    const std::string root_str = package_root.generic_string();
    h.update(std::to_string(root_str.size())).update(":").update(root_str).update("\n");
    if (strict_capability_promises_enabled()) {
        h.update("strict_cap_promises=1\n");
    }
    const Digest surface_ctx = package_surface_context_digest(Digest{}, summary_context, package_id,
                                                              package_root, upstream_deps);
    h.update(surface_ctx.data(), surface_ctx.size());
    return h.digest();
}

bool package_inputs_fresh(const PackageSnapshot& snapshot, const fs::path& root,
                          const fs::path& package_root, int64_t now_ns,
                          std::unordered_map<std::string, Digest>& verified) {
    auto fresh = [&](const PackageSourceInput& input, const fs::path& base) {
        FileStatMeta stat{};
        return !base.empty() &&
               verify_std_snapshot_file_fresh(
                   input.source_blake3, input.stat, static_cast<uint32_t>(input.stat.size),
                   input.stored_at_ns, base / input.rel_path, now_ns, stat);
    };
    for (const auto& input : snapshot.facade_inputs) {
        if (!fresh(input, package_root)) {
            return false;
        }
    }
    for (const auto& input : snapshot.std_inputs) {
        if (auto it = verified.find(input.rel_path); it != verified.end()) {
            if (!digest_equal(it->second, input.source_blake3)) {
                return false;
            }
            continue;
        }
        if (!fresh(input, root)) {
            return false;
        }
        verified.emplace(input.rel_path, input.source_blake3);
    }
    return true;
}

std::optional<std::string> serialize_package_snapshot(
    const Digest& secret, const Digest& context_digest, std::string_view package_id,
    const fs::path& package_root, const SplitSurfaceHash& package_surface,
    const std::vector<PackageSnapshotDep>& upstream_deps, const Program& program) {
    if (!program.phases_complete || !program.borrows_checked || program.units.empty() ||
        package_id.empty() || package_root.empty() ||
        upstream_deps.size() > pkg_snapshot_max_deps) {
        return std::nullopt;
    }
    std::vector<PackageSnapshotDep> sorted_deps = upstream_deps;
    std::sort(sorted_deps.begin(), sorted_deps.end(),
              [](const PackageSnapshotDep& a, const PackageSnapshotDep& b) {
                  return a.package_id < b.package_id;
              });
    for (size_t i = 0; i < sorted_deps.size(); ++i) {
        if (sorted_deps[i].package_id.empty() ||
            !valid_surface_mask(sorted_deps[i].consumed_mask) ||
            sorted_deps[i].package_id == package_id ||
            (i > 0 && sorted_deps[i - 1].package_id == sorted_deps[i].package_id)) {
            return std::nullopt;
        }
    }

    std::unordered_set<size_t> owned_set;
    std::vector<size_t> owned_indices;
    for (size_t i = 0; i < program.units.size(); ++i) {
        const auto& u = *program.units[i];
        if (!u.shipped_std && u.package_id == package_id) {
            owned_set.insert(i);
            owned_indices.push_back(i);
        }
    }
    if (owned_indices.empty()) {
        return std::nullopt;
    }

    const PtrLookup ptrs = PtrLookup::build_filtered(program, owned_set, true);
    const auto inner_bundle = serialize_snapshot_impl(secret, context_digest, program, package_root,
                                                      ptrs, owned_indices, nullptr, true);
    if (!inner_bundle || inner_bundle->size() > std_snapshot_max_bytes) {
        if (EnvironmentValue("AGNI_INTERNAL_TRACE_PKG_SNAP") == std::optional<std::string>("1")) {
            std::fprintf(stderr, "[pkg-snap] serialize_snapshot_impl failed for %.*s (ok=%d)\n",
                         static_cast<int>(package_id.size()), package_id.data(),
                         inner_bundle ? 1 : 0);
        }
        return std::nullopt;
    }

    // A cached package can carry a concrete enum whose generic parameter
    // refers to a byte offset in a std unit. Even a private edit can shift
    // that offset. Include transitively loaded sources and bypassed facades.
    const auto& std_root = shipped_std_root();
    if (std_root.empty()) {
        return std::nullopt;
    }
    std::map<std::string, PackageSourceInput> std_inputs, facade_inputs;
    const int64_t stored = std_snapshot_now_ns();
    auto add_input = [&](auto& inputs, const fs::path& base, const fs::path& path,
                         std::string_view text, std::optional<FileStatMeta> stat) {
        const std::string rel = path.lexically_relative(base).generic_string();
        if (!valid_export_rel_path(rel) || text.size() > std::numeric_limits<uint32_t>::max()) {
            return false;
        }
        Hasher hash;
        hash.update(text);
        const Digest digest = hash.digest();
        if (const auto prev = inputs.find(rel); prev != inputs.end()) {
            return digest_equal(digest, prev->second.source_blake3);
        }
        // Only metadata captured with the source may authorize a stat-only hit.
        // Facades retained as embedded bytes have no such read-time metadata.
        const int64_t stamp_time = stat ? stored : 0;
        if (!stat) {
            stat = query_file_stat(path);
        }
        if (!stat || stat->size != text.size()) {
            return false;
        }
        inputs.emplace(rel, PackageSourceInput{rel, digest, *stat, stamp_time});
        return inputs.size() <= std_snapshot_max_units;
    };
    for (const auto& u : program.units) {
        if (u->shipped_std && (!u->source || !add_input(std_inputs, std_root, u->source->path,
                                                        u->source->text, u->read_stat))) {
            return std::nullopt;
        }
        for (const auto& file : u->embedded) {
            const auto rel = fs::path(file.path).lexically_relative(std_root);
            if (!rel.empty() && *rel.begin() != "..") {
                if (!add_input(std_inputs, std_root, file.path, file.bytes, std::nullopt)) {
                    return std::nullopt;
                }
            } else if (u->package_id == package_id &&
                       !add_input(facade_inputs, package_root, file.path, file.bytes,
                                  std::nullopt)) {
                // Never publish a package with an unbound re-export.
                return std::nullopt;
            }
        }
    }

    BinWriter pw;
    pw.raw_str(package_id);
    pw.bytes(package_surface.decl.data(), hash_size);
    pw.bytes(package_surface.layout.data(), hash_size);
    pw.bytes(package_surface.borrow_export.data(), hash_size);
    pw.bytes(package_surface.inline_body.data(), hash_size);
    pw.varu(sorted_deps.size());
    for (const auto& dep : sorted_deps) {
        pw.raw_str(dep.package_id);
        pw.bytes(dep.surface_key.data(), hash_size);
        pw.u8(dep.consumed_mask);
        pw.u8(dep.replace_bit ? 1u : 0u);
        pw.bytes(dep.surface.decl.data(), hash_size);
        pw.bytes(dep.surface.layout.data(), hash_size);
        pw.bytes(dep.surface.borrow_export.data(), hash_size);
        pw.bytes(dep.surface.inline_body.data(), hash_size);
    }
    for (const auto* inputs : {&std_inputs, &facade_inputs}) {
        pw.varu(inputs->size());
        for (const auto& [_, input] : *inputs) {
            write_source_stamp(pw, input);
        }
    }
    pw.u32(static_cast<uint32_t>(inner_bundle->size()));
    pw.bytes(inner_bundle->data(), inner_bundle->size());
    if (pw.failed || std_snapshot_header_bytes + pw.buf.size() > std_snapshot_max_bytes) {
        return std::nullopt;
    }

    std::string out;
    out.reserve(std_snapshot_header_bytes + pw.buf.size());
    out.append(pkg_snapshot_magic, sizeof(pkg_snapshot_magic));
    append_u32_le(out, pkg_snapshot_version);
    append_u32_le(out, 0u);
    out.append(hash_size, '\0');
    out.append(pw.buf);

    Hasher mh(secret);
    mh.update(pkg_snapshot_mac_domain)
        .update(std::string_view(out.data(), 16))
        .update(std::string_view(out.data() + std_snapshot_header_bytes,
                                 out.size() - std_snapshot_header_bytes));
    const Digest mac = mh.digest();
    std::memcpy(out.data() + 16, mac.data(), hash_size);
    return out;
}

std::optional<PackageSnapshot> parse_package_snapshot(const Digest& secret,
                                                      std::string_view expected_package_id,
                                                      const Digest& expected_context_digest,
                                                      std::string bytes, size_t max_bytes) {
    max_bytes = std::min(max_bytes, std_snapshot_max_bytes);
    if (bytes.size() < std_snapshot_header_bytes || bytes.size() > max_bytes ||
        std::memcmp(bytes.data(), pkg_snapshot_magic, sizeof(pkg_snapshot_magic)) != 0) {
        return std::nullopt;
    }
    const uint32_t version = read_u32_le_raw(bytes.data() + 8);
    const uint32_t flags = read_u32_le_raw(bytes.data() + 12);
    if (version != pkg_snapshot_version || flags != 0) {
        return std::nullopt;
    }
    Digest recorded_mac{};
    std::memcpy(recorded_mac.data(), bytes.data() + 16, hash_size);
    const std::string_view header16(bytes.data(), 16);
    const std::string_view payload(bytes.data() + std_snapshot_header_bytes,
                                   bytes.size() - std_snapshot_header_bytes);
    Hasher mh(secret);
    mh.update(pkg_snapshot_mac_domain).update(header16).update(payload);
    if (!digest_equal(recorded_mac, mh.digest())) {
        return std::nullopt;
    }

    BinReader r(payload.data(), payload.size());
    PackageSnapshot snap;
    snap.package_id = r.raw_str();
    if (r.failed || snap.package_id.empty() ||
        (!expected_package_id.empty() && snap.package_id != expected_package_id)) {
        return std::nullopt;
    }
    if (!r.read_bytes(snap.package_surface.decl.data(), hash_size) ||
        !r.read_bytes(snap.package_surface.layout.data(), hash_size) ||
        !r.read_bytes(snap.package_surface.borrow_export.data(), hash_size) ||
        !r.read_bytes(snap.package_surface.inline_body.data(), hash_size)) {
        return std::nullopt;
    }
    const size_t dep_count = r.count(pkg_snapshot_max_deps, 130);
    if (r.failed) {
        return std::nullopt;
    }
    snap.upstream_deps.resize(dep_count);
    for (size_t i = 0; i < dep_count; ++i) {
        auto& dep = snap.upstream_deps[i];
        dep.package_id = r.raw_str();
        if (!r.read_bytes(dep.surface_key.data(), hash_size)) {
            return std::nullopt;
        }
        dep.consumed_mask = r.u8();
        const uint8_t rep_byte = r.u8();
        if (!r.read_bytes(dep.surface.decl.data(), hash_size) ||
            !r.read_bytes(dep.surface.layout.data(), hash_size) ||
            !r.read_bytes(dep.surface.borrow_export.data(), hash_size) ||
            !r.read_bytes(dep.surface.inline_body.data(), hash_size)) {
            return std::nullopt;
        }
        if (r.failed || dep.package_id.empty() || dep.package_id == snap.package_id ||
            !valid_surface_mask(dep.consumed_mask) || (rep_byte != 0 && rep_byte != 1) ||
            (i > 0 && !(snap.upstream_deps[i - 1].package_id < dep.package_id))) {
            return std::nullopt;
        }
        dep.replace_bit = (rep_byte == 1);
    }
    for (auto* inputs : {&snap.std_inputs, &snap.facade_inputs}) {
        const size_t count = r.count(std_snapshot_max_units, hash_size + 57);
        if (r.failed) {
            return std::nullopt;
        }
        (*inputs).resize(count);
        for (size_t i = 0; i < count; ++i) {
            auto& file = (*inputs)[i];
            if (!read_source_stamp(r, file) ||
                file.stat.size > std::numeric_limits<uint32_t>::max() ||
                (i > 0 && (*inputs)[i - 1].rel_path >= file.rel_path)) {
                return std::nullopt;
            }
        }
    }
    const uint32_t bundle_size = r.u32();
    if (r.failed || bundle_size < std_snapshot_header_bytes || bundle_size != r.remaining()) {
        return std::nullopt;
    }
    std::string bundle_bytes(bundle_size, '\0');
    if (!r.read_bytes(bundle_bytes.data(), bundle_size) || r.failed || r.remaining() != 0) {
        return std::nullopt;
    }
    auto parsed_bundle =
        parse_std_snapshot(secret, expected_context_digest, std::move(bundle_bytes), max_bytes);
    if (!parsed_bundle) {
        return std::nullopt;
    }
    snap.bundle = std::move(*parsed_bundle);
    return snap;
}

std::optional<PackageSnapshot> read_package_snapshot(const Digest& secret,
                                                     std::string_view expected_package_id,
                                                     const Digest& expected_context_digest,
                                                     const fs::path& file, size_t max_bytes) {
    max_bytes = std::min(max_bytes, std_snapshot_max_bytes);
    if (daemon_is_server_process()) {
        PackageSnapshotLookup lookup;
        if (daemon_lookup_package_snapshot(file, secret, expected_package_id,
                                           expected_context_digest, max_bytes, lookup)) {
            return std::move(lookup.snapshot);
        }
        std::optional<FileStatMeta> pre_stat = lookup.stat;
        std::optional<std::string> raw = std::move(lookup.fresh_bytes);
        std::optional<Digest> disk_digest = lookup.fresh_digest;
        std::optional<FileStatMeta> post_stat = lookup.stat;
        if (!raw) {
            pre_stat = query_file_stat(file);
            raw = read_regular_cache_file(file, "package snapshot file", max_bytes);
            if (!raw) {
                return std::nullopt;
            }
            post_stat = query_file_stat(file);
            disk_digest = hash_bytes(*raw);
        } else if (!disk_digest) {
            disk_digest = hash_bytes(*raw);
        }
        auto parsed = parse_package_snapshot(secret, expected_package_id, expected_context_digest,
                                             std::move(*raw), max_bytes);
        if (parsed && pre_stat && post_stat && *pre_stat == *post_stat && disk_digest) {
            daemon_store_package_snapshot(file, secret, expected_package_id,
                                          expected_context_digest, *post_stat, *disk_digest,
                                          *parsed);
        }
        return parsed;
    }
    const auto raw = read_regular_cache_file(file, "package snapshot file", max_bytes);
    if (!raw) {
        return std::nullopt;
    }
    return parse_package_snapshot(secret, expected_package_id, expected_context_digest, *raw,
                                  max_bytes);
}

bool write_package_snapshot(const fs::path& dir, std::string_view filename,
                            const std::string& bytes) {
    return write_regular_cache_file(dir, filename, "package snapshot", bytes);
}

size_t hydrate_package_snapshot_program(
    Program& program, const PackageSnapshot& snapshot,
    const std::unordered_map<std::string, std::pair<SplitSurfaceHash, bool>>& upstream_states,
    bool require_surface_match) {
    if (snapshot.package_id.empty()) {
        return 0;
    }
    if (!upstream_states.empty() || (require_surface_match && !snapshot.upstream_deps.empty())) {
        if (!package_snapshot_deps_match(snapshot.upstream_deps, upstream_states)) {
            for (auto& u : program.units) {
                if (u && !u->shipped_std && u->package_id == snapshot.package_id) {
                    u->snapshot_hydrated = false;
                }
            }
            return 0;
        }
    }
    return hydrate_snapshot_impl(program, snapshot.bundle, snapshot.package_id, true);
}

bool hydrate_package_snapshot_units(
    const PackageSnapshot& snapshot, const fs::path& package_root, Program& program,
    const std::unordered_map<std::string, std::pair<SplitSurfaceHash, bool>>& upstream_states,
    bool require_surface_match, int64_t now_ns) {
    std::unordered_map<std::string, Digest> verified_std;
    const auto& std_root = shipped_std_root();
    if (snapshot.package_id.empty() || snapshot.bundle.units.empty() || std_root.empty() ||
        !package_inputs_fresh(snapshot, std_root, package_root, now_ns, verified_std)) {
        return false;
    }
    const size_t base_units = program.units.size();
    const size_t base_order = program.order.size();
    auto prev_hydration = program.snapshot_hydration;
    auto rollback = [&]() -> bool {
        program.units.resize(base_units);
        program.order.resize(base_order);
        program.snapshot_hydration = std::move(prev_hydration);
        program.has_snapshot_hydrated =
            std::any_of(program.units.begin(), program.units.end(),
                        [](const auto& u) { return u && u->snapshot_hydrated; });
        return false;
    };

    auto hydration = std::make_shared<StdSnapshotHydration>();
    hydration->unit_fixups.resize(base_units + snapshot.bundle.units.size());
    if (prev_hydration) {
        hydration->export_routes = prev_hydration->export_routes;
    }
    std::set<std::tuple<std::string, std::string, std::string, std::string>> seen_routes;
    for (const auto& route : hydration->export_routes) {
        seen_routes.emplace(route.from_module, route.symbol_name, route.target_module,
                            route.target_symbol);
    }
    for (const auto& route : snapshot.bundle.export_routes) {
        if (seen_routes
                .emplace(route.from_module, route.symbol_name, route.target_module,
                         route.target_symbol)
                .second) {
            hydration->export_routes.push_back(route);
        }
    }

    StringUnorderedMap<size_t> by_mod;
    for (size_t i = 0; i < base_units; ++i) {
        if (program.units[i] && !program.units[i]->module.name.empty()) {
            by_mod.try_emplace(program.units[i]->module.name, i);
        }
    }

    for (size_t si = 0; si < snapshot.bundle.units.size(); ++si) {
        const auto& u_idx = snapshot.bundle.units[si];
        if (!valid_export_rel_path(u_idx.rel_path)) {
            return rollback();
        }
        const fs::path full_path =
            package_root.empty() ? fs::path(u_idx.rel_path) : (package_root / u_idx.rel_path);
        if (!package_root.empty()) {
            FileStatMeta dummy{};
            if (!verify_std_snapshot_unit_fresh(u_idx, full_path, now_ns, dummy)) {
                return rollback();
            }
        }
        auto unit = std::make_unique<Unit>();
        unit->storage = std::make_unique<Source>();
        unit->source = unit->storage.get();
        unit->package_id = snapshot.package_id;
        unit->runtime_path = u_idx.runtime_path;
        unit->shipped_std = false;
        unit->snapshot_hydrated = true;

        StdSnapshotUnitFixups fixups;
        if (!snapshot.bundle.decode_unit(si, full_path, *unit->source, unit->module,
                                         unit->inactive_spans, fixups)) {
            return rollback();
        }
        const size_t new_idx = program.units.size();
        by_mod[unit->module.name] = new_idx;
        hydration->unit_fixups[new_idx] = std::move(fixups);
        program.units.push_back(std::move(unit));
    }

    for (size_t si = 0; si < snapshot.bundle.units.size(); ++si) {
        const size_t idx = base_units + si;
        auto& u = *program.units[idx];
        for (const auto& imp : u.module.imports) {
            if (const auto it = by_mod.find(imp.path); it != by_mod.end()) {
                u.imports.emplace(imp.path, it->second);
            }
        }
        for (const auto& dep_mod : snapshot.bundle.units[si].dep_modules) {
            if (const auto it = by_mod.find(dep_mod); it != by_mod.end()) {
                u.imports.try_emplace(dep_mod, it->second);
            }
        }
    }

    // Topological post-order across decoded package units.
    std::vector<uint8_t> vis(snapshot.bundle.units.size(), 0);
    auto dfs = [&](auto& self, size_t si) -> bool {
        if (vis[si] == 2) {
            return true;
        }
        if (vis[si] == 1) {
            return false;
        }
        vis[si] = 1;
        for (const auto& dep_mod : snapshot.bundle.units[si].dep_modules) {
            if (const auto s_opt = snapshot.bundle.find_module(dep_mod)) {
                if (!self(self, *s_opt)) {
                    return false;
                }
            }
        }
        vis[si] = 2;
        program.order.push_back(base_units + si);
        return true;
    };
    for (size_t si = 0; si < snapshot.bundle.units.size(); ++si) {
        if (!dfs(dfs, si)) {
            return rollback();
        }
    }

    program.snapshot_hydration = std::move(hydration);
    const size_t hydrated =
        hydrate_package_snapshot_program(program, snapshot, upstream_states, require_surface_match);
    if (hydrated != snapshot.bundle.units.size()) {
        return rollback();
    }
    return true;
}

namespace {

bool is_pkg_exported_name(const Module& m, bool public_symbol, std::string_view name) {
    return public_symbol && !m.is_pkg_only(name);
}

bool is_pkg_exported_fn(const Module& m, const Function& f) {
    return (f.public_symbol && !m.is_pkg_only(f.name)) || f.conformance_statement.has_value();
}

void write_fn_decl_signature(BinWriter& w, AstWriter& aw, const Function& f) {
    w.str(f.name);
    w.str(f.link_name);
    aw.write_builtin_anns(f.annotations);
    aw.write_user_anns(f.user_annotations);
    w.str(f.inline_hint);
    w.str(f.destructor_target);
    w.u8(static_cast<uint8_t>(f.abi));
    w.vari(f.dyn_slot);
    uint64_t flags = 0;
    auto set_bit = [&](unsigned bit, bool v) {
        if (v) {
            flags |= (uint64_t{1} << bit);
        }
    };
    set_bit(0, f.c_variadic);
    set_bit(1, f.public_symbol);
    set_bit(2, f.receiver);
    set_bit(3, f.unsafe_function);
    set_bit(4, f.const_fn);
    set_bit(5, f.const_ready);
    set_bit(6, f.never_result);
    set_bit(7, f.async_function);
    set_bit(9, f.default_body_template);
    set_bit(10, f.has_default_body);
    w.u8(static_cast<uint8_t>(f.c_abi));
    w.varu(flags);
    aw.write_generic_params(f.generics);
    aw.write_generic_params(f.owner_bounds);
    w.varu(f.owner_generics);
    aw.write_opt_type(f.method_type);
    w.b(f.conformance_statement.has_value());
    if (f.conformance_statement) {
        w.varu(*f.conformance_statement);
    }
    aw.write_opt_type(f.receiver_path);
    aw.write_opt_type(f.conformance_qualifier);
    aw.write_iface_ref(f.bound_interface);
    aw.write_iface_ref(f.dyn_interface);
    aw.write_type(f.result);
    w.varu(f.parameters.size());
    for (const auto& p : f.parameters) {
        w.str(p.name);
        aw.write_type(p.type);
        w.b(p.mutable_binding);
        w.b(p.raw_address);
        w.b(p.params);
        w.b(p.pinning);
    }
    aw.write_target_preds(f.target_conditions);
}

void write_fn_borrow_surface(BinWriter& w, AstWriter& aw, const Function& f) {
    w.str(f.name);
    w.str(f.borrow_from);
    w.varu(f.borrow_from_fields.size());
    for (const auto& s : f.borrow_from_fields) {
        w.str(s);
    }
    w.varu(f.borrow_field.size());
    for (const size_t x : f.borrow_field) {
        w.varu(x);
    }
    w.b(f.borrow_source.has_value());
    if (f.borrow_source) {
        w.varu(*f.borrow_source);
    }
    w.varu(f.borrow_from_more.size());
    for (const auto& s : f.borrow_from_more) {
        w.str(s);
    }
    w.b(f.borrow_sources_more != nullptr);
    if (f.borrow_sources_more) {
        w.varu(f.borrow_sources_more->size());
        for (const size_t x : *f.borrow_sources_more) {
            w.varu(x);
        }
    }
    w.varu(f.receiver_view_entries.size());
    for (const auto& s : f.receiver_view_entries) {
        w.str(s);
    }
    aw.write_receiver_view(f.exported_receiver_view);
    aw.write_receiver_view(f.inferred_receiver_view);
    aw.write_store_plan(f.store_into);
    uint16_t bflags = 0;
    if (f.borrow_carried) {
        bflags |= (1u << 0);
    }
    if (f.linear_consumer) {
        bflags |= (1u << 1);
    }
    if (f.fresh_loan) {
        bflags |= (1u << 2);
    }
    if (f.carried_view) {
        bflags |= (1u << 3);
    }
    if (f.store_result) {
        bflags |= (1u << 4);
    }
    if (f.scoped_spawn) {
        bflags |= (1u << 5);
    }
    if (f.scope_entry) {
        bflags |= (1u << 6);
    }
    w.u16(bflags);
    w.varu(f.replaces_parameters.size());
    for (const bool bit : f.replaces_parameters) {
        w.b(bit);
    }
}

void write_struct_layout_surface(BinWriter& w, AstWriter& aw, const Program& program,
                                 const Structure& s) {
    w.str(s.name);
    w.str(s.module_name);
    aw.write_type(s.type);
    aw.write_generic_params(s.generics);
    w.varu(s.fields.size());
    for (const auto& fld : s.fields) {
        aw.write_type(fld.type);
        aw.write_builtin_anns(fld.annotations);
    }
    uint32_t lflags = 0;
    auto set_bit = [&](unsigned bit, bool v) {
        if (v) {
            lflags |= (uint32_t{1} << bit);
        }
    };
    set_bit(0, s.c_layout);
    set_bit(1, s.c_union);
    set_bit(2, s.c_enum);
    set_bit(3, s.c_opaque);
    set_bit(4, s.ref_struct);
    set_bit(5, s.linear);
    set_bit(6, s.distinct);
    set_bit(7, s.not_copy);
    set_bit(8, s.promised_copy);
    set_bit(9, s.promised_plain);
    w.varu(lflags);
    aw.write_builtin_anns(s.annotations);
    if (program.nominal_layouts) {
        if (const auto it = program.nominal_layouts->find(s.type.name.str());
            it != program.nominal_layouts->end()) {
            w.b(true);
            w.varu(it->second.size);
            w.varu(it->second.align);
        } else {
            w.b(false);
        }
    }
    if (program.nominal_depths) {
        if (const auto it = program.nominal_depths->find(s.type.name.str());
            it != program.nominal_depths->end()) {
            w.b(true);
            w.varu(it->second);
        } else {
            w.b(false);
        }
    }
}

void write_enum_layout_surface(BinWriter& w, AstWriter& aw, const Program& program,
                               const Enumeration& e) {
    w.str(e.name);
    w.str(e.module_name);
    aw.write_type(e.type);
    aw.write_generic_params(e.generics);
    aw.write_opt_type(e.repr_type);
    w.b(e.ref_enum);
    w.b(e.linear);
    w.b(e.not_copy);
    w.b(e.promised_copy);
    w.b(e.promised_plain);
    w.varu(e.variants.size());
    for (const auto& v : e.variants) {
        w.str(v.name);
        w.b(v.inactive);
        w.b(v.wraps);
        w.b(v.has_discriminant);
        w.wide(v.discriminant_value);
        w.varu(v.fields.size());
        for (const auto& f : v.fields) {
            aw.write_type(f.type);
        }
    }
    if (program.nominal_layouts) {
        if (const auto it = program.nominal_layouts->find(e.type.name.str());
            it != program.nominal_layouts->end()) {
            w.b(true);
            w.varu(it->second.size);
            w.varu(it->second.align);
        } else {
            w.b(false);
        }
    }
    if (program.nominal_depths) {
        if (const auto it = program.nominal_depths->find(e.type.name.str());
            it != program.nominal_depths->end()) {
            w.b(true);
            w.varu(it->second);
        } else {
            w.b(false);
        }
    }
}

bool fn_contributes_inline_body(const Function& f) {
    return !f.inline_hint.empty() || f.const_fn || !f.generics.empty() || f.default_body_template ||
           f.has_default_body || f.async_function;
}

void scan_ast_deps(
    const Expr& e, const std::unordered_map<std::string, std::string>& mod_to_pkg,
    const std::unordered_map<std::string, std::string>& nominal_to_pkg,
    const std::unordered_map<std::string, std::pair<std::string, bool>>& link_to_pkg_inline,
    std::string_view self_pkg, std::unordered_map<std::string, uint8_t>& masks);

void scan_type_deps(const Type& t,
                    const std::unordered_map<std::string, std::string>& nominal_to_pkg,
                    std::string_view self_pkg, std::unordered_map<std::string, uint8_t>& masks,
                    bool by_value) {
    auto note_pkg = [&](std::string_view pkg, uint8_t bits) {
        if (!pkg.empty() && pkg != self_pkg) {
            masks[std::string(pkg)] |= bits;
        }
    };
    if (!t.name.empty()) {
        if (const auto it = nominal_to_pkg.find(t.name.str()); it != nominal_to_pkg.end()) {
            uint8_t bits = surface_facet_mask(SurfaceFacet::Decl);
            if (by_value) {
                bits |= surface_facet_mask(SurfaceFacet::Layout);
            }
            if (t.traits && t.traits->parametric) {
                bits |= surface_facet_mask(SurfaceFacet::Inline);
            }
            note_pkg(it->second, bits);
        }
    }
    const bool elem_by_value = by_value && !t.reference() && t.form != Type::Pointer;
    if (t.element) {
        scan_type_deps(*t.element, nominal_to_pkg, self_pkg, masks, elem_by_value);
    }
    if (t.error) {
        scan_type_deps(*t.error, nominal_to_pkg, self_pkg, masks, elem_by_value);
    }
    if (t.args) {
        for (const auto& a : *t.args) {
            scan_type_deps(a.type, nominal_to_pkg, self_pkg, masks, true);
        }
    }
    if (t.params) {
        for (const auto& p : *t.params) {
            scan_type_deps(p, nominal_to_pkg, self_pkg, masks, true);
        }
    }
}

void scan_stmt_deps(
    const Stmt& s, const std::unordered_map<std::string, std::string>& mod_to_pkg,
    const std::unordered_map<std::string, std::string>& nominal_to_pkg,
    const std::unordered_map<std::string, std::pair<std::string, bool>>& link_to_pkg_inline,
    std::string_view self_pkg, std::unordered_map<std::string, uint8_t>& masks) {
    if (s.annotation) {
        scan_type_deps(*s.annotation, nominal_to_pkg, self_pkg, masks, true);
    }
    scan_type_deps(s.type, nominal_to_pkg, self_pkg, masks, true);
    if (s.expr) {
        scan_ast_deps(*s.expr, mod_to_pkg, nominal_to_pkg, link_to_pkg_inline, self_pkg, masks);
    }
    if (s.condition) {
        scan_ast_deps(*s.condition, mod_to_pkg, nominal_to_pkg, link_to_pkg_inline, self_pkg,
                      masks);
    }
    if (s.place) {
        scan_ast_deps(*s.place, mod_to_pkg, nominal_to_pkg, link_to_pkg_inline, self_pkg, masks);
    }
    for (const auto& st : s.statements) {
        if (st) {
            scan_stmt_deps(*st, mod_to_pkg, nominal_to_pkg, link_to_pkg_inline, self_pkg, masks);
        }
    }
    if (s.body) {
        scan_stmt_deps(*s.body, mod_to_pkg, nominal_to_pkg, link_to_pkg_inline, self_pkg, masks);
    }
    if (s.otherwise) {
        scan_stmt_deps(*s.otherwise, mod_to_pkg, nominal_to_pkg, link_to_pkg_inline, self_pkg,
                       masks);
    }
    if (s.init) {
        scan_stmt_deps(*s.init, mod_to_pkg, nominal_to_pkg, link_to_pkg_inline, self_pkg, masks);
    }
    if (s.increment) {
        scan_stmt_deps(*s.increment, mod_to_pkg, nominal_to_pkg, link_to_pkg_inline, self_pkg,
                       masks);
    }
}

void scan_ast_deps(
    const Expr& e, const std::unordered_map<std::string, std::string>& mod_to_pkg,
    const std::unordered_map<std::string, std::string>& nominal_to_pkg,
    const std::unordered_map<std::string, std::pair<std::string, bool>>& link_to_pkg_inline,
    std::string_view self_pkg, std::unordered_map<std::string, uint8_t>& masks) {
    scan_type_deps(e.type, nominal_to_pkg, self_pkg, masks, e.is_place || e.layout_query);
    if (e.cast_type.present()) {
        scan_type_deps(e.cast_type.get(), nominal_to_pkg, self_pkg, masks, true);
    }
    if (e.type_args) {
        for (const auto& ta : *e.type_args) {
            scan_type_deps(ta.type, nominal_to_pkg, self_pkg, masks, true);
        }
    }
    if (e.layout_query && !e.type.name.empty()) {
        if (const auto it = nominal_to_pkg.find(e.type.name.str());
            it != nominal_to_pkg.end() && it->second != self_pkg) {
            masks[it->second] |= surface_facet_mask(SurfaceFacet::Layout);
        }
    }
    if (e.kind == Expr::Kind::Call || e.kind == Expr::Kind::MethodCall) {
        if (!e.link_name.empty()) {
            if (const auto lit = link_to_pkg_inline.find(e.link_name);
                lit != link_to_pkg_inline.end() && lit->second.first != self_pkg) {
                uint8_t bits = surface_facet_mask(SurfaceFacet::Decl) |
                               surface_facet_mask(SurfaceFacet::BorrowExport);
                if (lit->second.second) {
                    bits |= surface_facet_mask(SurfaceFacet::Inline);
                }
                masks[lit->second.first] |= bits;
            }
        }
        if (!e.type.name.empty()) {
            if (const auto it = nominal_to_pkg.find(e.type.name.str());
                it != nominal_to_pkg.end() && it->second != self_pkg) {
                masks[it->second] |= surface_facet_mask(SurfaceFacet::BorrowExport);
            }
        }
        if (e.instance_call && e.instance_call->generic &&
            !e.instance_call->generic->link_name.empty()) {
            if (const auto lit = link_to_pkg_inline.find(e.instance_call->generic->link_name);
                lit != link_to_pkg_inline.end() && lit->second.first != self_pkg) {
                masks[lit->second.first] |= surface_facet_mask(SurfaceFacet::Decl) |
                                            surface_facet_mask(SurfaceFacet::BorrowExport) |
                                            surface_facet_mask(SurfaceFacet::Inline);
            }
        }
        if (e.bound_interface && !e.bound_interface->module_name.empty()) {
            if (const auto mit = mod_to_pkg.find(e.bound_interface->module_name);
                mit != mod_to_pkg.end() && mit->second != self_pkg) {
                masks[mit->second] |= surface_facet_mask(SurfaceFacet::Decl) |
                                      surface_facet_mask(SurfaceFacet::BorrowExport);
            }
        }
        if (e.dyn_interface && !e.dyn_interface->module_name.empty()) {
            if (const auto mit = mod_to_pkg.find(e.dyn_interface->module_name);
                mit != mod_to_pkg.end() && mit->second != self_pkg) {
                masks[mit->second] |= surface_facet_mask(SurfaceFacet::Decl) |
                                      surface_facet_mask(SurfaceFacet::BorrowExport);
            }
        }
    }
    for (const auto& a : e.args) {
        if (a) {
            scan_ast_deps(*a, mod_to_pkg, nominal_to_pkg, link_to_pkg_inline, self_pkg, masks);
        }
    }
    if (e.count) {
        scan_ast_deps(*e.count, mod_to_pkg, nominal_to_pkg, link_to_pkg_inline, self_pkg, masks);
    }
    for (const auto& arm : e.arms) {
        if (!arm) {
            continue;
        }
        for (const auto& t : arm->types) {
            scan_type_deps(t, nominal_to_pkg, self_pkg, masks, true);
        }
        for (const auto& vp : arm->values) {
            if (vp.low) {
                scan_ast_deps(*vp.low, mod_to_pkg, nominal_to_pkg, link_to_pkg_inline, self_pkg,
                              masks);
            }
            if (vp.high) {
                scan_ast_deps(*vp.high, mod_to_pkg, nominal_to_pkg, link_to_pkg_inline, self_pkg,
                              masks);
            }
        }
        if (arm->guard) {
            scan_ast_deps(*arm->guard, mod_to_pkg, nominal_to_pkg, link_to_pkg_inline, self_pkg,
                          masks);
        }
        if (arm->expr) {
            scan_ast_deps(*arm->expr, mod_to_pkg, nominal_to_pkg, link_to_pkg_inline, self_pkg,
                          masks);
        }
        if (arm->body) {
            scan_stmt_deps(*arm->body, mod_to_pkg, nominal_to_pkg, link_to_pkg_inline, self_pkg,
                           masks);
        }
    }
}

// Reachability collector for `compute_package_split_surface`: collects private types, constants,
// and private inline/generic callees referenced by exported types, field defaults, or
// inline/generic/const bodies of `package_id`.
struct PkgReachState {
    std::unordered_map<std::string, std::pair<const Structure*, const Module*>> structs_by_name;
    std::unordered_map<std::string, std::pair<const Enumeration*, const Module*>> enums_by_name;
    std::unordered_map<std::string, std::pair<const Function*, const Module*>> fns_by_link;
    std::unordered_map<const Function*, const Module*> owned_fn_modules;
    std::unordered_map<std::string, std::pair<const Constant*, const Module*>> consts_by_link;
    std::unordered_set<const Structure*> visited_structs;
    std::unordered_set<const Enumeration*> visited_enums;
    std::unordered_set<const Function*> visited_fns;
    std::unordered_set<const Constant*> visited_consts;
    std::vector<const Structure*> extra_private_structs;
    std::vector<const Enumeration*> extra_private_enums;
    std::vector<const Function*> extra_private_fns;
    std::vector<const Constant*> extra_private_consts;

    void mark_type(const Type& t);
    void mark_fn(const Function* f, const Module* m = nullptr);
    void mark_const(const Constant* c, const Module* m);
    void mark_expr(const Expr& e);
    void mark_stmt(const Stmt& s);
    void mark_struct(const Structure* s, const Module* m = nullptr) {
        if (!s || !visited_structs.insert(s).second) {
            return;
        }
        const bool exported =
            m ? is_pkg_exported_name(*m, s->public_symbol, s->name) : s->public_symbol;
        if (!exported) {
            extra_private_structs.push_back(s);
        }
        for (const auto& f : s->fields) {
            mark_type(f.type);
        }
    }
    void mark_enum(const Enumeration* e, const Module* m = nullptr) {
        if (!e || !visited_enums.insert(e).second) {
            return;
        }
        const bool exported =
            m ? is_pkg_exported_name(*m, e->public_symbol, e->name) : e->public_symbol;
        if (!exported) {
            extra_private_enums.push_back(e);
        }
        if (e->repr_type) {
            mark_type(*e->repr_type);
        }
        for (const auto& v : e->variants) {
            for (const auto& f : v.fields) {
                mark_type(f.type);
            }
        }
    }
};

void PkgReachState::mark_const(const Constant* c, const Module* m) {
    if (!c || !visited_consts.insert(c).second) {
        return;
    }
    const bool exported =
        m ? is_pkg_exported_name(*m, c->public_symbol, c->name) : c->public_symbol;
    if (!exported && !c->name.starts_with("$default$")) {
        extra_private_consts.push_back(c);
    }
    mark_type(c->type);
    if (c->expr) {
        mark_expr(*c->expr);
    }
}

void PkgReachState::mark_type(const Type& t) {
    if (!t.name.empty()) {
        if (const auto sit = structs_by_name.find(t.name.str()); sit != structs_by_name.end()) {
            mark_struct(sit->second.first, sit->second.second);
        }
        if (const auto eit = enums_by_name.find(t.name.str()); eit != enums_by_name.end()) {
            mark_enum(eit->second.first, eit->second.second);
        }
    }
    if (t.element) {
        mark_type(*t.element);
    }
    if (t.error) {
        mark_type(*t.error);
    }
    if (t.args) {
        for (const auto& a : *t.args) {
            mark_type(a.type);
            if (a.value) {
                mark_expr(*a.value);
            }
        }
    }
    if (t.params) {
        for (const auto& p : *t.params) {
            mark_type(p);
        }
    }
    if (t.length_expr) {
        mark_expr(*t.length_expr);
    }
}

void PkgReachState::mark_fn(const Function* f, const Module* m) {
    if (!f || !visited_fns.insert(f).second) {
        return;
    }
    const bool exported =
        m ? is_pkg_exported_fn(*m, *f) : (f->public_symbol || f->conformance_statement.has_value());
    if (!exported) {
        extra_private_fns.push_back(f);
    }
    mark_type(f->result);
    for (const auto& p : f->parameters) {
        mark_type(p.type);
    }
    if (f->body) {
        mark_stmt(*f->body);
    }
    if (f->async_function && f->async_poll && f->async_poll->body) {
        mark_stmt(*f->async_poll->body);
    }
}

void PkgReachState::mark_expr(const Expr& e) {
    mark_type(e.type);
    if (e.cast_type.present()) {
        mark_type(e.cast_type.get());
    }
    if (e.type_args) {
        for (const auto& a : *e.type_args) {
            mark_type(a.type);
            if (a.value) {
                mark_expr(*a.value);
            }
        }
    }
    if (!e.link_name.empty()) {
        if (const auto fit = fns_by_link.find(e.link_name); fit != fns_by_link.end()) {
            mark_fn(fit->second.first, fit->second.second);
        }
        if (const auto cit = consts_by_link.find(e.link_name); cit != consts_by_link.end()) {
            mark_const(cit->second.first, cit->second.second);
        }
    }
    if (e.instance_call && e.instance_call->generic) {
        const Function* gen = e.instance_call->generic;
        if (!gen->link_name.empty()) {
            if (const auto fit = fns_by_link.find(gen->link_name); fit != fns_by_link.end()) {
                mark_fn(fit->second.first, fit->second.second);
            }
        } else if (const auto oit = owned_fn_modules.find(gen); oit != owned_fn_modules.end()) {
            mark_fn(gen, oit->second);
        }
    }
    for (const auto& a : e.args) {
        if (a) {
            mark_expr(*a);
        }
    }
    if (e.count) {
        mark_expr(*e.count);
    }
    for (const auto& arm : e.arms) {
        if (!arm) {
            continue;
        }
        for (const auto& t : arm->types) {
            mark_type(t);
        }
        for (const auto& vp : arm->values) {
            if (vp.low) {
                mark_expr(*vp.low);
            }
            if (vp.high) {
                mark_expr(*vp.high);
            }
        }
        if (arm->guard) {
            mark_expr(*arm->guard);
        }
        if (arm->expr) {
            mark_expr(*arm->expr);
        }
        if (arm->body) {
            mark_stmt(*arm->body);
        }
    }
}

void PkgReachState::mark_stmt(const Stmt& s) {
    if (s.annotation) {
        mark_type(*s.annotation);
    }
    mark_type(s.type);
    if (s.expr) {
        mark_expr(*s.expr);
    }
    if (s.condition) {
        mark_expr(*s.condition);
    }
    if (s.place) {
        mark_expr(*s.place);
    }
    for (const auto& st : s.statements) {
        if (st) {
            mark_stmt(*st);
        }
    }
    if (s.body) {
        mark_stmt(*s.body);
    }
    if (s.otherwise) {
        mark_stmt(*s.otherwise);
    }
    if (s.init) {
        mark_stmt(*s.init);
    }
    if (s.increment) {
        mark_stmt(*s.increment);
    }
}

} // namespace

SplitSurfaceHash compute_package_split_surface(const Program& program,
                                               std::string_view package_id) {
    std::unordered_set<size_t> owned_set;
    std::vector<size_t> owned_indices;
    for (size_t i = 0; i < program.units.size(); ++i) {
        const auto& u = *program.units[i];
        if (!u.shipped_std && u.package_id == package_id) {
            owned_set.insert(i);
            owned_indices.push_back(i);
        }
    }
    std::sort(owned_indices.begin(), owned_indices.end(), [&](size_t a, size_t b) {
        return program.units[a]->module.name < program.units[b]->module.name;
    });

    const PtrLookup ptrs = PtrLookup::build_filtered(program, owned_set, true);

    BinWriter dw;
    dw.skip_spans = true;
    AstWriter daw{dw, ptrs, true};

    BinWriter lw;
    lw.skip_spans = true;
    AstWriter law{lw, ptrs, true};

    BinWriter bw;
    bw.skip_spans = true;
    AstWriter baw{bw, ptrs, true};

    BinWriter iw;
    iw.skip_spans = true;
    iw.normalize_locals = true;
    AstWriter iaw{iw, ptrs, true};

    PkgReachState reach;
    std::unordered_map<std::string, const Constant*> pkg_default_consts;
    for (const size_t idx : owned_indices) {
        const auto& u = *program.units[idx];
        for (const auto& s : u.module.structures) {
            if (!s.type.name.empty()) {
                reach.structs_by_name.emplace(s.type.name.str(), std::pair{&s, &u.module});
            }
        }
        for (const auto& e : u.module.enumerations) {
            if (!e.type.name.empty()) {
                reach.enums_by_name.emplace(e.type.name.str(), std::pair{&e, &u.module});
            }
        }
        for (const auto& f : u.module.functions) {
            reach.owned_fn_modules.emplace(&f, &u.module);
            if (!f.link_name.empty()) {
                reach.fns_by_link.emplace(f.link_name, std::pair{&f, &u.module});
            }
        }
        for (const auto& c : u.module.constants) {
            if (!c.link_name.empty()) {
                reach.consts_by_link.emplace(c.link_name, std::pair{&c, &u.module});
            }
            if (c.name.starts_with("$default$")) {
                pkg_default_consts.emplace(u.module.name + "::" + c.name, &c);
            }
        }
    }

    for (const size_t idx : owned_indices) {
        const auto& u = *program.units[idx];
        const auto& m = u.module;
        dw.str(m.name);

        std::vector<const Import*> pub_imports;
        for (const auto& imp : m.imports) {
            if (imp.public_symbol) {
                pub_imports.push_back(&imp);
            }
        }
        dw.varu(pub_imports.size());
        for (const Import* imp : pub_imports) {
            dw.str(imp->path);
            dw.str(imp->alias);
            daw.write_target_preds(imp->target_conditions);
        }

        // 1. Structures (plus field defaults `$default$...`!)
        for (const auto& s : m.structures) {
            if (!is_pkg_exported_name(m, s.public_symbol, s.name)) {
                continue;
            }
            reach.mark_struct(&s, &m);
            dw.str(s.name);
            dw.str(s.module_name);
            daw.write_type(s.type);
            daw.write_generic_params(s.generics);
            bool has_private_fields = false;
            for (const auto& fld : s.fields) {
                if (fld.public_symbol && !fld.package_only) {
                    dw.b(true);
                    dw.str(fld.name);
                    daw.write_type(fld.type);
                    dw.b(fld.has_default);
                    daw.write_builtin_anns(fld.annotations);
                    daw.write_user_anns(fld.user_annotations);
                    if (fld.has_default) {
                        const auto dkey = m.name + "::" + default_constant_name(s.name, fld.name);
                        if (const auto cit = pkg_default_consts.find(dkey);
                            cit != pkg_default_consts.end() && cit->second) {
                            dw.b(true);
                            daw.write_type(cit->second->type);
                            dw.normalize_locals = true;
                            dw.local_sym_map.clear();
                            daw.write_opt_expr(cit->second->expr.get());
                            dw.local_sym_map.clear();
                            dw.normalize_locals = false;
                            iw.local_sym_map.clear();
                            iaw.write_opt_expr(cit->second->expr.get());
                            if (cit->second->expr) {
                                reach.mark_expr(*cit->second->expr);
                            }
                        } else {
                            dw.b(false);
                        }
                    }
                } else {
                    has_private_fields = true;
                }
            }
            dw.b(false);
            dw.b(has_private_fields);
            dw.b(s.c_layout);
            dw.b(s.c_union);
            dw.b(s.ref_struct);
            dw.b(s.linear);
            dw.b(s.distinct);
            dw.b(s.c_enum);
            dw.b(s.c_opaque);
            daw.write_builtin_anns(s.annotations);
            daw.write_user_anns(s.user_annotations);

            write_struct_layout_surface(lw, law, program, s);

            bw.str(s.name);
            uint16_t sb = 0;
            if (s.linear) {
                sb |= (1u << 0);
            }
            if (s.unsafe_share) {
                sb |= (1u << 1);
            }
            if (s.unsafe_transfer) {
                sb |= (1u << 2);
            }
            if (s.unsafe_reload_safe) {
                sb |= (1u << 3);
            }
            if (s.not_share) {
                sb |= (1u << 4);
            }
            if (s.not_transfer) {
                sb |= (1u << 5);
            }
            if (s.not_reload_safe) {
                sb |= (1u << 6);
            }
            if (s.not_copy) {
                sb |= (1u << 7);
            }
            if (s.promised_copy) {
                sb |= (1u << 8);
            }
            if (s.promised_plain) {
                sb |= (1u << 9);
            }
            bw.u16(sb);
            baw.write_fn_ref(s.destructor);
            baw.write_cap_formulas(s.cap_formulas);
        }

        // 2. Enumerations
        for (const auto& e : m.enumerations) {
            if (!is_pkg_exported_name(m, e.public_symbol, e.name)) {
                continue;
            }
            reach.mark_enum(&e, &m);
            dw.str(e.name);
            dw.str(e.module_name);
            daw.write_type(e.type);
            daw.write_opt_type(e.repr_type);
            daw.write_generic_params(e.generics);
            dw.b(e.ref_enum);
            dw.b(e.linear);
            dw.varu(e.variants.size());
            for (const auto& v : e.variants) {
                dw.str(v.name);
                dw.b(v.wraps);
                dw.b(v.inactive);
                dw.b(v.has_discriminant);
                dw.wide(v.discriminant_value);
                dw.varu(v.fields.size());
                for (const auto& f : v.fields) {
                    dw.str(f.name);
                    daw.write_type(f.type);
                }
                daw.write_user_anns(v.user_annotations);
            }
            daw.write_builtin_anns(e.annotations);
            daw.write_user_anns(e.user_annotations);

            write_enum_layout_surface(lw, law, program, e);

            bw.str(e.name);
            uint16_t eb = 0;
            if (e.linear) {
                eb |= (1u << 0);
            }
            if (e.unsafe_share) {
                eb |= (1u << 1);
            }
            if (e.unsafe_transfer) {
                eb |= (1u << 2);
            }
            if (e.unsafe_reload_safe) {
                eb |= (1u << 3);
            }
            if (e.not_share) {
                eb |= (1u << 4);
            }
            if (e.not_transfer) {
                eb |= (1u << 5);
            }
            if (e.not_reload_safe) {
                eb |= (1u << 6);
            }
            if (e.not_copy) {
                eb |= (1u << 7);
            }
            if (e.promised_copy) {
                eb |= (1u << 8);
            }
            if (e.promised_plain) {
                eb |= (1u << 9);
            }
            bw.u16(eb);
            baw.write_fn_ref(e.destructor);
            baw.write_cap_formulas(e.cap_formulas);
        }

        // 3. Interfaces
        for (const auto& iface : m.interfaces) {
            if (!is_pkg_exported_name(m, iface.public_symbol, iface.name)) {
                continue;
            }
            dw.str(iface.name);
            dw.str(iface.module_name);
            dw.b(iface.unsafe_interface);
            daw.write_generic_params(iface.generics);
            daw.write_builtin_anns(iface.annotations);
            dw.varu(iface.requirements.size());
            for (const auto& req : iface.requirements) {
                write_fn_decl_signature(dw, daw, req);
                write_fn_borrow_surface(bw, baw, req);
                reach.mark_type(req.result);
                for (const auto& p : req.parameters) {
                    reach.mark_type(p.type);
                }
                if (req.has_default_body && req.body) {
                    reach.mark_stmt(*req.body);
                    dw.normalize_locals = true;
                    dw.local_sym_map.clear();
                    daw.write_opt_stmt(req.body.get());
                    dw.local_sym_map.clear();
                    dw.normalize_locals = false;
                    iw.local_sym_map.clear();
                    iw.str(iface.name);
                    iw.str(req.name);
                    iaw.write_opt_stmt(req.body.get());
                }
            }
            dw.varu(iface.types.size());
            for (const auto& at : iface.types) {
                dw.str(at.name);
                daw.write_opt_type(at.type);
                dw.b(at.ref);
                daw.write_generic_params(at.bound);
            }
            dw.varu(iface.constants.size());
            for (const auto& ac : iface.constants) {
                dw.str(ac.name);
                daw.write_type(ac.type);
            }
        }

        // 4. Functions (exported signatures vs borrow contract vs inline/generic/const bodies)
        for (const auto& f : m.functions) {
            if (!is_pkg_exported_fn(m, f)) {
                continue;
            }
            write_fn_decl_signature(dw, daw, f);
            write_fn_borrow_surface(bw, baw, f);
            reach.mark_type(f.result);
            for (const auto& p : f.parameters) {
                reach.mark_type(p.type);
            }
            if (fn_contributes_inline_body(f)) {
                reach.visited_fns.insert(&f);
                if (f.body) {
                    reach.mark_stmt(*f.body);
                }
                if (f.async_function && f.async_poll && f.async_poll->body) {
                    reach.mark_stmt(*f.async_poll->body);
                }
                iw.local_sym_map.clear();
                iw.str(f.name);
                iw.str(f.inline_hint);
                iw.b(f.const_fn);
                iaw.write_generic_params(f.generics);
                iaw.write_opt_stmt(f.body.get());
                if (f.async_function && f.async_poll && f.async_poll->body) {
                    iaw.write_opt_stmt(f.async_poll->body.get());
                }
            }
        }

        // 5. Exported constants, aliases, statics
        for (const auto& c : m.constants) {
            if (!is_pkg_exported_name(m, c.public_symbol, c.name)) {
                continue;
            }
            reach.visited_consts.insert(&c);
            reach.mark_type(c.type);
            if (c.expr) {
                reach.mark_expr(*c.expr);
            }
            dw.str(c.name);
            dw.str(c.link_name);
            daw.write_type(c.type);
            iw.local_sym_map.clear();
            iw.str(c.name);
            iaw.write_opt_expr(c.expr.get());
        }
        for (const auto& al : m.aliases) {
            if (!is_pkg_exported_name(m, al.public_symbol, al.name)) {
                continue;
            }
            reach.mark_type(al.target);
            if (al.resolved) {
                reach.mark_type(*al.resolved);
            }
            dw.str(al.name);
            daw.write_type(al.target);
            daw.write_generic_params(al.generics);
            daw.write_opt_type(al.resolved);
        }
        for (const auto& g : m.globals) {
            if (g.is_static && is_pkg_exported_name(m, g.public_symbol, g.name)) {
                reach.mark_type(g.type);
                dw.str(g.name);
                dw.str(g.link_name);
                daw.write_type(g.type);
                dw.b(g.mutable_binding);
            }
        }
    }

    // Hash private types & private helpers reachable from exported generics/inlines/constants.
    std::sort(reach.extra_private_structs.begin(), reach.extra_private_structs.end(),
              [](const Structure* a, const Structure* b) {
                  return std::tie(a->module_name, a->name) < std::tie(b->module_name, b->name);
              });
    for (const Structure* s : reach.extra_private_structs) {
        write_struct_layout_surface(lw, law, program, *s);
        bw.str(s->module_name);
        bw.str(s->name);
        baw.write_cap_formulas(s->cap_formulas);
        iw.str(s->module_name);
        iw.str(s->name);
        iaw.write_type(s->type);
        iaw.write_generic_params(s->generics);
        for (const auto& fld : s->fields) {
            iw.str(fld.name);
            iaw.write_type(fld.type);
        }
    }
    std::sort(reach.extra_private_enums.begin(), reach.extra_private_enums.end(),
              [](const Enumeration* a, const Enumeration* b) {
                  return std::tie(a->module_name, a->name) < std::tie(b->module_name, b->name);
              });
    for (const Enumeration* e : reach.extra_private_enums) {
        write_enum_layout_surface(lw, law, program, *e);
        bw.str(e->module_name);
        bw.str(e->name);
        baw.write_cap_formulas(e->cap_formulas);
        iw.str(e->module_name);
        iw.str(e->name);
        iaw.write_type(e->type);
        iaw.write_generic_params(e->generics);
    }
    std::sort(reach.extra_private_fns.begin(), reach.extra_private_fns.end(),
              [](const Function* a, const Function* b) {
                  return std::tie(a->link_name, a->name) < std::tie(b->link_name, b->name);
              });
    for (const Function* f : reach.extra_private_fns) {
        write_fn_decl_signature(iw, iaw, *f);
        write_fn_borrow_surface(bw, baw, *f);
        iw.local_sym_map.clear();
        iaw.write_opt_stmt(f->body.get());
    }
    std::sort(reach.extra_private_consts.begin(), reach.extra_private_consts.end(),
              [](const Constant* a, const Constant* b) {
                  return std::tie(a->link_name, a->name) < std::tie(b->link_name, b->name);
              });
    for (const Constant* c : reach.extra_private_consts) {
        iw.str(c->name);
        iw.str(c->link_name);
        iaw.write_type(c->type);
        iw.local_sym_map.clear();
        iaw.write_opt_expr(c->expr.get());
    }

    // Include package-owned conformances in decl digest cleanly (sorted by key string).
    std::vector<std::string> conf_keys;
    for (const auto& [k, home] : program.conformance_homes) {
        const auto& [iface, target, args_text] = k;
        const auto mit = ptrs.mod_to_name.find(home);
        if (mit != ptrs.mod_to_name.end() && ptrs.std_modules.contains(mit->second)) {
            const auto iit = ptrs.iface_to_ref.find(iface);
            const std::string_view mod_name = iit != ptrs.iface_to_ref.end()
                                                  ? std::string_view(iit->second.module_name)
                                                  : std::string_view();
            const std::string_view iface_name =
                iface ? std::string_view(iface->name) : std::string_view();
            std::string entry_key;
            entry_key.reserve(mod_name.size() + iface_name.size() + target.size() +
                              args_text.size() + mit->second.size() + 5);
            entry_key.append(mod_name);
            entry_key.push_back('|');
            entry_key.append(iface_name);
            entry_key.push_back('|');
            entry_key.append(target);
            entry_key.push_back('|');
            entry_key.append(args_text);
            entry_key.append("|@");
            entry_key.append(mit->second);
            conf_keys.push_back(std::move(entry_key));
        }
    }
    std::sort(conf_keys.begin(), conf_keys.end());
    dw.varu(conf_keys.size());
    for (const auto& k : conf_keys) {
        dw.str(k);
    }

    const std::string decl_bytes = dw.finish_with_strings();
    const std::string layout_bytes = lw.finish_with_strings();
    const std::string borrow_bytes = bw.finish_with_strings();
    const std::string inline_bytes = iw.finish_with_strings();
    return compute_split_surface_hash(decl_bytes, layout_bytes, borrow_bytes, inline_bytes);
}

bool package_has_replace_bit(const Program& program, std::string_view package_id) {
    for (const auto& u : program.units) {
        if (!u || u->shipped_std || u->package_id != package_id) {
            continue;
        }
        for (const auto& f : u->module.functions) {
            if (!is_pkg_exported_fn(u->module, f)) {
                continue;
            }
            if (std::ranges::any_of(f.replaces_parameters, [](bool b) { return b; })) {
                return true;
            }
        }
    }
    return false;
}

std::optional<std::vector<PackageSnapshotDep>> compute_package_snapshot_deps(
    const Program& program, std::string_view package_id,
    const std::unordered_map<std::string, std::pair<SplitSurfaceHash, bool>>& upstream_states,
    const std::unordered_map<std::string, Digest>& upstream_surface_keys) {
    std::unordered_map<std::string, std::string> mod_to_pkg;
    std::unordered_map<std::string, std::string> nominal_to_pkg;
    std::unordered_map<std::string, const Function*> exported_fns;
    std::unordered_map<std::string, std::pair<std::string, bool>> link_to_pkg_inline;
    std::unordered_map<std::string, const Module*> mod_by_name;
    for (const auto& u : program.units) {
        if (!u || u->shipped_std || u->package_id.empty()) {
            continue;
        }
        mod_to_pkg.emplace(u->module.name, u->package_id);
        mod_by_name.emplace(u->module.name, &u->module);
        for (const auto& s : u->module.structures) {
            if (!s.type.name.empty()) {
                nominal_to_pkg.emplace(s.type.name.str(), u->package_id);
            }
        }
        for (const auto& e : u->module.enumerations) {
            if (!e.type.name.empty()) {
                nominal_to_pkg.emplace(e.type.name.str(), u->package_id);
            }
        }
        for (const auto& f : u->module.functions) {
            exported_fns.emplace(u->module.name + "::" + f.name, &f);
            if (!f.link_name.empty()) {
                link_to_pkg_inline.emplace(f.link_name,
                                           std::pair{u->package_id, fn_contributes_inline_body(f)});
            }
        }
    }

    std::unordered_map<std::string, uint8_t> dep_masks;
    for (const auto& u : program.units) {
        if (!u || u->shipped_std || u->package_id != package_id) {
            continue;
        }
        for (const auto& [_, dep_idx] : u->imports) {
            if (dep_idx < program.units.size()) {
                const auto& du = *program.units[dep_idx];
                if (!du.shipped_std && !du.package_id.empty() && du.package_id != package_id) {
                    dep_masks[du.package_id] |= surface_facet_mask(SurfaceFacet::Decl);
                }
            }
        }
        for (const auto& [_, sym] : u->imported_symbols) {
            if (sym.unit >= program.units.size()) {
                continue;
            }
            const auto& du = *program.units[sym.unit];
            if (du.shipped_std || du.package_id.empty() || du.package_id == package_id) {
                continue;
            }
            uint8_t& mask = dep_masks[du.package_id];
            mask |= surface_facet_mask(SurfaceFacet::Decl);
            if (sym.kind == Unit::ImportedSymbol::Function) {
                mask |= surface_facet_mask(SurfaceFacet::BorrowExport);
                if (const auto fit = exported_fns.find(du.module.name + "::" + sym.name);
                    fit != exported_fns.end() && fn_contributes_inline_body(*fit->second)) {
                    mask |= surface_facet_mask(SurfaceFacet::Inline);
                }
            } else if (sym.kind == Unit::ImportedSymbol::Constant) {
                mask |= surface_facet_mask(SurfaceFacet::Inline);
            } else if (sym.kind == Unit::ImportedSymbol::Structure) {
                for (const auto& st : du.module.structures) {
                    if (st.name == sym.name && !st.generics.empty()) {
                        mask |= surface_facet_mask(SurfaceFacet::Inline);
                    }
                }
            } else if (sym.kind == Unit::ImportedSymbol::Enumeration) {
                for (const auto& en : du.module.enumerations) {
                    if (en.name == sym.name && !en.generics.empty()) {
                        mask |= surface_facet_mask(SurfaceFacet::Inline);
                    }
                }
            }
        }
        for (const auto& s : u->module.structures) {
            for (const auto& fld : s.fields) {
                scan_type_deps(fld.type, nominal_to_pkg, package_id, dep_masks, true);
            }
        }
        for (const auto& e : u->module.enumerations) {
            for (const auto& v : e.variants) {
                for (const auto& fld : v.fields) {
                    scan_type_deps(fld.type, nominal_to_pkg, package_id, dep_masks, true);
                }
            }
        }
        for (const auto& f : u->module.functions) {
            for (const auto& p : f.parameters) {
                scan_type_deps(p.type, nominal_to_pkg, package_id, dep_masks, true);
            }
            scan_type_deps(f.result, nominal_to_pkg, package_id, dep_masks, true);
            if (f.body) {
                scan_stmt_deps(*f.body, mod_to_pkg, nominal_to_pkg, link_to_pkg_inline, package_id,
                               dep_masks);
            }
        }
        for (const auto& sm : u->module.synthesized_methods) {
            if (!sm) {
                continue;
            }
            for (const auto& p : sm->parameters) {
                scan_type_deps(p.type, nominal_to_pkg, package_id, dep_masks, true);
            }
            scan_type_deps(sm->result, nominal_to_pkg, package_id, dep_masks, true);
            if (sm->body) {
                scan_stmt_deps(*sm->body, mod_to_pkg, nominal_to_pkg, link_to_pkg_inline,
                               package_id, dep_masks);
            }
        }
        for (const auto& iface : u->module.interfaces) {
            for (const auto& req : iface.requirements) {
                for (const auto& p : req.parameters) {
                    scan_type_deps(p.type, nominal_to_pkg, package_id, dep_masks, true);
                }
                scan_type_deps(req.result, nominal_to_pkg, package_id, dep_masks, true);
                if (req.body) {
                    scan_stmt_deps(*req.body, mod_to_pkg, nominal_to_pkg, link_to_pkg_inline,
                                   package_id, dep_masks);
                }
            }
            for (const auto& at : iface.types) {
                if (at.type) {
                    scan_type_deps(*at.type, nominal_to_pkg, package_id, dep_masks, true);
                }
                if (at.resolved) {
                    scan_type_deps(*at.resolved, nominal_to_pkg, package_id, dep_masks, true);
                }
            }
            for (const auto& ac : iface.constants) {
                scan_type_deps(ac.type, nominal_to_pkg, package_id, dep_masks, true);
                if (ac.resolved) {
                    scan_type_deps(*ac.resolved, nominal_to_pkg, package_id, dep_masks, true);
                }
            }
        }
        for (const auto& c : u->module.constants) {
            scan_type_deps(c.type, nominal_to_pkg, package_id, dep_masks, true);
            if (c.expr) {
                scan_ast_deps(*c.expr, mod_to_pkg, nominal_to_pkg, link_to_pkg_inline, package_id,
                              dep_masks);
            }
        }
        for (const auto& al : u->module.aliases) {
            scan_type_deps(al.target, nominal_to_pkg, package_id, dep_masks, true);
            if (al.resolved) {
                scan_type_deps(*al.resolved, nominal_to_pkg, package_id, dep_masks, true);
            }
        }
        for (const auto& g : u->module.globals) {
            if (g.annotation) {
                scan_type_deps(*g.annotation, nominal_to_pkg, package_id, dep_masks, true);
            }
            scan_type_deps(g.type, nominal_to_pkg, package_id, dep_masks, true);
            if (g.initializer) {
                scan_ast_deps(*g.initializer, mod_to_pkg, nominal_to_pkg, link_to_pkg_inline,
                              package_id, dep_masks);
            }
        }
    }

    // Note any call expr whose resolved callee in `exported_fns` / unit functions contributes
    // inline.
    std::vector<PackageSnapshotDep> out;
    out.reserve(dep_masks.size());
    for (const auto& [dep_id, mask] : dep_masks) {
        const auto st_it = upstream_states.find(dep_id);
        if (st_it == upstream_states.end()) {
            // A source-only upstream has no surface to validate on the next build.
            // Skipping this edge would leave the downstream snapshot reusable forever.
            return std::nullopt;
        }
        PackageSnapshotDep dep;
        dep.package_id = dep_id;
        if (const auto kit = upstream_surface_keys.find(dep_id);
            kit != upstream_surface_keys.end()) {
            dep.surface_key = kit->second;
        }
        dep.consumed_mask = mask ? mask : surface_facet_mask(SurfaceFacet::Decl);
        dep.replace_bit = st_it->second.second;
        dep.surface = st_it->second.first;
        out.push_back(std::move(dep));
    }
    std::sort(out.begin(), out.end(), [](const PackageSnapshotDep& a, const PackageSnapshotDep& b) {
        return a.package_id < b.package_id;
    });
    return out;
}

} // namespace crux
