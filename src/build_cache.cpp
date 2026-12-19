#include "build_cache.hpp"

#include "codegen/cgu.hpp"
#include "codegen/pool.hpp"
#include "codegen/reachability.hpp"
#include "crux.hpp"
#include "daemon_cache.hpp"
#include "platform/environment.h"
#include "platform/files.h"
#include "summary.hpp"
#include "typed_walk.hpp"
#include "work_counts.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cstring>
#include <exception>
#include <fstream>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <system_error>
#include <thread>
#include <unordered_set>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <process.h>
#include <windows.h>
#else
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace crux {
namespace fs = std::filesystem;
namespace {
// Length-prefixed field: "<decimal size>:<bytes>", so concatenated fields stay unambiguous.
void field(Hasher& hasher, std::string_view bytes) {
    char buf[32];
    const auto [ptr, ec] = std::to_chars(buf, buf + sizeof(buf) - 1, bytes.size());
    size_t len = ec == std::errc{} ? static_cast<size_t>(ptr - buf) : 0;
    buf[len++] = ':';
    hasher.update(buf, len).update(bytes);
}
void field(Hasher& hasher, const Digest& digest) {
    field(hasher, std::string_view(reinterpret_cast<const char*>(digest.data()), digest.size()));
}
constexpr std::string_view manifest_header = "crux-cgu-manifest 4\n";
constexpr std::string_view manifest_mac_domain = "crux-cgu-manifest-mac-1\n";
constexpr size_t hex_size = 2 * hash_size;

Digest manifest_mac(const Digest& secret, std::string_view body) {
    Hasher hasher(secret);
    hasher.update(manifest_mac_domain).update(body);
    return hasher.digest();
}
// Exactly 64 lower-case hex digits.
std::optional<Digest> parse_hex(std::string_view text) {
    if (text.size() != hex_size) {
        return std::nullopt;
    }
    Digest digest{};
    for (size_t i = 0; i < hash_size; ++i) {
        unsigned value = 0;
        for (size_t j = 0; j < 2; ++j) {
            const char c = text[2 * i + j];
            unsigned nibble = 0;
            if (c >= '0' && c <= '9') {
                nibble = static_cast<unsigned>(c - '0');
            } else if (c >= 'a' && c <= 'f') {
                nibble = static_cast<unsigned>(c - 'a' + 10);
            } else {
                return std::nullopt;
            }
            value = value * 16 + nibble;
        }
        digest[i] = static_cast<unsigned char>(value);
    }
    return digest;
}
// Decimal, no sign, no leading zero (except "0" itself), <= object_size_limit.
std::optional<uint64_t> parse_size(std::string_view text) {
    if (text.empty() || text.size() > 13 || (text.size() > 1 && text[0] == '0')) {
        return std::nullopt;
    }
    uint64_t value = 0;
    for (char c : text) {
        if (c < '0' || c > '9') {
            return std::nullopt;
        }
        value = value * 10 + static_cast<uint64_t>(c - '0');
    }
    if (value > object_size_limit) {
        return std::nullopt;
    }
    return value;
}
struct Streamed {
    uint64_t size = 0; // bytes hashed (at most the limit)
    bool more = false; // the file holds bytes past the limit
};
// Streams the first `limit` bytes of a regular file (checked without following a link) into
// `hasher`; nothing when the file is not regular or unreadable. Never reads more than limit + 1.
// `also` (optional) is fed the same bytes (P2 b1: two digests from one read).
std::optional<Streamed> stream_file(Hasher& hasher, const fs::path& file, uint64_t limit,
                                    Hasher* also = nullptr, uint64_t* bytes_streamed = nullptr) {
#ifdef _WIN32
    // P2 b1: one handle per file (open without following a link, attribute-tag query, reads in
    // up to 1 MiB blocks) instead of a status call plus an ifstream: Windows file-system calls
    // serialize across threads, and the 1M store check opens ~2000 objects. Same share mode as
    // the ifstream (no FILE_SHARE_DELETE: a concurrent replace waits, as before).
    const HANDLE handle = CreateFileW(
        file.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
        FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
        return std::nullopt;
    }
    struct Closer {
        HANDLE handle;
        explicit Closer(HANDLE h) : handle(h) {}
        Closer(const Closer&) = delete;
        Closer& operator=(const Closer&) = delete;
        ~Closer() {
            CloseHandle(handle);
        }
    } closer{handle};
    // symlink_status's "regular file": not a directory, not a name-surrogate reparse point.
    FILE_ATTRIBUTE_TAG_INFO tag{};
    if (!GetFileInformationByHandleEx(handle, FileAttributeTagInfo, &tag, sizeof tag) ||
        (tag.FileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0 ||
        ((tag.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0 &&
         IsReparseTagNameSurrogate(tag.ReparseTag))) {
        return std::nullopt;
    }
    // One block per thread, reused: a fresh 1 MiB allocation per file is a fresh mapping (page
    // faults + zeroing) on Windows' heap.
    constexpr DWORD block = DWORD{1} << 20;
    thread_local const std::unique_ptr<char[]> buffer(new char[block]);
    Streamed streamed;
    while (streamed.size < limit) {
        const auto want = static_cast<DWORD>(std::min<uint64_t>(block, limit - streamed.size));
        DWORD got = 0;
        if (!ReadFile(handle, buffer.get(), want, &got, nullptr)) {
            return std::nullopt;
        }
        if (got == 0) {
            break;
        }
        streamed.size += got;
        if (bytes_streamed) {
            *bytes_streamed += got;
        }
        hasher.update(buffer.get(), got);
        if (also) {
            also->update(buffer.get(), got);
        }
    }
    if (streamed.size == limit) {
        char extra = 0;
        DWORD got = 0;
        if (!ReadFile(handle, &extra, 1, &got, nullptr)) {
            return std::nullopt;
        }
        streamed.more = got == 1;
    }
    return streamed;
#else
    std::error_code error;
    if (!fs::is_regular_file(fs::symlink_status(file, error)) || error) {
        return std::nullopt;
    }
    std::ifstream in(file, std::ios::binary);
    if (!in) {
        return std::nullopt;
    }
    std::array<char, 65536> buffer{};
    Streamed streamed;
    while (in && streamed.size < limit) {
        const auto want = std::min<uint64_t>(buffer.size(), limit - streamed.size);
        in.read(buffer.data(), static_cast<std::streamsize>(want));
        const auto got = static_cast<uint64_t>(in.gcount());
        if (got == 0) {
            break;
        }
        streamed.size += got;
        if (bytes_streamed) {
            *bytes_streamed += got;
        }
        hasher.update(buffer.data(), static_cast<size_t>(got));
        if (also) {
            also->update(buffer.data(), static_cast<size_t>(got));
        }
    }
    if (in.bad()) {
        return std::nullopt;
    }
    if (in && streamed.size == limit) {
        char extra = 0;
        streamed.more = static_cast<bool>(in.read(&extra, 1)) && in.gcount() == 1;
    }
    return streamed;
#endif
}
// PF1.a (P-008): the transitive layout of the nominal types `roots` names, as the clones of a
// generic over them see it: per struct / enum (instances included, private ones too) its ABI
// flags, built-in directives, destructor presence and every field / payload name and type, then
// the same for each type those fields reach (through references, pointers, optionals, arrays,
// results and type arguments), each type once, in first-reach order. A private struct's layout
// edit leaves its module's source the only changed input, which an instance placed in another
// unit's CGU (drop glue rooted everywhere, `linkonce_odr`) never folded.
std::string layout_text(const Program& program, const std::vector<std::string>& roots) {
    std::string out;
    std::set<std::string_view> seen;
    std::vector<std::string_view> work(roots.rbegin(), roots.rend());
    const auto directives = [&](const std::vector<BuiltinAnnotation>& list) {
        for (const auto& a : list) {
            out += " @" + a.space + "::" + a.name;
            if (a.number) {
                out += '(' + std::to_string(*a.number) + ')';
            } else if (a.text) {
                out += "(\"" + std::to_string(a.text->size()) + ':' + *a.text + '"';
                for (const auto& more : a.more_texts) {
                    out += ",\"" + std::to_string(more.size()) + ':' + more + '"';
                }
                out += ')';
            }
        }
    };
    const auto user_annotations = [&](const std::vector<UserAnnotation>& list) {
        for (const auto& ua : list) {
            if (!ua.resolved_struct.empty()) {
                out += " @@" + ua.resolved_struct + '=' + ua.canonical_value;
            }
        }
    };
    // H5.4b gates: the written predicate tree (the resolved state is the variant's `inactive`).
    const auto conditions = [&](const auto& self,
                                const std::vector<TargetPredicate>& list) -> void {
        for (const auto& p : list) {
            out += " ?" + std::to_string(static_cast<int>(p.kind)) + '(' +
                   std::to_string(p.predicate.size()) + ':' + p.predicate + '=' +
                   std::to_string(p.value.size()) + ':' + p.value;
            self(self, p.children);
            out += ')';
        }
    };
    const auto reach = [&](const auto& self, const Type& t) -> void {
        if (t.form == Type::Named) {
            work.emplace_back(t.name.str());
        }
        if (t.element) {
            self(self, *t.element);
        }
        if (t.error) {
            self(self, *t.error);
        }
        if (t.params) {
            for (const auto& p : *t.params) {
                self(self, p);
            }
        }
    };
    auto wide_str = [](Wide v) {
        if (v == 0) {
            return std::string("0");
        }
        const bool neg = v < 0;
        std::string digits;
        for (; v != 0; v /= 10) {
            auto d = static_cast<int>(v % 10);
            digits.push_back(static_cast<char>('0' + (d < 0 ? -d : d)));
        }
        if (neg) {
            digits.push_back('-');
        }
        return std::string(digits.rbegin(), digits.rend());
    };
    const auto append_const_expr = [&](auto& self, const Expr& e) -> void {
        out += '(' + std::to_string(static_cast<int>(e.kind)) + ':' +
               std::to_string(static_cast<int>(e.literal)) + ':' + e.type.name.str() + ':' +
               std::to_string(e.text.size()) + ':' + e.text;
        if (e.constant) {
            out += ':' + wide_str(*e.constant);
        }
        if (e.floating_constant) {
            out += ':' + floating_bits(*e.floating_constant);
        }
        for (const auto& a : e.args) {
            if (a) {
                self(self, *a);
            }
        }
        if (e.count) {
            self(self, *e.count);
        }
        out += ')';
    };
    while (!work.empty()) {
        const std::string_view name = work.back();
        work.pop_back();
        if (!seen.insert(name).second) {
            continue;
        }
        const std::string key(name);
        if (const auto s = program.structures->find(key); s != program.structures->end()) {
            const auto& structure = *s->second;
            out += "struct " + key + " c=" + std::to_string(structure.c_layout) +
                   " u=" + std::to_string(structure.c_union) +
                   " linear=" + std::to_string(structure.linear) +
                   " distinct=" + std::to_string(structure.distinct) +
                   " drop=" + std::to_string(structure.has_destructor());
            if (structure.closure != nullptr) {
                out += " closure=" + structure.closure->link_name +
                       " once=" + std::to_string(structure.closure_once) +
                       " mut=" + std::to_string(structure.closure_mutable);
            }
            directives(structure.annotations);
            user_annotations(structure.user_annotations);
            out += " {";
            const size_t mark = work.size();
            // Include field defaults (`has_default` + resolved default constant) because
            // `meta::Field.has_default()` / `meta::Field.default()` inspect them across units.
            for (const auto& field : structure.fields) {
                out += field.name + ':' + field.type.name.str();
                if (field.has_default) {
                    out += "=default";
                    const Structure* own =
                        structure.instance_of ? structure.instance_of : &structure;
                    const std::string cname = default_constant_name(own->name, field.name);
                    for (const auto& u : program.units) {
                        if (u->module.name != own->module_name) {
                            continue;
                        }
                        for (const auto& c : u->module.constants) {
                            if (c.name == cname && c.expr) {
                                append_const_expr(append_const_expr, *c.expr);
                                break;
                            }
                        }
                    }
                }
                directives(field.annotations);
                user_annotations(field.user_annotations);
                out += ';';
                reach(reach, field.type);
            }
            for (const auto& argument : structure.instance_args) {
                reach(reach, argument);
            }
            std::reverse(work.begin() + static_cast<std::ptrdiff_t>(mark), work.end());
            out += "}\n";
        } else if (const auto e = program.enumerations->find(key);
                   e != program.enumerations->end()) {
            const auto& enumeration = *e->second;
            out += "enum " + key + " linear=" + std::to_string(enumeration.linear) +
                   " ref=" + std::to_string(enumeration.ref_enum) +
                   " drop=" + std::to_string(enumeration.has_destructor());
            if (enumeration.repr_type) {
                out += " repr=" + enumeration.repr_type->name.str();
            }
            conditions(conditions, enumeration.target_conditions);
            directives(enumeration.annotations);
            user_annotations(enumeration.user_annotations);
            out += " {";
            const size_t mark = work.size();
            for (const auto& variant : enumeration.variants) {
                out += variant.name + (variant.wraps ? " wraps" : "");
                if (variant.has_discriminant) {
                    out += '=' + wide_str(variant.discriminant_value);
                }
                if (variant.inactive) {
                    out += " off";
                }
                conditions(conditions, variant.target_conditions);
                user_annotations(variant.user_annotations);
                out += '{';
                for (const auto& field : variant.fields) {
                    out += field.name + ':' + field.type.name.str();
                    user_annotations(field.user_annotations);
                    out += ';';
                    reach(reach, field.type);
                }
                out += '}';
            }
            for (const auto& argument : enumeration.instance_args) {
                reach(reach, argument);
            }
            std::reverse(work.begin() + static_cast<std::ptrdiff_t>(mark), work.end());
            out += "}\n";
        }
    }
    return out;
}
} // namespace

namespace {
void append_imported_surfaces(Hasher& hasher, const Program& program, size_t index) {
    if (index < program.units.size() && program.units[index] &&
        !program.units[index]->shipped_std && index < program.consumed_surfaces.size() &&
        !program.consumed_surfaces[index].empty()) {
        std::vector<size_t> deps = deep_import_order(program, index);
        for (const auto& [dep_idx, mask] : program.consumed_surfaces[index]) {
            (void)mask;
            if (dep_idx != index && dep_idx < program.units.size()) {
                deps.push_back(dep_idx);
            }
        }
        std::sort(deps.begin(), deps.end());
        deps.erase(std::unique(deps.begin(), deps.end()), deps.end());
        std::sort(deps.begin(), deps.end(), [&](size_t a, size_t b) {
            const auto& left = *program.units[a];
            const auto& right = *program.units[b];
            return std::tie(left.module.name, left.package_id, left.source->path) <
                   std::tie(right.module.name, right.package_id, right.source->path);
        });
        field(hasher, std::to_string(deps.size()));
        const auto& masks = program.consumed_surfaces[index];
        for (const size_t import : deps) {
            const auto& imported = *program.units[import];
            field(hasher, imported.module.name);
            field(hasher, imported.package_id);
            const auto mit = masks.find(import);
            const uint8_t mask = (mit != masks.end() && valid_surface_mask(mit->second))
                                     ? mit->second
                                     : surface_facet_mask(SurfaceFacet::Decl);
            const Digest dep_digest = consumed_surface_digest(
                {}, unit_surface_key(program, import), mask, unit_has_replace_bit(program, import),
                unit_split_surface_hash(program, import));
            field(hasher, dep_digest);
        }
        return;
    }
    const auto imports = deep_import_order(program, index);
    field(hasher, std::to_string(imports.size()));
    for (auto import : imports) {
        const auto& imported = *program.units[import];
        field(hasher, imported.module.name);
        field(hasher, imported.package_id);
        field(hasher, interface_surface_hash(program, import));
    }
}
} // namespace

std::string unit_input_digest(const Program& program, size_t index, uint64_t* source_bytes_hashed) {
    const auto& unit = *program.units.at(index);
    const auto& text = unit.source->text;
    if (source_bytes_hashed) {
        *source_bytes_hashed += text.size();
    }
    Hasher hasher;
    hasher.update("crux-cgu-unit-4\n"); // 4: import surfaces (P2 b5), 3: R5.3d
    field(hasher, unit.source->path);
    field(hasher, unit.package_id);
    field(hasher, unit.runtime_path);
    field(hasher, unit.module.name);
    field(hasher, hash_bytes(text));
    // L4 (D642): each embedded file's path and bytes, so an edit rebuilds the unit. Only
    // units that embed add fields, so every other key stays as before.
    if (!unit.embedded.empty()) {
        field(hasher, "embeds=" + std::to_string(unit.embedded.size()));
        for (const auto& file : unit.embedded) {
            if (source_bytes_hashed) {
                *source_bytes_hashed += file.bytes.size();
            }
            field(hasher, file.path);
            field(hasher, hash_bytes(file.bytes));
        }
    }
    // H5.3a slice 2 (D-H5.8): the build evaluations its selection read, so a profile /
    // feature toggle misses exactly the units whose selection it can change.
    if (!unit.module.condition_inputs.empty()) {
        field(hasher, "conditions=" + std::to_string(unit.module.condition_inputs.size()));
        for (const auto& input : unit.module.condition_inputs) {
            field(hasher, input);
        }
    }
    // R5.3d: what each symbol import resolves to (a facade rebinding changes it while
    // the importer's text and every imported interface stay the same).
    field(hasher, imported_symbol_identities(program, index, false));
    append_imported_surfaces(hasher, program, index);
    const auto digest = hasher.digest();
    return {reinterpret_cast<const char*>(digest.data()), digest.size()};
}

UnitInputs::UnitInputs(const Program& program, uint64_t* source_bytes_hashed,
                       const std::vector<std::string>* precomputed)
    : program(program), source_bytes_hashed(source_bytes_hashed), precomputed(precomputed),
      inputs(program.units.size()) {}
const std::string& UnitInputs::operator()(size_t unit) {
    auto& slot = inputs.at(unit);
    if (!slot) {
        if (precomputed && unit < precomputed->size()) {
            slot.emplace((*precomputed)[unit]);
        } else {
            slot.emplace(unit_input_digest(program, unit, source_bytes_hashed));
        }
    }
    return *slot;
}

std::vector<std::string> unit_input_digests(const Program& program, size_t workers,
                                            uint64_t* source_bytes_hashed) {
    const size_t count = program.units.size();
    // Phase 5B: compute per-unit interface_text + fingerprint + prefix hash in parallel, then
    // fold surface hashes in the exact serial post-order before concurrent unit_input_digest reads.
    precompute_interface_surfaces(program, workers);
    std::vector<std::string> digests(count);
    std::vector<uint64_t> bytes(count, 0);
    const auto escaped = run_pool(workers, count, [&](size_t i) {
        digests[i] = unit_input_digest(program, i, &bytes[i]);
        return true;
    });
    for (const auto& error : escaped) {
        if (error) {
            std::rethrow_exception(error);
        }
    }
    if (source_bytes_hashed) {
        for (const auto b : bytes) {
            *source_bytes_hashed += b;
        }
    }
    return digests;
}

namespace {
void collect_body_calls_stmt(const Stmt& st, std::vector<std::string_view>& out);

void collect_body_calls_expr(const Expr& e, std::vector<std::string_view>& out) {
    if (e.kind == Expr::Call && !e.link_name.empty()) {
        out.push_back(e.link_name.str());
    }
    for (const auto& arg : e.args) {
        if (arg) {
            collect_body_calls_expr(*arg, out);
        }
    }
    for (const auto& arm : e.arms) {
        if (!arm) {
            continue;
        }
        if (arm->guard) {
            collect_body_calls_expr(*arm->guard, out);
        }
        if (arm->expr) {
            collect_body_calls_expr(*arm->expr, out);
        }
        if (arm->body) {
            collect_body_calls_stmt(*arm->body, out);
        }
    }
}

void collect_body_calls_stmt(const Stmt& st, std::vector<std::string_view>& out) {
    if (st.init) {
        collect_body_calls_stmt(*st.init, out);
    }
    if (st.condition) {
        collect_body_calls_expr(*st.condition, out);
    }
    if (st.place) {
        collect_body_calls_expr(*st.place, out);
    }
    if (st.expr) {
        collect_body_calls_expr(*st.expr, out);
    }
    if (st.increment) {
        collect_body_calls_stmt(*st.increment, out);
    }
    for (const auto& child : st.statements) {
        if (child) {
            collect_body_calls_stmt(*child, out);
        }
    }
    if (st.body) {
        collect_body_calls_stmt(*st.body, out);
    }
    if (st.otherwise) {
        collect_body_calls_stmt(*st.otherwise, out);
    }
}
} // namespace

// Phase 3A + Perf Track 4: signature-only unit-level context digest for generic instance
// providers and cross-unit copy keys. Hashes unit metadata, imports' interface surfaces, types,
// constants, `const fn`s, `inline_projection`s, and signatures/flags/`replaces_parameters` of
// public / template-visible functions while masking plain & generic bodies and omitting
// unreferenced private non-inline non-generic helper functions (plus closures lexically enclosed
// inside masked plain bodies). Editing or adding private non-inline helpers therefore leaves
// downstream CGU keys unchanged while preserving byte-identical codegen.
std::string unit_provider_context_digest(const Program& program, size_t index) {
    const auto& unit = *program.units.at(index);
    const auto& text = unit.source->text;
    Hasher hasher;
    hasher.update("crux-cgu-provider-ctx-2\n");
    field(hasher, unit.source->path);
    field(hasher, unit.package_id);
    field(hasher, unit.runtime_path);
    field(hasher, unit.module.name);
    if (!unit.embedded.empty()) {
        field(hasher, "embeds=" + std::to_string(unit.embedded.size()));
        for (const auto& file : unit.embedded) {
            field(hasher, file.path);
            field(hasher, hash_bytes(file.bytes));
        }
    }
    if (!unit.module.condition_inputs.empty()) {
        field(hasher, "conditions=" + std::to_string(unit.module.condition_inputs.size()));
        for (const auto& input : unit.module.condition_inputs) {
            field(hasher, input);
        }
    }
    field(hasher, imported_symbol_identities(program, index, false));
    append_imported_surfaces(hasher, program, index);

    // Collect private callees directly referenced by generic templates or `const fn`s in this
    // unit: those private functions' signatures/flags must remain part of the provider context.
    // Restrict to generic templates and `const fn`s because their bodies are never lazy-skipped by
    // module summaries, ensuring identical provider digests across full and summary-skipped runs.
    std::unordered_set<std::string_view> template_referenced;
    bool all_template_bodies_present = true;
    auto scan_template_refs = [&](const Function& f) {
        const bool template_or_const = !f.generics.empty() || f.owner_generics != 0 || f.const_fn;
        if (!template_or_const) {
            return;
        }
        if (!f.body) {
            if (f.lazy_body.end != 0) {
                all_template_bodies_present = false;
            }
            return;
        }
        std::vector<std::string_view> called;
        collect_body_calls_stmt(*f.body, called);
        for (const auto name : called) {
            template_referenced.insert(name);
        }
    };
    for (const auto& f : unit.module.functions) {
        scan_template_refs(f);
    }
    for (const auto& fp : unit.module.synthesized_methods) {
        if (fp) {
            scan_template_refs(*fp);
        }
    }

    auto is_private_plain_omittable = [&](const Function& f) {
        if (!all_template_bodies_present) {
            return false;
        }
        if (f.public_symbol || f.closure || !f.generics.empty() || f.owner_generics != 0 ||
            f.const_fn || f.async_function || f.instance || inline_projection(f) != nullptr ||
            f.inline_hint == "inline" || f.inline_hint == "always" ||
            !f.destructor_target.empty() || f.conformance_statement.has_value() ||
            !f.also_implements.empty() || f.conformance_qualifier.has_value() || f.panic_hook ||
            f.test || f.bench || f.c_abi != Function::CAbi::None || !f.annotations.empty() ||
            (f.body && contains_const_for(*f.body))) {
            return false;
        }
        if (!(f.span.start < f.span.end && f.span.end <= text.size())) {
            return false;
        }
        return !template_referenced.contains(f.link_name);
    };

    struct MaskedRange {
        Span span{};
        bool omit = false; // true = omit entire unreferenced private helper; false = \x01BODY\x01
    };
    std::vector<MaskedRange> masked_ranges;
    masked_ranges.reserve(unit.module.functions.size());
    std::vector<Span> masked_plain_spans;
    masked_plain_spans.reserve(unit.module.functions.size());
    std::vector<bool> skip_fn_meta(unit.module.functions.size(), false);

    for (size_t fi = 0; fi < unit.module.functions.size(); ++fi) {
        const auto& f = unit.module.functions[fi];
        if (is_private_plain_omittable(f)) {
            skip_fn_meta[fi] = true;
            masked_ranges.push_back({f.span, true});
            masked_plain_spans.push_back(f.span);
            continue;
        }
        Span body{};
        if (f.lazy_body.end != 0) {
            body = f.lazy_body;
        } else if (f.body) {
            body = f.body->span;
        }
        const bool valid_span = body.start < body.end && body.end <= text.size();
        const bool maskable_plain = !f.closure && f.generics.empty() && f.owner_generics == 0 &&
                                    !f.const_fn && !f.async_function && !f.instance &&
                                    !inline_projection(f) && f.inline_hint != "inline" &&
                                    f.inline_hint != "always" &&
                                    !(f.body && contains_const_for(*f.body));
        const bool maskable_generic = !f.closure && !f.const_fn && !f.instance &&
                                      (!f.generics.empty() || f.owner_generics != 0);
        if (valid_span && maskable_plain) {
            masked_ranges.push_back({body, false});
            masked_plain_spans.push_back(body);
        } else if (valid_span && maskable_generic) {
            masked_ranges.push_back({body, false});
        }
    }
    auto inside_masked_plain = [&](Span s) {
        if (s.start >= s.end) {
            return false;
        }
        for (const auto& mp : masked_plain_spans) {
            if (s.start >= mp.start && s.end <= mp.end) {
                return true;
            }
        }
        return false;
    };
    for (size_t fi = 0; fi < unit.module.functions.size(); ++fi) {
        const auto& f = unit.module.functions[fi];
        if (f.closure && inside_masked_plain(f.span)) {
            skip_fn_meta[fi] = true;
        }
    }

    auto hash_fn_meta = [&](const Function& f) {
        field(hasher, f.link_name);
        std::string flags;
        flags += f.public_symbol ? '1' : '0';
        flags += f.closure ? '1' : '0';
        flags += f.never_result ? '1' : '0';
        flags += f.unsafe_function ? '1' : '0';
        flags += f.fresh_loan ? '1' : '0';
        flags += f.carried_view ? '1' : '0';
        flags += f.linear_consumer ? '1' : '0';
        flags += f.scope_body ? '1' : '0';
        flags += static_cast<char>('0' + static_cast<int>(f.c_abi));
        field(hasher, flags);
        field(hasher, f.result.name.str());
        field(hasher, "params=" + std::to_string(f.parameters.size()));
        for (const auto& p : f.parameters) {
            field(hasher, p.type.name.str());
            std::string pflags;
            pflags += p.params ? '1' : '0';
            pflags += p.raw_address ? '1' : '0';
            pflags += p.pinning ? '1' : '0';
            field(hasher, pflags);
        }
        field(hasher, f.inline_hint);
        field(hasher, std::to_string(static_cast<int>(f.abi)));
        field(hasher, f.destructor_target);
        if (!f.destructor_target.empty() && f.span.start <= text.size()) {
            const auto [ln, col] = unit.source->position(f.span.start);
            field(hasher, std::to_string(ln) + ':' + std::to_string(col));
        }
        std::string rep;
        rep.reserve(f.replaces_parameters.size());
        for (const bool bit : f.replaces_parameters) {
            rep.push_back(bit ? '1' : '0');
        }
        field(hasher, rep);
        field(hasher, std::to_string(f.target_features.size()));
        for (const auto& tf : f.target_features) {
            field(hasher, tf);
        }
        if (const auto* proj = inline_projection(f)) {
            field(hasher, "proj");
            field(hasher, projection_text(f, *proj));
        }
    };
    size_t kept_fn_count = 0;
    for (const bool skip : skip_fn_meta) {
        if (!skip) {
            ++kept_fn_count;
        }
    }
    field(hasher, "fnmeta=" + std::to_string(kept_fn_count));
    for (size_t fi = 0; fi < unit.module.functions.size(); ++fi) {
        if (!skip_fn_meta[fi]) {
            hash_fn_meta(unit.module.functions[fi]);
        }
    }
    field(hasher, "synthmeta=" + std::to_string(unit.module.synthesized_methods.size()));
    for (const auto& fp : unit.module.synthesized_methods) {
        hash_fn_meta(*fp);
    }
    std::sort(masked_ranges.begin(), masked_ranges.end(),
              [](const MaskedRange& a, const MaskedRange& b) {
                  return a.span.start != b.span.start ? a.span.start < b.span.start
                                                      : a.span.end > b.span.end;
              });
    auto is_ws = [](char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; };
    Hasher masked;
    masked.update("crux-masked-src-2\n");
    size_t pos = 0;
    for (const auto& range : masked_ranges) {
        if (range.span.end <= pos) {
            continue;
        }
        size_t start = range.span.start;
        if (range.omit) {
            while (start > pos && is_ws(text[start - 1])) {
                --start;
            }
        }
        if (start > pos) {
            masked.update(text.data() + pos, start - pos);
        }
        if (!range.omit && range.span.start > pos) {
            masked.update("\x01BODY\x01", 6);
        }
        pos = range.span.end;
    }
    size_t tail_end = text.size();
    while (tail_end > pos && is_ws(text[tail_end - 1])) {
        --tail_end;
    }
    if (pos < tail_end) {
        masked.update(text.data() + pos, tail_end - pos);
    }
    field(hasher, masked.digest());
    const auto digest = hasher.digest();
    return {reinterpret_cast<const char*>(digest.data()), digest.size()};
}

namespace {

// Phase 3A: per-function digest of one generic template (`span` + `body` slice + exact start
// line/col so panic/debug locations match clean builds byte-for-byte; falls back to full
// `unit_input` for synthetic/out-of-range spans).
std::string generic_template_digest(const Program& program, size_t unit_index, const Function& tmpl,
                                    UnitInputs& unit_input) {
    const auto& unit = *program.units.at(unit_index);
    const auto& text = unit.source->text;
    const bool has_span = tmpl.span.start < tmpl.span.end && tmpl.span.end <= text.size();
    const bool has_body = tmpl.body && tmpl.body->span.start < tmpl.body->span.end &&
                          tmpl.body->span.end <= text.size();
    Hasher hasher;
    hasher.update("crux-cgu-generic-tmpl-1\n");
    field(hasher, tmpl.link_name);
    if (!has_span || !has_body) {
        field(hasher, "full-unit");
        field(hasher, unit_input(unit_index));
    } else {
        const auto [fn_line, fn_col] = unit.source->position(tmpl.span.start);
        const auto [body_line, body_col] = unit.source->position(tmpl.body->span.start);
        field(hasher, std::to_string(fn_line) + ':' + std::to_string(fn_col));
        field(hasher, std::to_string(body_line) + ':' + std::to_string(body_col));
        const size_t slice_start = std::min(tmpl.span.start, tmpl.body->span.start);
        const size_t slice_end = std::max(tmpl.span.end, tmpl.body->span.end);
        field(hasher, std::string_view(text.data() + slice_start, slice_end - slice_start));
        field(hasher, tmpl.inline_hint);
        std::string rep;
        rep.reserve(tmpl.replaces_parameters.size());
        for (const bool bit : tmpl.replaces_parameters) {
            rep.push_back(bit ? '1' : '0');
        }
        field(hasher, rep);
        for (const auto& tf : tmpl.target_features) {
            field(hasher, tf);
        }
    }
    const auto digest = hasher.digest();
    return {reinterpret_cast<const char*>(digest.data()), digest.size()};
}
} // namespace

std::vector<Digest> cgu_keys(const Digest& secret, const CguKeyContext& context,
                             const Program& program, const Partition& cgus,
                             UnitInputs& unit_input) {
    Hasher base(secret);
    // 21: G0.3 A3 copy origin class (std / dep / root thresholds; CGUs keyed by their class).
    // 20: G0.3 A3 C5 optional copies under their own `.copy` symbol (fn addresses name the
    // original definition).
    // 19: G0.3 A2 fair cross-unit copy budget (tiny callees exempt, explicit-inline own pool).
    // 18: Phase 7B canonical pure-`shipped_std` `<std-instances>` shards & finer `-O2` user shards.
    // 17: Phase 5A fast_x64 non-LLVM O0 backend isolation (`backend=fast|llvm`).
    // 16: closure ABI/signature folding in layout_text & unit_provider_context_digest.
    // 15: Phase 3A per-function generic provider digests & bounded O2 cross-unit inline fanout.
    // 14: Phase 2 reachability pruning (key reach=1/0, CGU fns list, and statics flag).
    // 13: split Slice<T>/SliceMut<T> (ptr, i64) param ABI with alias/align attributes.
    // 12: R10 CGU bucketing + opt-level CGU strategies (cross_unit_inline keyed explicitly).
    // 11: entry CGU test/bench table & startup hooks (V-003), 10: user annotations (UA.1), 9:
    // owned instances (P2 b7), 8: O2 CGU strategy (P2 a3, on top of b5; a4: copies keyed by
    // copy_key), 7: early cutoff (P2 b5), 5: PF1.a layouts.
    base.update("crux-cgu-22\n");
    field(base, context.build_id);
    field(base, context.llvm_identity);
    field(base, context.target_json);
    field(base, context.triple);
    field(base, context.option.substr(1));
    if (context.option != "-O0") {
        // P2 a3: one whole-program CGU, or unit CGUs importing small callee bodies.
        field(base, "cgus=" + context.cgus);
    }
    field(base, context.trace_resources ? "trace=1" : "trace=0");
    field(base, context.emit_llvm ? "emit_llvm=1" : "emit_llvm=0");
    field(base, "debug=" + context.debug);
    field(base, context.remap);
    if (!context.sanitize.empty()) {
        field(base, "sanitize=" + context.sanitize);
    }
    if (!context.unsafe_checks.empty()) {
        field(base, "unsafe-checks=" + context.unsafe_checks);
    }
    if (!context.library.empty()) {
        field(base, "library=" + context.library);
    }
    if (!context.lto.empty()) {
        field(base, "lto=" + context.lto);
    }
    if (!context.backend.empty()) {
        field(base, "backend=" + context.backend);
    }
    // P2 b7 (D-P2.49): a CGU calling owned instances declares them instead of holding copies.
    field(base, cgus.instances_owned ? "instances=owned" : "instances=copies");
    field(base, cgus.cross_unit_inline ? "cross_unit=1" : "cross_unit=0");
    field(base, cgus.reachability_pruned ? "reach=1" : "reach=0");
    std::vector<std::optional<std::string>> provider_ctx_memo(program.units.size());
    std::unordered_map<const Function*, std::string> generic_tmpl_memo;
    std::unordered_map<std::string, std::pair<Digest, uint64_t>> layout_digest_memo;
    auto hash_layout_types = [&](Hasher& hasher, const std::vector<std::string>& types) {
        if (types.empty()) {
            return;
        }
        std::string key;
        for (const auto& t : types) {
            key += std::to_string(t.size());
            key.push_back(':');
            key += t;
        }
        auto it = layout_digest_memo.find(key);
        if (it == layout_digest_memo.end()) {
            const auto layouts = layout_text(program, types);
            it = layout_digest_memo
                     .emplace(std::move(key), std::pair{hash_bytes(layouts), layouts.size()})
                     .first;
        }
        if (auto* counter = unit_input.bytes_hashed()) {
            *counter += it->second.second;
        }
        field(hasher, "layouts");
        field(hasher, it->second.first);
    };
    auto cached_generic_template_digest = [&](size_t u,
                                              const Function& tmpl) -> const std::string& {
        auto it = generic_tmpl_memo.find(&tmpl);
        if (it == generic_tmpl_memo.end()) {
            it = generic_tmpl_memo
                     .emplace(&tmpl, generic_template_digest(program, u, tmpl, unit_input))
                     .first;
        }
        return it->second;
    };
    auto provider_ctx = [&](size_t u) -> const std::string& {
        auto& slot = provider_ctx_memo.at(u);
        if (!slot) {
            slot.emplace(unit_provider_context_digest(program, u));
        }
        return *slot;
    };
    std::vector<Digest> keys;
    keys.reserve(cgus.cgus.size());
    for (const auto& cgu : cgus.cgus) {
        Hasher hasher = base;
        if (cgu.whole_program) {
            field(hasher, "whole_program");
            field(hasher, std::to_string(program.order.size()));
            for (auto index : program.order) {
                field(hasher, unit_input(index));
            }
            field(hasher, cgu.statics ? "statics=1" : "statics=0");
            field(hasher, "fns=" + std::to_string(cgu.fns.size()));
            for (const auto& f : cgu.fns) {
                field(hasher, f.function->link_name);
            }
        } else {
            auto canonical_unit_less = [&](size_t a, size_t b) {
                const auto& ua = *program.units[a];
                const auto& ub = *program.units[b];
                if (ua.module.name != ub.module.name) {
                    return ua.module.name < ub.module.name;
                }
                if (ua.package_id != ub.package_id) {
                    return ua.package_id < ub.package_id;
                }
                return ua.source->path < ub.source->path;
            };
            auto canonical_generic_less = [&](const std::pair<size_t, const Function*>& a,
                                              const std::pair<size_t, const Function*>& b) {
                if (a.first != b.first) {
                    return canonical_unit_less(a.first, b.first);
                }
                return a.second->link_name < b.second->link_name;
            };
            if (cgu.instances) {
                // Phase 3A / 7B: an instance shard depends on its provider units' declarations /
                // non-plain-body context and the exact generic templates it instantiates, not on
                // unrelated plain function bodies in those provider units.
                // Sort provider contexts and generic templates by canonical
                // `(module.name, package_id, source->path[, link_name])` rather than per-program
                // unit indices so `AGNI_STD_CACHE` keys are 100% independent of import order.
                field(hasher, cgu.std_instances ? "std_instance_shard" : "instance_shard");
                if (cgus.cross_unit_inline && !cgu.std_instances && !program.units.empty()) {
                    // G0.3 A3: instances may call into any package; which one is the root
                    // decides their callees' copy class. A pure-std shard only calls std.
                    field(hasher, "root=" + program.units[0]->package_id);
                }
                field(hasher, "instances=" + std::to_string(cgu.fns.size()));
                for (const auto& f : cgu.fns) {
                    field(hasher, f.function->link_name);
                }
                std::vector<size_t> ctx_units = cgu.providers;
                ctx_units.push_back(cgu.unit);
                std::sort(ctx_units.begin(), ctx_units.end());
                ctx_units.erase(std::unique(ctx_units.begin(), ctx_units.end()), ctx_units.end());
                std::sort(ctx_units.begin(), ctx_units.end(), canonical_unit_less);
                field(hasher, "provider-ctxs=" + std::to_string(ctx_units.size()));
                for (const auto index : ctx_units) {
                    field(hasher, provider_ctx(index));
                }
                auto tmpls = cgu.generic_providers;
                std::sort(tmpls.begin(), tmpls.end(), canonical_generic_less);
                field(hasher, "generic-templates=" + std::to_string(tmpls.size()));
                for (const auto& [u, tmpl] : tmpls) {
                    field(hasher, cached_generic_template_digest(u, *tmpl));
                }
            } else {
                field(hasher, "unit");
                field(hasher, unit_input(cgu.unit));
                if (cgus.cross_unit_inline && cgu.unit < cgus.unit_origins.size()) {
                    // G0.3 A3: copy thresholds hang on the callee's origin class. A unit calls
                    // only its own package and its dependencies, so its own class fixes the
                    // class of every callee (a dependency object serves any root but itself).
                    static constexpr const char* origins[] = {"origin=std", "origin=dep",
                                                              "origin=root"};
                    field(hasher, origins[static_cast<size_t>(cgus.unit_origins[cgu.unit])]);
                }
                field(hasher, cgu.statics ? "statics=1" : "statics=0");
                field(hasher, "fns=" + std::to_string(cgu.fns.size()));
                for (const auto& f : cgu.fns) {
                    field(hasher, f.function->link_name);
                }
                auto providers = cgu.providers;
                std::sort(providers.begin(), providers.end(), canonical_unit_less);
                field(hasher, "providers=" + std::to_string(providers.size()));
                for (const auto index : providers) {
                    field(hasher, provider_ctx(index));
                }
                auto tmpls = cgu.generic_providers;
                std::sort(tmpls.begin(), tmpls.end(), canonical_generic_less);
                field(hasher, "generic-templates=" + std::to_string(tmpls.size()));
                for (const auto& [u, tmpl] : tmpls) {
                    field(hasher, cached_generic_template_digest(u, *tmpl));
                }
            }
            // PF1.a (P-008): the transitive layout of the instances' type arguments.
            hash_layout_types(hasher, cgu.layout_types);
            if (cgu.entry && !program.units.empty()) {
                if (context.test_build || context.bench_build) {
                    const auto& root = *program.units[0];
                    field(hasher, context.bench_build ? "entry-benches" : "entry-tests");
                    for (const auto& unit : program.units) {
                        if (unit->shipped_std || unit->package_id != root.package_id) {
                            continue;
                        }
                        for (const auto& f : unit->module.functions) {
                            if (context.test_build && f.test) {
                                field(hasher, "t");
                                field(hasher, unit->module.name);
                                field(hasher, f.link_name);
                                field(hasher, f.test_panics);
                                field(hasher, f.test_name);
                                field(hasher, f.test_serial ? "1" : "0");
                                for (const auto& tag : f.test_tags) {
                                    field(hasher, "tag");
                                    field(hasher, tag);
                                }
                            } else if ((context.test_build || context.bench_build) && f.bench) {
                                field(hasher, "b");
                                field(hasher, unit->module.name);
                                field(hasher, f.link_name);
                                field(hasher, f.test_name);
                            }
                        }
                    }
                } else if (context.library.empty()) {
                    const bool posix =
                        program.target && std::string_view{program.target->os} != "windows";
                    bool args = false, ignore_sigpipe = false, main_thread = false,
                         executable = false;
                    for (const auto& unit : program.units) {
                        if (!unit->shipped_std) {
                            continue;
                        }
                        for (const auto& f : unit->module.functions) {
                            for (const auto& a : f.annotations) {
                                if (a.space != "runtime" || a.name != "hook" || !a.text) {
                                    continue;
                                }
                                if (*a.text == "args") {
                                    args = args || posix;
                                } else if (*a.text == "ignore_sigpipe") {
                                    ignore_sigpipe = ignore_sigpipe || posix;
                                } else if (*a.text == "main_thread") {
                                    main_thread = true;
                                } else if (*a.text == "executable") {
                                    executable = true;
                                }
                            }
                        }
                    }
                    std::string panic_hook;
                    bool panic_hook_external = false;
                    for (const auto& unit : program.units) {
                        for (const auto& f : unit->module.functions) {
                            if (f.panic_hook) {
                                panic_hook = f.link_name;
                                panic_hook_external = std::none_of(
                                    cgu.fns.begin(), cgu.fns.end(),
                                    [&](const auto& entry) { return entry.function == &f; });
                                break;
                            }
                        }
                        if (!panic_hook.empty()) {
                            break;
                        }
                    }
                    field(hasher, "entry-hooks");
                    field(hasher, std::string(1, args ? '1' : '0') + (ignore_sigpipe ? '1' : '0') +
                                      (main_thread ? '1' : '0') + (executable ? '1' : '0') +
                                      (panic_hook_external ? '1' : '0'));
                    field(hasher, panic_hook);
                }
            }
        }
        field(hasher, cgu.entry ? "entry=1" : "entry=0");
        if (cgu.std_instances) {
            // Canonical pure-`shipped_std` shard key is independent of project-specific shard
            // ordinal / total shard count so unrelated projects hit `AGNI_STD_CACHE`.
            field(hasher, "std_bucket=canonical");
        } else {
            field(hasher, std::to_string(cgu.bucket) + '/' + std::to_string(cgu.buckets));
        }
        keys.push_back(hasher.digest());
        if (active_work) {
            // A mixed instance shard belongs to the project, even if its first template
            // happens to be std. A whole-program key belongs to the entry module.
            const bool standard =
                cgu.instances ? cgu.std_instances : program.units[cgu.unit]->shipped_std;
            ++active_work->for_unit(standard).partition_keys_recomputed;
        }
    }
    return keys;
}

namespace {
// G0.3 A5: per-callee closure digest so editing an unrelated uncopied function in the provider
// unit keeps caller CGUs cached while preserving byte-identical codegen and panic/debug lines.
std::string copied_function_digest(const Program& program, const Partition& cgus, size_t unit_idx,
                                   const Function& root, UnitInputs& inputs,
                                   std::unordered_map<size_t, std::string>& provider_ctx_memo) {
    auto& ctx = provider_ctx_memo[unit_idx];
    if (ctx.empty()) {
        ctx = unit_provider_context_digest(program, unit_idx);
    }
    const auto& unit = *program.units.at(unit_idx);
    const auto& text = unit.source->text;
    Hasher hasher;
    hasher.update("crux-cgu-copied-fn-1\n");
    field(hasher, ctx);

    std::vector<const Function*> worklist{&root};
    std::unordered_set<const Function*> visited{&root};
    const size_t buckets = unit_idx < cgus.unit_buckets.size() ? cgus.unit_buckets[unit_idx] : 1;
    for (size_t wi = 0; wi < worklist.size(); ++wi) {
        const Function& cur = *worklist[wi];
        field(hasher, cur.link_name);
        const bool has_span = cur.span.start < cur.span.end && cur.span.end <= text.size();
        const bool has_body = cur.body && cur.body->span.start < cur.body->span.end &&
                              cur.body->span.end <= text.size();
        if (!has_span || !has_body) {
            field(hasher, "full-unit");
            field(hasher, inputs(unit_idx));
        } else {
            const auto [fn_line, fn_col] = unit.source->position(cur.span.start);
            const auto [body_line, body_col] = unit.source->position(cur.body->span.start);
            field(hasher, std::to_string(fn_line) + ':' + std::to_string(fn_col));
            field(hasher, std::to_string(body_line) + ':' + std::to_string(body_col));
            const size_t slice_start = std::min(cur.span.start, cur.body->span.start);
            const size_t slice_end = std::max(cur.span.end, cur.body->span.end);
            const std::string_view slice(text.data() + slice_start, slice_end - slice_start);
            if (auto* counter = inputs.bytes_hashed()) {
                *counter += slice.size();
            }
            field(hasher, slice);
            field(hasher, cur.inline_hint);
            std::string rep;
            rep.reserve(cur.replaces_parameters.size());
            for (const bool bit : cur.replaces_parameters) {
                rep.push_back(bit ? '1' : '0');
            }
            field(hasher, rep);
            for (const auto& tf : cur.target_features) {
                field(hasher, tf);
            }
        }
        if (cur.body) {
            std::vector<std::string_view> called;
            collect_body_calls_stmt(*cur.body, called);
            for (const auto callee_name : called) {
                const auto it = cgus.functions.find(callee_name);
                if (it == cgus.functions.end() || !it->second) {
                    continue;
                }
                const Function* next = it->second;
                const auto nu = cgus.function_units.find(next);
                if (nu != cgus.function_units.end() && nu->second == unit_idx &&
                    !cgu_visible(cgus, *next, buckets) && visited.insert(next).second) {
                    worklist.push_back(next);
                }
            }
        }
        if (cur.default_template) {
            const auto nu = cgus.function_units.find(cur.default_template);
            if (nu != cgus.function_units.end() && nu->second == unit_idx &&
                visited.insert(cur.default_template).second) {
                worklist.push_back(cur.default_template);
            }
        }
    }
    const auto digest = hasher.digest();
    return {reinterpret_cast<const char*>(digest.data()), digest.size()};
}
} // namespace

Digest copy_key(const Digest& secret, const Digest& base, const Program& program,
                const Partition& cgus, const std::vector<std::string>& callees, UnitInputs& inputs,
                size_t cgu_unit) {
    Hasher hasher(secret);
    hasher.update("crux-cgu-copy-3\n");
    field(hasher, base);
    field(hasher, std::to_string(callees.size()));
    std::unordered_map<size_t, std::string> provider_ctx_memo;
    for (const auto& entry_name : callees) {
        field(hasher, entry_name);
        const auto [name, loop_hot] = decode_cross_unit_callee(entry_name);
        const auto found = cgus.functions.find(name);
        const auto unit = found == cgus.functions.end() ? cgus.function_units.end()
                                                        : cgus.function_units.find(found->second);
        if (unit == cgus.function_units.end()) {
            field(hasher, "unknown"); // the program no longer has it: never a recorded answer
            continue;
        }
        const Function& f = *found->second;
        const auto from = copied_from(cgus, f, loop_hot, 0);
        if (!from) {
            // A call to the external symbol: only its signature (and the callee's flags the
            // call reads) is lowered here, masked by the consumer's split surface facets when
            // known.
            field(hasher, "call");
            if (cgu_unit < program.units.size() && program.units[cgu_unit] &&
                !program.units[cgu_unit]->shipped_std &&
                cgu_unit < program.consumed_surfaces.size() &&
                !program.consumed_surfaces[cgu_unit].empty()) {
                const auto mit = program.consumed_surfaces[cgu_unit].find(unit->second);
                const uint8_t mask = (mit != program.consumed_surfaces[cgu_unit].end() &&
                                      valid_surface_mask(mit->second))
                                         ? mit->second
                                         : surface_facet_mask(SurfaceFacet::Decl);
                field(hasher,
                      consumed_surface_digest({}, unit_surface_key(program, unit->second), mask,
                                              unit_has_replace_bit(program, unit->second),
                                              unit_split_surface_hash(program, unit->second)));
            } else {
                field(hasher, interface_surface_hash(program, unit->second));
            }
            continue;
        }
        // G0.3 A5: hash the copied callee's per-fn body closure + provider unit context instead
        // of the entire provider unit's source bytes.
        field(hasher, "copy");
        field(hasher, copied_function_digest(program, cgus, *from, f, inputs, provider_ctx_memo));
        if (f.instance) {
            // PF1.a: the clone's code depends on its type arguments' layouts.
            const auto index = cgus.instance_indices.find(&f);
            const auto layouts =
                index != cgus.instance_indices.end() &&
                        index->second < cgus.instance_layout_types.size()
                    ? layout_text(program, cgus.instance_layout_types[index->second])
                    : std::string();
            if (auto* counter = inputs.bytes_hashed()) {
                *counter += layouts.size();
            }
            field(hasher, hash_bytes(layouts));
        }
    }
    return hasher.digest();
}

Digest product_digest(const Digest& secret, std::string_view bytes) {
    Hasher hasher(secret);
    hasher.update("crux-file-1\n").update(bytes);
    return hasher.digest();
}
std::optional<FileDigest> file_product_digest(const Digest& secret, const fs::path& file,
                                              uint64_t limit) {
    Hasher hasher(secret);
    hasher.update("crux-file-1\n");
    const auto streamed = stream_file(hasher, file, limit);
    if (!streamed || streamed->more) {
        return std::nullopt;
    }
    return FileDigest{hasher.digest(), streamed->size};
}
bool matches_dev_runtime(const Digest& secret, const fs::path& file, const FileDigest& expected) {
    constexpr uint64_t max_bytes = uint64_t{512} << 20;
    const auto actual = file_product_digest(secret, file, max_bytes);
    return actual && actual->size == expected.size && digest_equal(actual->digest, expected.digest);
}
std::optional<Digest> executable_record(const Digest& secret, std::string_view link_identity,
                                        const std::vector<Digest>& keys, const fs::path& executable,
                                        FileDigest* product) {
    Hasher hasher(secret);
    hasher.update("crux-exe-1\n");
    field(hasher, link_identity);
    field(hasher, std::to_string(keys.size()));
    for (const auto& key : keys) {
        field(hasher, key);
    }
    Hasher file(secret);
    file.update("crux-file-1\n");
    // No size limit: a large executable must not fail every build.
    const auto streamed = stream_file(hasher, executable, UINT64_MAX, product ? &file : nullptr);
    if (!streamed) {
        return std::nullopt;
    }
    if (product) {
        *product = FileDigest{file.digest(), streamed->size};
    }
    return hasher.digest();
}
bool digest_equal(const Digest& a, const Digest& b) {
    unsigned char difference = 0;
    for (size_t i = 0; i < hash_size; ++i) {
        difference = static_cast<unsigned char>(difference | (a[i] ^ b[i]));
    }
    return difference == 0;
}

struct DigestHash {
    size_t operator()(const Digest& d) const noexcept {
        size_t h = 0;
        for (size_t i = 0; i < sizeof(size_t) && i < d.size(); ++i) {
            h = (h << 8) | d[i];
        }
        return h;
    }
};
std::optional<std::string> format_manifest(const Digest& secret, const Manifest& manifest) {
    if (manifest.cgus.size() > manifest_entry_limit) {
        return std::nullopt;
    }
    std::string body;
    body.reserve(manifest.cgus.size() * (4 + 2 * hex_size + 16) + 4 + hex_size + 1);
    for (const auto& entry : manifest.cgus) {
        body += "cgu " + to_hex(entry.key) + ' ' + to_hex(entry.digest) + ' ' +
                std::to_string(entry.size) + '\n';
    }
    body += "exe " + to_hex(manifest.executable) + '\n';
    return std::string(manifest_header) + "mac " + to_hex(manifest_mac(secret, body)) + '\n' + body;
}
size_t manifest_retention(size_t cgus) {
    constexpr size_t floor = 4096, ceiling = manifest_retention_ceiling;
    return std::min(ceiling, std::max(floor, cgus > ceiling ? ceiling : 4 * cgus));
}
Manifest next_manifest(const std::vector<ManifestEntry>& current, const Digest& executable,
                       const Manifest* previous) {
    Manifest next;
    next.executable = executable;
    // Keys are distinct per CGU (the unit path is keyed); a repeat would make the manifest
    // unreadable (parse_manifest refuses duplicates), so only the first is kept.
    const size_t retention = manifest_retention(current.size());
    next.cgus.reserve(std::min(retention, current.size() + (previous ? previous->cgus.size() : 0)));
    std::unordered_set<Digest, DigestHash> kept;
    kept.reserve(next.cgus.capacity() + 1);
    for (const auto& entry : current) {
        if (kept.insert(entry.key).second) {
            next.cgus.push_back(entry);
        }
    }
    if (previous) {
        const size_t retained_cap = manifest_retention(next.cgus.size());
        for (const auto& entry : previous->cgus) {
            if (next.cgus.size() >= retained_cap) {
                break;
            }
            if (kept.insert(entry.key).second) {
                next.cgus.push_back(entry);
            }
        }
    }
    return next;
}
std::optional<Manifest> parse_manifest(const Digest& secret, std::string_view bytes,
                                       size_t max_entries) {
    max_entries = std::min(max_entries, manifest_entry_limit);
    if (bytes.size() > manifest_size_bound(max_entries) || !bytes.starts_with(manifest_header)) {
        return std::nullopt;
    }
    bytes.remove_prefix(manifest_header.size());
    constexpr std::string_view mac_tag = "mac ";
    if (bytes.size() < mac_tag.size() + hex_size + 1 || !bytes.starts_with(mac_tag) ||
        bytes[mac_tag.size() + hex_size] != '\n') {
        return std::nullopt;
    }
    const auto recorded = parse_hex(bytes.substr(mac_tag.size(), hex_size));
    if (!recorded) {
        return std::nullopt;
    }
    bytes.remove_prefix(mac_tag.size() + hex_size + 1);
    // Authenticate before parsing: an unauthenticated body is never interpreted.
    if (!digest_equal(*recorded, manifest_mac(secret, bytes))) {
        return std::nullopt;
    }
    Manifest manifest;
    const size_t est = std::min(max_entries, bytes.size() / 138 + 1);
    manifest.cgus.reserve(est);
    std::unordered_set<Digest, DigestHash> seen;
    seen.reserve(est);
    while (true) {
        const auto end = bytes.find('\n');
        if (end == std::string_view::npos) {
            return std::nullopt;
        }
        const auto line = bytes.substr(0, end);
        bytes.remove_prefix(end + 1);
        if (line.starts_with("exe ")) {
            const auto executable = parse_hex(line.substr(4));
            if (!executable || !bytes.empty()) {
                return std::nullopt;
            }
            manifest.executable = *executable;
            return manifest;
        }
        // "cgu " + key + ' ' + digest + ' ' + size
        constexpr size_t fixed = 4 + hex_size + 1 + hex_size + 1;
        if (!line.starts_with("cgu ") || line.size() <= fixed || line[4 + hex_size] != ' ' ||
            line[fixed - 1] != ' ' || manifest.cgus.size() >= max_entries) {
            return std::nullopt;
        }
        const auto key = parse_hex(line.substr(4, hex_size));
        const auto digest = parse_hex(line.substr(4 + hex_size + 1, hex_size));
        const auto size = parse_size(line.substr(fixed));
        if (!key || !digest || !size || !seen.insert(*key).second) {
            return std::nullopt;
        }
        manifest.cgus.push_back({*key, *digest, *size});
    }
}
std::optional<Manifest> read_manifest(const Digest& secret, const fs::path& file,
                                      size_t max_entries) {
    max_entries = std::min(max_entries, manifest_entry_limit);
    try {
        const auto read = read_bounded(file, manifest_size_bound(max_entries));
        if (read.status != BoundedRead::Ok) {
            return std::nullopt;
        }
        return parse_manifest(secret, read.text, max_entries);
    } catch (const std::exception&) {
        return std::nullopt;
    }
}

namespace {
constexpr std::string_view copies_header = "crux-cgu-copies 1\n";
Digest copies_mac(const Digest& secret, std::string_view body) {
    Hasher hasher(secret);
    hasher.update("crux-cgu-copies-mac-1\n").update(body);
    return hasher.digest();
}
// "base " + hex + ' ' + count + '\n', then "fn " + name + '\n' per callee.
size_t copy_record_size(const CopyRecord& record) {
    size_t size = 5 + hex_size + 1 + std::to_string(record.callees.size()).size() + 1;
    for (const auto& name : record.callees) {
        size += 3 + name.size() + 1;
    }
    return size;
}
// A record format_copies can write and parse_copies reads back: names strictly ascending,
// non-empty, no '\n'.
bool well_formed(const CopyRecord& record) {
    for (size_t i = 0; i < record.callees.size(); ++i) {
        const auto& name = record.callees[i];
        if (name.empty() || name.find('\n') != std::string::npos ||
            (i > 0 && !(record.callees[i - 1] < name))) {
            return false;
        }
    }
    return true;
}
} // namespace
size_t copies_size_bound(size_t cgus) {
    constexpr size_t floor = size_t{16} << 20, per_cgu = size_t{64} << 10;
    const size_t limit = std::numeric_limits<size_t>::max() / per_cgu;
    return std::max(floor, (cgus > limit ? limit : cgus) * per_cgu);
}
std::string format_copies(const Digest& secret, const std::vector<CopyRecord>& records) {
    std::string body;
    for (const auto& record : records) {
        body += "base " + to_hex(record.base) + ' ' + std::to_string(record.callees.size()) + '\n';
        for (const auto& name : record.callees) {
            body += "fn ";
            body += name;
            body += '\n';
        }
    }
    return std::string(copies_header) + "mac " + to_hex(copies_mac(secret, body)) + '\n' + body;
}
std::optional<std::vector<CopyRecord>> next_copies(const std::vector<CopyRecord>& current,
                                                   const std::vector<CopyRecord>* previous,
                                                   size_t cgus) {
    const size_t bound = copies_size_bound(cgus);
    size_t size = copies_header.size() + 4 + hex_size + 1;
    std::vector<CopyRecord> next;
    std::set<Digest> kept;
    for (const auto& record : current) {
        // A repeated base (never: the unit path is keyed) or a name the grammar cannot hold
        // would make the file unreadable, so neither is written.
        if (!well_formed(record) || !kept.insert(record.base).second) {
            continue;
        }
        size += copy_record_size(record);
        next.push_back(record);
    }
    if (size > bound) {
        return std::nullopt;
    }
    if (previous) {
        const size_t retention = manifest_retention(cgus);
        for (const auto& record : *previous) {
            if (next.size() >= retention) {
                break;
            }
            const size_t more = copy_record_size(record);
            if (size + more > bound) {
                break;
            }
            if (well_formed(record) && kept.insert(record.base).second) {
                size += more;
                next.push_back(record);
            }
        }
    }
    return next;
}
std::optional<std::vector<CopyRecord>> parse_copies(const Digest& secret, std::string_view bytes,
                                                    size_t max_bytes) {
    if (bytes.size() > max_bytes || !bytes.starts_with(copies_header)) {
        return std::nullopt;
    }
    bytes.remove_prefix(copies_header.size());
    constexpr std::string_view mac_tag = "mac ";
    if (bytes.size() < mac_tag.size() + hex_size + 1 || !bytes.starts_with(mac_tag) ||
        bytes[mac_tag.size() + hex_size] != '\n') {
        return std::nullopt;
    }
    const auto recorded = parse_hex(bytes.substr(mac_tag.size(), hex_size));
    if (!recorded) {
        return std::nullopt;
    }
    bytes.remove_prefix(mac_tag.size() + hex_size + 1);
    // Authenticate before parsing: an unauthenticated body is never interpreted.
    if (!digest_equal(*recorded, copies_mac(secret, bytes))) {
        return std::nullopt;
    }
    std::vector<CopyRecord> records;
    std::set<Digest> seen;
    const auto next_line = [&]() -> std::optional<std::string_view> {
        const auto end = bytes.find('\n');
        if (end == std::string_view::npos) {
            return std::nullopt;
        }
        const auto line = bytes.substr(0, end);
        bytes.remove_prefix(end + 1);
        return line;
    };
    while (!bytes.empty()) {
        // "base " + key + ' ' + count
        const auto line = next_line();
        constexpr size_t fixed = 5 + hex_size + 1;
        if (!line || !line->starts_with("base ") || line->size() <= fixed ||
            (*line)[fixed - 1] != ' ') {
            return std::nullopt;
        }
        const auto base = parse_hex(line->substr(5, hex_size));
        // A count is bounded by the bytes left (each name line takes >= 5), so a forged count
        // never reserves or loops past the file.
        const auto count = parse_size(line->substr(fixed));
        if (!base || !count || *count > bytes.size() / 5 || !seen.insert(*base).second) {
            return std::nullopt;
        }
        CopyRecord record{*base, {}};
        record.callees.reserve(static_cast<size_t>(*count));
        for (uint64_t i = 0; i < *count; ++i) {
            const auto name = next_line();
            if (!name || !name->starts_with("fn ") || name->size() == 3) {
                return std::nullopt;
            }
            const auto text = name->substr(3);
            if (!record.callees.empty() && !(record.callees.back() < text)) {
                return std::nullopt;
            }
            record.callees.emplace_back(text);
        }
        records.push_back(std::move(record));
    }
    return records;
}
std::optional<std::vector<CopyRecord>> read_copies(const Digest& secret, const fs::path& file,
                                                   size_t max_bytes) {
    try {
        const auto read = read_bounded(file, max_bytes);
        if (read.status != BoundedRead::Ok) {
            return std::nullopt;
        }
        return parse_copies(secret, read.text, max_bytes);
    } catch (const std::exception&) {
        return std::nullopt;
    }
}

std::string probe_path_bytes(const fs::path& path) {
    const auto text = path.u8string();
    return {reinterpret_cast<const char*>(text.data()), text.size()};
}
std::string directory_listing_probe(const fs::path& dir) {
    std::error_code ec;
    fs::directory_iterator it(dir, ec);
    if (ec) {
        return "!";
    }
    std::vector<std::string> items;
    for (; it != fs::directory_iterator(); it.increment(ec)) {
        if (ec) {
            return "!";
        }
        std::error_code st_ec;
        const auto st = it->symlink_status(st_ec);
        char tag = 'o';
        if (!st_ec) {
            if (fs::is_symlink(st)) {
                tag = 's';
            } else if (fs::is_directory(st)) {
                tag = 'd';
            } else if (fs::is_regular_file(st)) {
                tag = 'f';
            }
        }
        std::string key = probe_path_bytes(it->path().filename());
        key.push_back('\0');
        key.push_back(tag);
        items.push_back(std::move(key));
    }
    if (items.empty()) {
        return "!empty";
    }
    std::sort(items.begin(), items.end());
    Hasher hasher;
    for (const auto& item : items) {
        field(hasher, item);
    }
    return hasher.hex_digest();
}
namespace {
bool path_exact_case(const fs::path& path) {
    const auto fname = path.filename();
    if (fname.empty() || fname == "." || fname == "..") {
        return true;
    }
#ifdef _WIN32
    const auto& native = fname.native();
    if (native.find_first_of(L"*?") == std::wstring::npos) {
        WIN32_FIND_DATAW data{};
        const HANDLE handle = FindFirstFileW(path.c_str(), &data);
        if (handle != INVALID_HANDLE_VALUE) {
            FindClose(handle);
            return std::wstring_view(data.cFileName) == native;
        }
        const DWORD err = GetLastError();
        if (err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND) {
            return false;
        }
        return true;
    }
#endif
    const auto parent = path.parent_path();
    if (parent.empty()) {
        return true;
    }
    std::error_code dir_err;
    fs::directory_iterator it(parent, dir_err);
    for (const fs::directory_iterator end; !dir_err && it != end; it.increment(dir_err)) {
        if (it->path().filename() == fname) {
            return true;
        }
    }
    return static_cast<bool>(dir_err);
}
} // namespace

std::string evaluate_probe(const InputProbe& probe) {
    try {
        const fs::path path(
            std::u8string(reinterpret_cast<const char8_t*>(probe.path.data()), probe.path.size()));
        std::error_code error;
        const auto flag = [&](bool value) { return error ? std::string("!") : value ? "1" : "0"; };
        switch (probe.kind) {
        case InputProbe::Exists: {
            const bool value = fs::exists(path, error);
            if (error) {
                return "!";
            }
            return flag(value && path_exact_case(path));
        }
        case InputProbe::Regular: {
            const bool value = fs::is_regular_file(path, error);
            return flag(value);
        }
        case InputProbe::Directory: {
            const bool value = fs::is_directory(path, error);
            return flag(value);
        }
        case InputProbe::Canonical: {
            const auto value = fs::canonical(path, error);
            return error ? "!" : probe_path_bytes(value);
        }
        case InputProbe::WeaklyCanonical: {
            const auto value = fs::weakly_canonical(path, error);
            return error ? "!" : probe_path_bytes(value);
        }
        case InputProbe::Equivalent: {
            const fs::path other(std::u8string(reinterpret_cast<const char8_t*>(probe.other.data()),
                                               probe.other.size()));
            const bool value = fs::equivalent(path, other, error);
            return flag(value);
        }
        case InputProbe::DirListing: {
            return directory_listing_probe(path);
        }
        }
    } catch (const std::exception&) {
        // A path the host cannot represent: never equal to a recorded result ("0", "1", "!" or
        // an absolute path).
        return "#";
    }
    return "!";
}

namespace {
constexpr std::string_view input_header = "crux-input-manifest 1\n";
constexpr std::string_view input_mac_domain = "crux-input-manifest-mac-1\n";
Digest input_mac(const Digest& secret, std::string_view body) {
    Hasher hasher(secret);
    hasher.update(input_mac_domain).update(body);
    return hasher.digest();
}
void put_field(std::string& out, std::string_view bytes) {
    out += std::to_string(bytes.size());
    out += ':';
    out += bytes;
}
bool probe_kind(char c) {
    return c == InputProbe::Exists || c == InputProbe::Regular || c == InputProbe::Directory ||
           c == InputProbe::Canonical || c == InputProbe::WeaklyCanonical ||
           c == InputProbe::Equivalent || c == InputProbe::DirListing;
}
// Strict reader over the authenticated body: every token is consumed exactly or the whole
// manifest is refused.
struct InputReader {
    std::string_view rest;
    bool literal(std::string_view text) {
        if (!rest.starts_with(text)) {
            return false;
        }
        rest.remove_prefix(text.size());
        return true;
    }
    std::optional<Digest> hex() {
        if (rest.size() < hex_size) {
            return std::nullopt;
        }
        auto value = parse_hex(rest.substr(0, hex_size));
        rest.remove_prefix(hex_size);
        return value;
    }
    // A decimal (parse_size grammar) ended by `end`.
    std::optional<uint64_t> number(char end) {
        const auto stop = rest.find(end);
        if (stop == std::string_view::npos) {
            return std::nullopt;
        }
        auto value = parse_size(rest.substr(0, stop));
        rest.remove_prefix(stop + 1);
        return value;
    }
    std::optional<std::string> field() {
        const auto size = number(':');
        if (!size || *size > rest.size()) {
            return std::nullopt;
        }
        std::string value(rest.substr(0, static_cast<size_t>(*size)));
        rest.remove_prefix(static_cast<size_t>(*size));
        return value;
    }
};
} // namespace

size_t input_manifest_size_bound() {
    return metadata_size_limit();
}
Digest input_context(const Digest& secret, const std::vector<std::string>& fields) {
    Hasher hasher(secret);
    hasher.update("crux-input-context-1\n");
    field(hasher, std::to_string(fields.size()));
    for (const auto& value : fields) {
        field(hasher, value);
    }
    return hasher.digest();
}
std::optional<std::string> format_input_manifest(const Digest& secret,
                                                 const InputManifest& manifest, size_t max_bytes) {
    std::string body;
    const size_t est = 256 + manifest.files.size() * 144 + manifest.probes.size() * 144;
    body.reserve(std::min(max_bytes, est));
    body += "context " + to_hex(manifest.context) + "\noutput ";
    put_field(body, manifest.output);
    body += "\ncgus " + to_hex(manifest.cgu_manifest) + ' ' + std::to_string(manifest.cgu_count) +
            "\nexe " + to_hex(manifest.executable) + '\n';
    for (const auto& file : manifest.files) {
        if (file.size > object_size_limit) {
            return std::nullopt;
        }
        body += "file " + to_hex(file.digest) + ' ' + std::to_string(file.size) + ' ';
        put_field(body, file.path);
        body += '\n';
        if (body.size() > max_bytes) {
            return std::nullopt;
        }
    }
    for (const auto& probe : manifest.probes) {
        body += "probe ";
        body += static_cast<char>(probe.kind);
        body += ' ';
        put_field(body, probe.path);
        body += ' ';
        put_field(body, probe.other);
        body += ' ';
        put_field(body, probe.result);
        body += '\n';
        if (body.size() > max_bytes) {
            return std::nullopt;
        }
    }
    body += "end\n";
    auto text = std::string(input_header) + "mac " + to_hex(input_mac(secret, body)) + '\n' + body;
    if (text.size() > max_bytes || manifest.files.empty() ||
        manifest.cgu_count > manifest_entry_limit) {
        return std::nullopt;
    }
    return text;
}
std::optional<InputManifest> parse_input_manifest(const Digest& secret, std::string_view bytes,
                                                  size_t max_bytes) {
    if (bytes.size() > max_bytes || !bytes.starts_with(input_header)) {
        return std::nullopt;
    }
    bytes.remove_prefix(input_header.size());
    constexpr std::string_view mac_tag = "mac ";
    if (bytes.size() < mac_tag.size() + hex_size + 1 || !bytes.starts_with(mac_tag) ||
        bytes[mac_tag.size() + hex_size] != '\n') {
        return std::nullopt;
    }
    const auto recorded = parse_hex(bytes.substr(mac_tag.size(), hex_size));
    if (!recorded) {
        return std::nullopt;
    }
    bytes.remove_prefix(mac_tag.size() + hex_size + 1);
    // Authenticate before parsing: an unauthenticated body is never interpreted.
    if (!digest_equal(*recorded, input_mac(secret, bytes))) {
        return std::nullopt;
    }
    InputReader in{bytes};
    InputManifest manifest;
    auto context = in.literal("context ") ? in.hex() : std::nullopt;
    if (!context || !in.literal("\noutput ")) {
        return std::nullopt;
    }
    auto output = in.field();
    auto cgus = output && in.literal("\ncgus ") ? in.hex() : std::nullopt;
    auto count = cgus && in.literal(" ") ? in.number('\n') : std::nullopt;
    auto executable = count && in.literal("exe ") ? in.hex() : std::nullopt;
    if (!executable || !in.literal("\n") || *count > manifest_entry_limit) {
        return std::nullopt;
    }
    manifest.context = *context;
    manifest.output = std::move(*output);
    manifest.cgu_manifest = *cgus;
    manifest.cgu_count = *count;
    manifest.executable = *executable;
    while (in.literal("file ")) {
        auto digest = in.hex();
        auto size = digest && in.literal(" ") ? in.number(' ') : std::nullopt;
        auto path = size ? in.field() : std::nullopt;
        if (!path || !in.literal("\n")) {
            return std::nullopt;
        }
        manifest.files.push_back({std::move(*path), *size, *digest});
    }
    if (manifest.files.empty()) {
        return std::nullopt;
    }
    while (in.literal("probe ")) {
        if (in.rest.size() < 2 || !probe_kind(in.rest[0]) || in.rest[1] != ' ') {
            return std::nullopt;
        }
        InputProbe probe;
        probe.kind = static_cast<InputProbe::Kind>(in.rest[0]);
        in.rest.remove_prefix(2);
        auto path = in.field();
        auto other = path && in.literal(" ") ? in.field() : std::nullopt;
        auto result = other && in.literal(" ") ? in.field() : std::nullopt;
        if (!result || !in.literal("\n")) {
            return std::nullopt;
        }
        probe.path = std::move(*path);
        probe.other = std::move(*other);
        probe.result = std::move(*result);
        manifest.probes.push_back(std::move(probe));
    }
    if (!in.literal("end\n") || !in.rest.empty()) {
        return std::nullopt;
    }
    return manifest;
}
std::optional<InputManifest> read_input_manifest(const Digest& secret, const fs::path& file,
                                                 size_t max_bytes) {
    try {
        const auto read = read_bounded(file, max_bytes);
        if (read.status != BoundedRead::Ok) {
            return std::nullopt;
        }
        return parse_input_manifest(secret, read.text, max_bytes);
    } catch (const std::exception&) {
        return std::nullopt;
    }
}

namespace {
constexpr std::string_view stat_index_header = "crux-stat-index-2\n";
constexpr std::string_view stat_index_mac_domain = "crux-stat-index-mac-2\n";

Digest stat_index_mac(const Digest& secret, std::string_view body) {
    Hasher hasher(secret);
    hasher.update(stat_index_mac_domain).update(body);
    return hasher.digest();
}

std::optional<uint64_t> parse_u64_strict(std::string_view text) {
    if (text.empty() || text.size() > 20 || (text.size() > 1 && text[0] == '0')) {
        return std::nullopt;
    }
    uint64_t value = 0;
    const auto [ptr, ec] = std::from_chars(text.data(), text.data() + text.size(), value);
    if (ec != std::errc{} || ptr != text.data() + text.size()) {
        return std::nullopt;
    }
    return value;
}

std::optional<int64_t> parse_i64_strict(std::string_view text) {
    if (text.empty() || text.size() > 20) {
        return std::nullopt;
    }
    const bool neg = text[0] == '-';
    const std::string_view digits = neg ? text.substr(1) : text;
    if (digits.empty() || (digits.size() > 1 && digits[0] == '0') || (neg && digits == "0")) {
        return std::nullopt;
    }
    int64_t value = 0;
    const auto [ptr, ec] = std::from_chars(text.data(), text.data() + text.size(), value);
    if (ec != std::errc{} || ptr != text.data() + text.size()) {
        return std::nullopt;
    }
    return value;
}

int64_t wall_now_ns() {
    const auto now = std::chrono::system_clock::now().time_since_epoch();
    return std::chrono::duration_cast<std::chrono::nanoseconds>(now).count();
}

bool stat_is_clean(const FileStatMeta& st, int64_t now_ns) {
    if (st.file_id_lo == 0 && st.file_id_hi == 0) {
        return false;
    }
    const int64_t newest_ns = std::max(st.mtime_ns, st.ctime_ns);
    if (st.mtime_ns <= 0 || newest_ns <= 0 || newest_ns > now_ns) {
        return false;
    }
    return (now_ns - newest_ns) >= stat_index_racily_clean_ns;
}

std::optional<std::string_view> stat_next_line(std::string_view& bytes) {
    const auto end = bytes.find('\n');
    if (end == std::string_view::npos) {
        return std::nullopt;
    }
    const auto line = bytes.substr(0, end);
    bytes.remove_prefix(end + 1);
    return line;
}

std::optional<std::string_view> stat_next_word(std::string_view& line) {
    const auto end = line.find(' ');
    if (end == std::string_view::npos) {
        return std::nullopt;
    }
    const auto token = line.substr(0, end);
    line.remove_prefix(end + 1);
    return token;
}
} // namespace

bool stat_index_bypassed() {
    return environment_value("AGNI_INTERNAL_VERIFY_INCREMENTAL") ==
               std::optional<std::string>("1") ||
           environment_value("AGNI_INTERNAL_NO_STAT_CACHE") == std::optional<std::string>("1");
}

std::optional<FileStatMeta> query_file_stat(const fs::path& file) {
#ifdef _WIN32
    const HANDLE handle = CreateFileW(
        file.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
        return std::nullopt;
    }
    struct Closer {
        HANDLE handle;
        ~Closer() {
            CloseHandle(handle);
        }
    } closer{handle};
    FILE_ATTRIBUTE_TAG_INFO tag{};
    if (!GetFileInformationByHandleEx(handle, FileAttributeTagInfo, &tag, sizeof tag) ||
        (tag.FileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0 ||
        ((tag.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0 &&
         IsReparseTagNameSurrogate(tag.ReparseTag))) {
        return std::nullopt;
    }
    BY_HANDLE_FILE_INFORMATION info{};
    if (!GetFileInformationByHandle(handle, &info) ||
        (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
        return std::nullopt;
    }
    auto filetime_to_unix_ns = [](uint64_t ft100) -> int64_t {
        constexpr uint64_t unix_epoch_ticks = 116444736000000000ULL;
        if (ft100 >= unix_epoch_ticks &&
            (ft100 - unix_epoch_ticks) <=
                static_cast<uint64_t>(std::numeric_limits<int64_t>::max()) / 100ULL) {
            return static_cast<int64_t>((ft100 - unix_epoch_ticks) * 100ULL);
        }
        return 0;
    };
    FileStatMeta meta;
    // Prefer 128-bit FILE_ID_INFO (ReFS / NTFS) when supported, falling back to 64-bit
    // BY_HANDLE_FILE_INFORMATION on older filesystems.
    FILE_ID_INFO fid{};
    if (GetFileInformationByHandleEx(handle, FileIdInfo, &fid, sizeof fid)) {
        meta.dev = static_cast<uint64_t>(fid.VolumeSerialNumber);
        uint64_t lo = 0;
        uint64_t hi = 0;
        for (size_t b = 0; b < 8; ++b) {
            lo |= static_cast<uint64_t>(fid.FileId.Identifier[b]) << (8U * b);
            hi |= static_cast<uint64_t>(fid.FileId.Identifier[8 + b]) << (8U * b);
        }
        meta.file_id_lo = lo;
        meta.file_id_hi = hi;
    } else {
        meta.dev = static_cast<uint64_t>(info.dwVolumeSerialNumber);
        meta.file_id_lo = (static_cast<uint64_t>(info.nFileIndexHigh) << 32U) |
                          static_cast<uint64_t>(info.nFileIndexLow);
        meta.file_id_hi = 0;
    }
    meta.size = (static_cast<uint64_t>(info.nFileSizeHigh) << 32U) |
                static_cast<uint64_t>(info.nFileSizeLow);
    FILE_BASIC_INFO basic{};
    if (GetFileInformationByHandleEx(handle, FileBasicInfo, &basic, sizeof basic)) {
        meta.mtime_ns =
            basic.LastWriteTime.QuadPart > 0
                ? filetime_to_unix_ns(static_cast<uint64_t>(basic.LastWriteTime.QuadPart))
                : 0;
        meta.ctime_ns = basic.ChangeTime.QuadPart > 0
                            ? filetime_to_unix_ns(static_cast<uint64_t>(basic.ChangeTime.QuadPart))
                            : 0;
    } else {
        const uint64_t ft100 = (static_cast<uint64_t>(info.ftLastWriteTime.dwHighDateTime) << 32U) |
                               static_cast<uint64_t>(info.ftLastWriteTime.dwLowDateTime);
        meta.mtime_ns = filetime_to_unix_ns(ft100);
        meta.ctime_ns = 0;
    }
    return meta;
#else
    struct stat st{};
    if (::lstat(file.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) {
        return std::nullopt;
    }
    auto timespec_to_ns = [](int64_t sec, int64_t nsec) -> int64_t {
        if (sec > 0 && sec < std::numeric_limits<int64_t>::max() / 1'000'000'000LL) {
            return sec * 1'000'000'000LL + nsec;
        }
        return 0;
    };
    FileStatMeta meta;
    meta.dev = static_cast<uint64_t>(st.st_dev);
    meta.file_id_lo = static_cast<uint64_t>(st.st_ino);
    meta.file_id_hi = 0;
    meta.size = static_cast<uint64_t>(st.st_size);
#if defined(__APPLE__)
    meta.mtime_ns = timespec_to_ns(static_cast<int64_t>(st.st_mtimespec.tv_sec),
                                   static_cast<int64_t>(st.st_mtimespec.tv_nsec));
    meta.ctime_ns = timespec_to_ns(static_cast<int64_t>(st.st_ctimespec.tv_sec),
                                   static_cast<int64_t>(st.st_ctimespec.tv_nsec));
#else
    meta.mtime_ns = timespec_to_ns(static_cast<int64_t>(st.st_mtim.tv_sec),
                                   static_cast<int64_t>(st.st_mtim.tv_nsec));
    meta.ctime_ns = timespec_to_ns(static_cast<int64_t>(st.st_ctim.tv_sec),
                                   static_cast<int64_t>(st.st_ctim.tv_nsec));
#endif
    return meta;
#endif
}

std::optional<std::string> format_stat_index(const Digest& secret,
                                             const std::vector<StatIndexEntry>& entries,
                                             size_t max_bytes) {
    const size_t limit = std::min(max_bytes, stat_index_max_bytes);
    if (entries.size() > stat_index_entry_limit) {
        return std::nullopt;
    }
    std::string body = "count " + std::to_string(entries.size()) + '\n';
    for (const auto& entry : entries) {
        if (entry.path.empty() || entry.path.find('\n') != std::string::npos) {
            return std::nullopt;
        }
        body +=
            "e " + std::to_string(entry.stat.dev) + ' ' + std::to_string(entry.stat.file_id_lo) +
            ' ' + std::to_string(entry.stat.file_id_hi) + ' ' + std::to_string(entry.stat.size) +
            ' ' + std::to_string(entry.stat.mtime_ns) + ' ' + std::to_string(entry.stat.ctime_ns) +
            ' ' + to_hex(entry.blake3_digest) + ' ' + to_hex(entry.product_digest) + ' ' +
            std::to_string(entry.path.size()) + ':' + entry.path + '\n';
        if (stat_index_header.size() + 4 + hex_size + 1 + body.size() > limit) {
            return std::nullopt;
        }
    }
    std::string text = std::string(stat_index_header) + "mac " +
                       to_hex(stat_index_mac(secret, body)) + '\n' + body;
    if (text.size() > limit) {
        return std::nullopt;
    }
    return text;
}

std::optional<std::vector<StatIndexEntry>>
parse_stat_index(const Digest& secret, std::string_view bytes, size_t max_bytes) {
    const size_t limit = std::min(max_bytes, stat_index_max_bytes);
    if (bytes.size() > limit || !bytes.starts_with(stat_index_header)) {
        return std::nullopt;
    }
    bytes.remove_prefix(stat_index_header.size());
    constexpr std::string_view mac_tag = "mac ";
    if (bytes.size() < mac_tag.size() + hex_size + 1 || !bytes.starts_with(mac_tag) ||
        bytes[mac_tag.size() + hex_size] != '\n') {
        return std::nullopt;
    }
    const auto recorded = parse_hex(bytes.substr(mac_tag.size(), hex_size));
    if (!recorded) {
        return std::nullopt;
    }
    bytes.remove_prefix(mac_tag.size() + hex_size + 1);
    if (!digest_equal(*recorded, stat_index_mac(secret, bytes))) {
        return std::nullopt;
    }
    const auto count_line = stat_next_line(bytes);
    if (!count_line || !count_line->starts_with("count ")) {
        return std::nullopt;
    }
    const auto count = parse_u64_strict(count_line->substr(6));
    // Minimum entry line is "e 0 0 0 0 0 0 <64hex> <64hex> 1:a\n" = 148 bytes.
    constexpr size_t min_entry_bytes = 148;
    if (!count || *count > stat_index_entry_limit || *count > bytes.size() / min_entry_bytes) {
        return std::nullopt;
    }
    std::vector<StatIndexEntry> out;
    out.reserve(static_cast<size_t>(*count));
    std::unordered_set<std::string> seen;
    seen.reserve(static_cast<size_t>(*count));
    for (uint64_t i = 0; i < *count; ++i) {
        auto line = stat_next_line(bytes);
        if (!line || !line->starts_with("e ")) {
            return std::nullopt;
        }
        line->remove_prefix(2);
        const auto dev_s = stat_next_word(*line);
        const auto id_lo_s = stat_next_word(*line);
        const auto id_hi_s = stat_next_word(*line);
        const auto size_s = stat_next_word(*line);
        const auto mtime_s = stat_next_word(*line);
        const auto ctime_s = stat_next_word(*line);
        const auto raw_s = stat_next_word(*line);
        const auto prod_s = stat_next_word(*line);
        if (!dev_s || !id_lo_s || !id_hi_s || !size_s || !mtime_s || !ctime_s || !raw_s ||
            !prod_s) {
            return std::nullopt;
        }
        const auto dev = parse_u64_strict(*dev_s);
        const auto id_lo = parse_u64_strict(*id_lo_s);
        const auto id_hi = parse_u64_strict(*id_hi_s);
        const auto size = parse_u64_strict(*size_s);
        const auto mtime = parse_i64_strict(*mtime_s);
        const auto ctime = parse_i64_strict(*ctime_s);
        const auto raw = parse_hex(*raw_s);
        const auto prod = parse_hex(*prod_s);
        const auto colon = line->find(':');
        if (!dev || !id_lo || !id_hi || !size || !mtime || !ctime || !raw || !prod ||
            colon == std::string_view::npos) {
            return std::nullopt;
        }
        const auto path_len = parse_u64_strict(line->substr(0, colon));
        if (!path_len || *path_len == 0 || *path_len != line->size() - colon - 1) {
            return std::nullopt;
        }
        std::string path(line->substr(colon + 1));
        if (!seen.insert(path).second) {
            return std::nullopt;
        }
        out.push_back(StatIndexEntry{
            std::move(path), {*dev, *id_lo, *id_hi, *size, *mtime, *ctime}, *raw, *prod});
    }
    if (!bytes.empty()) {
        return std::nullopt;
    }
    return out;
}

StatIndex::StatIndex(const Digest& secret, fs::path file, bool bypass)
    : secret_(secret), file_(std::move(file)), bypass_(bypass || stat_index_bypassed()) {
    if (bypass_ || file_.empty()) {
        return;
    }
    if (daemon_lookup_stat_index(file_, secret_, entries_)) {
        return;
    }
    try {
        std::error_code ec;
        if (!fs::is_regular_file(fs::symlink_status(file_, ec)) || ec) {
            return;
        }
        const auto read = read_bounded(file_, stat_index_max_bytes);
        if (read.status != BoundedRead::Ok) {
            return;
        }
        if (auto parsed = parse_stat_index(secret_, read.text, stat_index_max_bytes)) {
            entries_.reserve(parsed->size());
            for (auto& entry : *parsed) {
                std::string key = entry.path;
                entries_.emplace(std::move(key), std::move(entry));
            }
            daemon_store_stat_index(file_, secret_, entries_);
        }
    } catch (const std::exception&) {
        entries_.clear();
    }
}

std::optional<StatIndex::DualResult> StatIndex::resolve(const fs::path& file, uint64_t limit,
                                                        bool* hit, uint64_t* bytes_streamed) {
    if (hit) {
        *hit = false;
    }
    std::string key;
    std::optional<FileStatMeta> st_before;
    if (!bypass_) {
        st_before = query_file_stat(file);
        if (st_before) {
            if (st_before->size > limit) {
                return std::nullopt;
            }
            const int64_t now_ns = wall_now_ns();
            if (stat_is_clean(*st_before, now_ns)) {
                key = probe_path_bytes(file.lexically_normal());
                const std::shared_lock<std::shared_mutex> lock(mu_);
                if (const auto found = entries_.find(key);
                    found != entries_.end() && found->second.stat == *st_before) {
                    if (hit) {
                        *hit = true;
                    }
                    return DualResult{st_before->size, found->second.blake3_digest,
                                      found->second.product_digest};
                }
            }
        }
    }
    Hasher raw;
    Hasher prod(secret_);
    prod.update("crux-file-1\n");
    const auto streamed = stream_file(raw, file, limit, &prod, bytes_streamed);
    if (!streamed || streamed->more) {
        return std::nullopt;
    }
    const Digest raw_digest = raw.digest();
    const Digest prod_digest = prod.digest();
    if (!bypass_ && st_before) {
        if (const auto st_after = query_file_stat(file); st_after && *st_before == *st_after &&
                                                         st_after->size == streamed->size &&
                                                         stat_is_clean(*st_after, wall_now_ns())) {
            if (key.empty()) {
                key = probe_path_bytes(file.lexically_normal());
            }
            if (!key.empty() && key.find('\n') == std::string::npos) {
                const std::unique_lock<std::shared_mutex> lock(mu_);
                const auto existing = entries_.find(key);
                if (existing != entries_.end()) {
                    existing->second.stat = *st_after;
                    existing->second.blake3_digest = raw_digest;
                    existing->second.product_digest = prod_digest;
                    dirty_ = true;
                } else if (entries_.size() < stat_index_entry_limit) {
                    entries_.emplace(key, StatIndexEntry{key, *st_after, raw_digest, prod_digest});
                    dirty_ = true;
                }
            }
        }
    }
    return DualResult{streamed->size, raw_digest, prod_digest};
}

std::optional<FileDigest> StatIndex::product_digest_of(const fs::path& file, uint64_t limit,
                                                       bool* hit, uint64_t* streamed) {
    const auto got = resolve(file, limit, hit, streamed);
    if (!got) {
        return std::nullopt;
    }
    return FileDigest{got->product, got->size};
}

std::optional<FileDigest>
StatIndex::cached_product_digest(const fs::path& file, uint64_t limit,
                                 std::optional<FileStatMeta>* observed_stat) const {
    if (observed_stat) {
        observed_stat->reset();
    }
    if (bypass_) {
        return std::nullopt;
    }
    const auto st = query_file_stat(file);
    if (observed_stat) {
        *observed_stat = st;
    }
    if (!st || st->size > limit || !stat_is_clean(*st, wall_now_ns())) {
        return std::nullopt;
    }
    const std::string key = probe_path_bytes(file.lexically_normal());
    const std::shared_lock<std::shared_mutex> lock(mu_);
    const auto found = entries_.find(key);
    if (found == entries_.end() || !(found->second.stat == *st)) {
        return std::nullopt;
    }
    return FileDigest{found->second.product_digest, st->size};
}

void StatIndex::seed_if_clean(const fs::path& file, const std::optional<FileStatMeta>& st_before,
                              std::string_view bytes, const Digest& product_digest) {
    if (bypass_ || !st_before || st_before->size != bytes.size()) {
        return;
    }
    const auto st_after = query_file_stat(file);
    if (!st_after || !(*st_before == *st_after) || st_after->size != bytes.size() ||
        !stat_is_clean(*st_after, wall_now_ns())) {
        return;
    }
    const std::string key = probe_path_bytes(file.lexically_normal());
    if (key.empty() || key.find('\n') != std::string::npos) {
        return;
    }
    Hasher raw;
    raw.update(bytes);
    const Digest raw_digest = raw.digest();
    const std::unique_lock<std::shared_mutex> lock(mu_);
    const auto existing = entries_.find(key);
    if (existing != entries_.end()) {
        existing->second.stat = *st_after;
        existing->second.blake3_digest = raw_digest;
        existing->second.product_digest = product_digest;
        dirty_ = true;
    } else if (entries_.size() < stat_index_entry_limit) {
        entries_.emplace(key, StatIndexEntry{key, *st_after, raw_digest, product_digest});
        dirty_ = true;
    }
}

std::optional<std::string> StatIndex::raw_fingerprint_of(const fs::path& file, uint64_t limit,
                                                         bool* hit) {
    const auto got = resolve(file, limit, hit);
    if (!got) {
        return std::nullopt;
    }
    return to_hex(got->raw);
}

void StatIndex::save() const {
    if (bypass_ || file_.empty()) {
        return;
    }
    std::vector<StatIndexEntry> snapshot;
    {
        const std::shared_lock<std::shared_mutex> lock(mu_);
        if (!dirty_ || entries_.empty()) {
            return;
        }
        snapshot.reserve(entries_.size());
        for (const auto& [_, entry] : entries_) {
            snapshot.push_back(entry);
        }
    }
    std::sort(snapshot.begin(), snapshot.end(),
              [](const StatIndexEntry& a, const StatIndexEntry& b) { return a.path < b.path; });
    try {
        // Trim from the end if the serialized form exceeds stat_index_max_bytes.
        std::optional<std::string> formatted = format_stat_index(secret_, snapshot);
        while (!formatted && !snapshot.empty()) {
            snapshot.resize(snapshot.size() * 3 / 4);
            formatted = format_stat_index(secret_, snapshot);
        }
        if (formatted) {
            std::error_code ec;
            fs::create_directories(file_.parent_path(), ec);
            if (!ec) {
                // Concurrent-writer-safe atomic publish via unique per-process/counter temp file
                // (never a shared `.staged` name that races across parallel builds).
                static std::atomic<uint64_t> save_seq{0};
#ifdef _WIN32
                const auto pid = static_cast<unsigned long long>(_getpid());
#else
                const auto pid = static_cast<unsigned long long>(::getpid());
#endif
                const fs::path staged =
                    file_.parent_path() / ("." + file_.filename().string() + ".tmp-" +
                                           std::to_string(pid) + "-" + std::to_string(++save_seq));
                stage_file(staged, *formatted, file_);
                bool published = false;
                for (int attempt = 0;; ++attempt) {
                    fs::rename(staged, file_, ec);
                    if (!ec) {
                        published = true;
                        break;
                    }
                    if (attempt == 5) {
                        break;
                    }
#ifdef _WIN32
                    std::this_thread::sleep_for(std::chrono::milliseconds(4));
#else
                    break;
#endif
                }
                if (!published) {
                    try {
                        publish_file(staged, file_);
                        published = true;
                    } catch (const std::exception&) {
                        std::error_code ignored;
                        fs::remove(staged, ignored);
                    }
                }
                if (published) {
                    const std::shared_lock<std::shared_mutex> lock(mu_);
                    daemon_store_stat_index(file_, secret_, entries_);
                }
            }
        }
    } catch (const std::exception&) { // NOLINT(bugprone-empty-catch): best-effort stat-index write
        // Best effort: never fail a build on stat-index write contention.
    }
}

size_t StatIndex::size() const {
    const std::shared_lock<std::shared_mutex> lock(mu_);
    return entries_.size();
}

ObjectStore::ObjectStore(fs::path directory, const Digest& secret)
    : directory_(std::move(directory)), secret_(secret) {}
fs::path ObjectStore::path(const Digest& key) const {
    return directory_ / (to_hex(key) + ".o");
}
bool ObjectStore::get(const Digest& key, const Digest& digest, uint64_t size, StatIndex* stat_index,
                      ObjectReads* reads) const {
    const auto file = path(key);
    auto* bytes = reads ? &reads->bytes_streamed : nullptr;
    // Stat-index fast path (Phase 3A): when `stat_index` is active (disabled under
    // `--verify-incremental` unless `AGNI_INTERNAL_VERIFY_WITH_FAST_CACHES=1`, or under
    // `AGNI_INTERNAL_NO_STAT_CACHE=1`), unchanged objects whose `(dev, file_id, size, mtime,
    // ctime)` matches a MAC'd entry outside the 2-second racily-clean window skip re-reading the
    // file.
    if (stat_index && !stat_index->bypassed()) {
        const auto got =
            stat_index->product_digest_of(file, size, reads ? &reads->digest_hit : nullptr, bytes);
        return got && got->size == size && digest_equal(got->digest, digest);
    }
    // Full streaming verification (used when `stat_index` is null or bypassed, e.g. under
    // `--verify-incremental` or `ObjectStore::put`): reads at most `size + 1` bytes of a regular
    // non-link file and compares the keyed BLAKE3 `product_digest` against the MAC'd manifest.
    Hasher hasher(secret_);
    hasher.update("crux-file-1\n");
    const auto streamed = stream_file(hasher, file, size, nullptr, bytes);
    if (!streamed || streamed->size != size || streamed->more) {
        return false;
    }
    return digest_equal(hasher.digest(), digest);
}
fs::path ObjectStore::put(const Digest& key, const fs::path& staged, const Digest& digest,
                          uint64_t size) const {
    if (get(key, digest, size)) {
        return staged;
    }
    std::error_code error;
    const auto destination = path(key);
    // Windows: replacing a file another process holds open (an on-access scanner reading a just
    // written entry, or a concurrent build linking from it) fails with ERROR_ACCESS_DENIED for as
    // long as the handle lives. Scanner handles are short-lived, so a few short retries replace a
    // damaged entry; a lasting holder still leaves the object in staging (best effort, no error).
    for (int attempt = 0;; ++attempt) {
        fs::rename(staged, destination, error);
        if (!error || attempt == 7) {
            break;
        }
#ifdef _WIN32
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
#else
        break;
#endif
    }
    return error ? staged : destination;
}

// --- L4.2b Partition & Instance Placement Memoization ---

namespace {
constexpr std::string_view partition_memo_header = "crux-partition-memo 1\n";
constexpr std::string_view partition_memo_mac_domain = "crux-partition-memo-mac-1\n";

Digest partition_memo_mac(const Digest& secret, std::string_view body) {
    Hasher hasher(secret);
    hasher.update(partition_memo_mac_domain).update(body);
    return hasher.digest();
}

void append_len_prefixed(std::string& out, std::string_view bytes) {
    char buf[32];
    const auto [ptr, ec] = std::to_chars(buf, buf + sizeof(buf) - 1, bytes.size());
    size_t len = ec == std::errc{} ? static_cast<size_t>(ptr - buf) : 0;
    buf[len++] = ':';
    out.append(buf, len);
    out.append(bytes);
}

std::optional<std::string_view> take_len_prefixed_sv(std::string_view& cur, size_t max_len) {
    const size_t colon = cur.find(':');
    if (colon == std::string_view::npos || colon == 0) {
        return std::nullopt;
    }
    const std::string_view len_sv = cur.substr(0, colon);
    size_t len = 0;
    const auto [ptr, ec] = std::from_chars(len_sv.data(), len_sv.data() + len_sv.size(), len);
    if (ec != std::errc{} || ptr != len_sv.data() + len_sv.size() || len > max_len) {
        return std::nullopt;
    }
    cur.remove_prefix(colon + 1);
    if (len > cur.size()) {
        return std::nullopt;
    }
    const std::string_view out = cur.substr(0, len);
    cur.remove_prefix(len);
    return out;
}

std::optional<uint64_t> take_len_u64_sv(std::string_view& cur) {
    const auto sv = take_len_prefixed_sv(cur, 32);
    if (!sv || sv->empty()) {
        return std::nullopt;
    }
    uint64_t val = 0;
    const auto [ptr, ec] = std::from_chars(sv->data(), sv->data() + sv->size(), val);
    if (ec != std::errc{} || ptr != sv->data() + sv->size()) {
        return std::nullopt;
    }
    return val;
}

bool valid_canonical_const_arg(std::string_view sv) {
    if (sv.empty()) {
        return false;
    }
    const bool negative = sv.front() == '-';
    const std::string_view digits = negative ? sv.substr(1) : sv;
    if (digits.empty() || (digits.size() > 1 && digits.front() == '0') ||
        (negative && digits == "0")) {
        return false;
    }
    using UnsignedWide = unsigned _BitInt(256);
    constexpr UnsignedWide sign_bit = UnsignedWide{1} << 255;
    const UnsignedWide limit = negative ? sign_bit : (sign_bit - 1);
    UnsignedWide acc = 0;
    for (const char ch : digits) {
        if (ch < '0' || ch > '9') {
            return false;
        }
        const UnsignedWide d = static_cast<UnsignedWide>(ch - '0');
        if (acc > (limit - d) / 10) {
            return false;
        }
        acc = acc * 10 + d;
    }
    return true;
}

bool encode_memo_type_into(const Program& program, const Type& type, std::string& out,
                           size_t depth) {
    if (depth > summary_effect_depth_limit) {
        return false;
    }
    switch (type.form) {
    case Type::Named: {
        if (type.is_tuple_type()) {
            out.push_back('T');
            append_len_prefixed(out, type.name.str());
            append_len_prefixed(out, std::to_string(type.params->size()));
            for (const auto& elem : *type.params) {
                if (!encode_memo_type_into(program, elem, out, depth + 1)) {
                    return false;
                }
            }
            return true;
        }
        if (type.simd()) {
            out.push_back('S');
            append_len_prefixed(out, std::to_string(type.length));
            return encode_memo_type_into(program, *type.element, out, depth + 1);
        }
        if (program.structures) {
            if (const auto s = program.structures->find(type.name);
                s != program.structures->end() && s->second->instance_of) {
                out.append("GS");
                append_len_prefixed(out, type.name.str());
                append_len_prefixed(out, s->second->instance_of->type.name.str());
                append_len_prefixed(out, std::to_string(s->second->instance_args.size()));
                for (const auto& arg : s->second->instance_args) {
                    if (!encode_memo_type_into(program, arg, out, depth + 1)) {
                        return false;
                    }
                }
                return true;
            }
        }
        if (program.enumerations) {
            if (const auto e = program.enumerations->find(type.name);
                e != program.enumerations->end() && e->second->instance_of) {
                out.append("GE");
                append_len_prefixed(out, type.name.str());
                append_len_prefixed(out, e->second->instance_of->type.name.str());
                append_len_prefixed(out, std::to_string(e->second->instance_args.size()));
                for (const auto& arg : e->second->instance_args) {
                    if (!encode_memo_type_into(program, arg, out, depth + 1)) {
                        return false;
                    }
                }
                return true;
            }
        }
        out.push_back('N');
        append_len_prefixed(out, type.name.str());
        return true;
    }
    case Type::Tuple:
        if (!type.params) {
            return false;
        }
        out.push_back('u');
        append_len_prefixed(out, std::to_string(type.params->size()));
        for (const auto& elem : *type.params) {
            if (!encode_memo_type_into(program, elem, out, depth + 1)) {
                return false;
            }
        }
        return true;
    case Type::Optional:
    case Type::SharedReference:
    case Type::MutableReference:
    case Type::Owner:
    case Type::Pointer:
    case Type::ConstPointer: {
        if (!type.element) {
            return false;
        }
        const char tag = type.form == Type::Optional           ? '?'
                         : type.form == Type::SharedReference  ? '&'
                         : type.form == Type::MutableReference ? 'M'
                         : type.form == Type::Owner            ? 'O'
                         : type.form == Type::Pointer          ? 'P'
                                                               : 'C';
        out.push_back(tag);
        return encode_memo_type_into(program, *type.element, out, depth + 1);
    }
    case Type::Result:
        if (!type.element || !type.error) {
            return false;
        }
        out.push_back('R');
        return encode_memo_type_into(program, *type.element, out, depth + 1) &&
               encode_memo_type_into(program, *type.error, out, depth + 1);
    case Type::Array:
        if (!type.element || type.length_expr) {
            return false;
        }
        out.push_back('A');
        append_len_prefixed(out, std::to_string(type.length));
        return encode_memo_type_into(program, *type.element, out, depth + 1);
    case Type::FnPointer: {
        if (!type.params || !type.element) {
            return false;
        }
        const char* abi_str = abi_name(type.fn_abi());
        if (!abi_str) {
            return false;
        }
        out.push_back('F');
        out.push_back(type.c_fn_pointer() ? '1' : '0');
        out.push_back(type.c_variadic() ? '1' : '0');
        append_len_prefixed(out, abi_str);
        append_len_prefixed(out, std::to_string(type.params->size()));
        for (const auto& param : *type.params) {
            if (!encode_memo_type_into(program, param, out, depth + 1)) {
                return false;
            }
        }
        return encode_memo_type_into(program, *type.element, out, depth + 1);
    }
    case Type::Interface: {
        const std::string_view full = type.name.str();
        std::string_view kind;
        if (full.starts_with("Fn(")) {
            kind = "Fn";
        } else if (full.starts_with("FnMut(")) {
            kind = "FnMut";
        } else if (full.starts_with("FnOnce(")) {
            kind = "FnOnce";
        }
        if (!kind.empty() && type.params && type.element) {
            out.push_back('f');
            append_len_prefixed(out, kind);
            append_len_prefixed(out, std::to_string(type.params->size()));
            for (const auto& param : *type.params) {
                if (!encode_memo_type_into(program, param, out, depth + 1)) {
                    return false;
                }
            }
            return encode_memo_type_into(program, *type.element, out, depth + 1);
        }
        out.push_back('I');
        append_len_prefixed(out, full);
        return true;
    }
    case Type::Parameter:
        return false;
    }
    return false;
}

std::optional<Type> decode_memo_type_from(const Program& program, std::string_view& cur,
                                          size_t depth) {
    if (depth > summary_effect_depth_limit || cur.empty()) {
        return std::nullopt;
    }
    const char tag = cur.front();
    cur.remove_prefix(1);
    auto decode_list = [&](size_t n) -> std::optional<std::vector<Type>> {
        if (n > summary_effect_arg_limit) {
            return std::nullopt;
        }
        std::vector<Type> items;
        items.reserve(n);
        for (size_t i = 0; i < n; ++i) {
            auto item = decode_memo_type_from(program, cur, depth + 1);
            if (!item) {
                return std::nullopt;
            }
            items.push_back(std::move(*item));
        }
        return items;
    };
    switch (tag) {
    case 'N': {
        const auto sv = take_len_prefixed_sv(cur, summary_effect_str_limit);
        if (!sv || sv->empty()) {
            return std::nullopt;
        }
        const TypeName tn{std::string(*sv)};
        if (Type{tn}.bits() > 0 || *sv == "void" || *sv == "never") {
            return canonical_type(tn);
        }
        if (const Type cand{tn}; const_argument(cand)) {
            return valid_canonical_const_arg(*sv) ? std::optional<Type>(cand) : std::nullopt;
        }
        if (program.structures) {
            if (const auto s = program.structures->find(*sv); s != program.structures->end()) {
                if (s->second->poisoned || !s->second->generics.empty()) {
                    return std::nullopt;
                }
                return s->second->type;
            }
        }
        if (program.enumerations) {
            if (const auto e = program.enumerations->find(*sv); e != program.enumerations->end()) {
                if (e->second->poisoned || !e->second->generics.empty()) {
                    return std::nullopt;
                }
                return e->second->type;
            }
        }
        return std::nullopt;
    }
    case 'S': {
        const auto lanes = take_len_u64_sv(cur);
        auto lane = decode_memo_type_from(program, cur, depth + 1);
        if (!lanes || *lanes == 0 || !lane) {
            return std::nullopt;
        }
        return Type::simd_of(*lane, *lanes);
    }
    case 'T': {
        const auto name = take_len_prefixed_sv(cur, summary_effect_str_limit);
        const auto count = take_len_u64_sv(cur);
        if (!name || !count) {
            return std::nullopt;
        }
        auto elems = decode_list(*count);
        if (!elems || !program.structures) {
            return std::nullopt;
        }
        const auto s = program.structures->find(*name);
        if (s == program.structures->end() || s->second->poisoned || !s->second->tuple ||
            s->second->instance_args.size() != elems->size()) {
            return std::nullopt;
        }
        return s->second->type;
    }
    case 'u': {
        const auto count = take_len_u64_sv(cur);
        if (!count) {
            return std::nullopt;
        }
        auto elems = decode_list(*count);
        if (!elems || elems->size() < 2) {
            return std::nullopt;
        }
        return Type::tuple(std::move(*elems));
    }
    case 'G': {
        if (cur.empty()) {
            return std::nullopt;
        }
        const char kind = cur.front();
        cur.remove_prefix(1);
        const auto concrete = take_len_prefixed_sv(cur, summary_effect_str_limit);
        const auto tpl_name = take_len_prefixed_sv(cur, summary_effect_str_limit);
        const auto count = take_len_u64_sv(cur);
        if (!concrete || !tpl_name || !count) {
            return std::nullopt;
        }
        auto args = decode_list(*count);
        if (!args) {
            return std::nullopt;
        }
        if (kind == 'S' && program.structures) {
            const auto s = program.structures->find(*concrete);
            if (s != program.structures->end() && !s->second->poisoned && s->second->instance_of &&
                s->second->instance_of->type.name == *tpl_name &&
                s->second->instance_args.size() == args->size()) {
                return s->second->type;
            }
            return std::nullopt;
        }
        if (kind == 'E' && program.enumerations) {
            const auto e = program.enumerations->find(*concrete);
            if (e != program.enumerations->end() && !e->second->poisoned &&
                e->second->instance_of && e->second->instance_of->type.name == *tpl_name &&
                e->second->instance_args.size() == args->size()) {
                return e->second->type;
            }
            return std::nullopt;
        }
        return std::nullopt;
    }
    case '?':
    case '&':
    case 'M':
    case 'O':
    case 'P':
    case 'C': {
        auto elem = decode_memo_type_from(program, cur, depth + 1);
        if (!elem) {
            return std::nullopt;
        }
        const Type::Form form = tag == '?'   ? Type::Optional
                                : tag == '&' ? Type::SharedReference
                                : tag == 'M' ? Type::MutableReference
                                : tag == 'O' ? Type::Owner
                                : tag == 'P' ? Type::Pointer
                                             : Type::ConstPointer;
        return Type::compose(form, std::move(*elem));
    }
    case 'R': {
        auto ok = decode_memo_type_from(program, cur, depth + 1);
        auto err = decode_memo_type_from(program, cur, depth + 1);
        if (!ok || !err) {
            return std::nullopt;
        }
        return Type::result(std::move(*ok), std::move(*err));
    }
    case 'A': {
        const auto len = take_len_u64_sv(cur);
        auto elem = decode_memo_type_from(program, cur, depth + 1);
        if (!len || !elem) {
            return std::nullopt;
        }
        return Type::array(std::move(*elem), *len);
    }
    case 'F': {
        if (cur.size() < 2) {
            return std::nullopt;
        }
        const char c_abi_ch = cur[0];
        const char var_ch = cur[1];
        if ((c_abi_ch != '0' && c_abi_ch != '1') || (var_ch != '0' && var_ch != '1')) {
            return std::nullopt;
        }
        cur.remove_prefix(2);
        const auto abi_sv = take_len_prefixed_sv(cur, 64);
        const auto abi = abi_sv ? parse_abi(*abi_sv) : std::nullopt;
        const auto count = take_len_u64_sv(cur);
        if (!abi || !count) {
            return std::nullopt;
        }
        auto params = decode_list(*count);
        auto res = decode_memo_type_from(program, cur, depth + 1);
        if (!params || !res) {
            return std::nullopt;
        }
        return Type::function_pointer(std::move(*params), std::move(*res), c_abi_ch == '1',
                                      var_ch == '1', *abi);
    }
    case 'f': {
        const auto kind_sv = take_len_prefixed_sv(cur, 32);
        const auto count = take_len_u64_sv(cur);
        if (!kind_sv || !count ||
            (*kind_sv != "Fn" && *kind_sv != "FnMut" && *kind_sv != "FnOnce")) {
            return std::nullopt;
        }
        auto params = decode_list(*count);
        auto res = decode_memo_type_from(program, cur, depth + 1);
        if (!params || !res) {
            return std::nullopt;
        }
        return Type::fn_interface_type(std::string(*kind_sv), std::move(*params), std::move(*res));
    }
    case 'I': {
        const auto iface_name = take_len_prefixed_sv(cur, summary_effect_str_limit);
        if (!iface_name || iface_name->empty()) {
            return std::nullopt;
        }
        bool known = false;
        for (const auto& u : program.units) {
            for (const auto& iface : u->module.interfaces) {
                if (iface.module_name.size() + 1 + iface.name.size() == iface_name->size() &&
                    iface_name->starts_with(iface.module_name) &&
                    (*iface_name)[iface.module_name.size()] == '.' &&
                    iface_name->ends_with(iface.name)) {
                    known = true;
                    break;
                }
            }
            if (known) {
                break;
            }
        }
        if (!known) {
            return std::nullopt;
        }
        Type referent{TypeName(std::string(*iface_name))};
        referent.form = Type::Interface;
        return referent;
    }
    default:
        return std::nullopt;
    }
}

std::string partition_compiler_fingerprint(const Program& program) {
    if (program.body_summaries && !program.body_summaries->context.empty()) {
        const std::string_view ctx = program.body_summaries->context;
        const size_t nl = ctx.find('\n');
        return std::string(nl == std::string_view::npos ? ctx : ctx.substr(0, nl));
    }
    static const std::string cached = [] {
        const auto exe = executable_path();
        if (exe.empty()) {
            return std::string();
        }
        if (const auto st = query_file_stat(exe)) {
            return exe.string() + ":" + std::to_string(st->size) + ":" +
                   std::to_string(st->mtime_ns) + ":" + std::to_string(st->ctime_ns);
        }
        return exe.string();
    }();
    return cached;
}

std::string encode_recorded_effect_token(const RecordedEffect& fx) {
    std::string out = "fx:";
    out += std::to_string(static_cast<int>(fx.kind));
    out.push_back(':');
    append_len_prefixed(out, fx.primary);
    append_len_prefixed(out, fx.member);
    append_len_prefixed(out, std::to_string(fx.args.size()));
    for (const auto& a : fx.args) {
        append_len_prefixed(out, a);
    }
    return out;
}

template <class OnName> bool collect_memo_concrete_nominals(const Type& t, OnName&& on_name) {
    if (t.form == Type::Named && !t.element && !t.error && !t.params) {
        const std::string_view sv = t.name.str();
        if (sv.empty() || (sv[0] != '(' && sv.find('.') == std::string_view::npos)) {
            return false;
        }
        if (!(t.traits && t.traits->parametric)) {
            on_name(sv);
            return false;
        }
        return true;
    }
    bool parametric = t.form == Type::Parameter || (t.traits && t.traits->parametric) ||
                      (t.form == Type::Array && t.length_expr != nullptr);
    if (t.element && collect_memo_concrete_nominals(*t.element, on_name)) {
        parametric = true;
    }
    if (t.error && collect_memo_concrete_nominals(*t.error, on_name)) {
        parametric = true;
    }
    if (t.params) {
        for (const auto& p : *t.params) {
            if (collect_memo_concrete_nominals(p, on_name)) {
                parametric = true;
            }
        }
    }
    if (!parametric && t.form == Type::Named && !t.name.empty() && t.name != "void") {
        on_name(std::string_view(t.name.str()));
    }
    return parametric;
}

Digest unit_effect_multiset_digest(const Program& program, size_t index,
                                   const SummaryReachMap* summary_reach) {
    const auto& unit = *program.units.at(index);
    std::vector<std::string> items;
    auto add_type_nominals = [&](std::string_view tag, const Type& t) {
        collect_memo_concrete_nominals(t, [&](std::string_view nom) {
            std::string entry(tag);
            entry.append(nom);
            items.push_back(std::move(entry));
        });
    };
    auto add_call = [&](std::string_view tag, const InstanceCall& call) {
        std::string entry(tag);
        append_len_prefixed(entry, call.generic->link_name);
        append_len_prefixed(entry, std::to_string(call.args.size()));
        for (const auto& a : call.args) {
            std::string enc;
            if (encode_memo_type_into(program, a, enc, 0)) {
                append_len_prefixed(entry, enc);
            } else {
                append_len_prefixed(entry, "?");
                append_len_prefixed(entry, a.name.str());
            }
        }
        items.push_back(std::move(entry));
    };

    const bool skipped = program.body_summaries && program.body_summaries->skips(index);
    const bool use_summary_fx = program.body_summaries && !unit.shipped_std &&
                                !unit.snapshot_hydrated &&
                                (skipped || index < program.body_summaries->recorded.size());
    if (use_summary_fx) {
        const auto& fxs = skipped ? program.body_summaries->used[index]->effects
                                  : program.body_summaries->recorded[index];
        for (const auto& fx : fxs) {
            items.push_back(encode_recorded_effect_token(fx));
        }
    }
    if (skipped && summary_reach && index < program.body_summaries->predict.size()) {
        const auto& pred = program.body_summaries->predict[index];
        const std::string key(reinterpret_cast<const char*>(pred.data()), pred.size());
        if (const auto u_it = summary_reach->units.find(key); u_it != summary_reach->units.end()) {
            for (const auto& [fn_name, sr] : u_it->second) {
                items.push_back("sr:" + fn_name);
                for (const auto& callee : sr.callees) {
                    items.push_back("src:" + callee);
                }
                for (const auto& nom : sr.nominal_types) {
                    items.push_back("srn:" + nom);
                }
            }
        }
    }

    auto visit_non_generic = [&](const Function& f) {
        if (!f.generics.empty()) {
            return;
        }
        add_type_nominals("sig:", f.result);
        for (const auto& p : f.parameters) {
            add_type_nominals("sig:", p.type);
        }
        if (f.async_op) {
            add_type_nominals("sig:", f.async_op->type);
        }
        if (f.summary_skipped || !f.body) {
            return;
        }
        if (use_summary_fx && summary_plain_function(f)) {
            items.push_back("sr:" + f.link_name);
            std::vector<std::string> callees;
            std::vector<std::string> nominals;
            auto record_type = [&](const Type& root_type) {
                collect_memo_concrete_nominals(
                    root_type, [&](std::string_view nom) { nominals.emplace_back(nom); });
            };
            auto record_link = [&](std::string_view link) {
                if (!link.empty()) {
                    callees.emplace_back(link);
                }
            };
            record_type(f.result);
            for (const auto& p : f.parameters) {
                record_type(p.type);
            }
            if (f.async_op) {
                record_type(f.async_op->type);
            }
            if (f.async_poll) {
                record_link(f.async_poll->link_name);
            }
            if (f.async_body) {
                record_link(f.async_body->link_name);
            }
            std::function<void(const Expr&)> walk_plain = [&](const Expr& e) {
                if (!e.link_name.empty() && e.kind != Expr::Cast) {
                    record_link(e.link_name);
                }
                if (e.kind == Expr::Cast &&
                    (e.dyn_interface || e.type.interface_reference() || e.type.owned_closure())) {
                    for (const auto& slot : e.field_names) {
                        record_link(slot);
                    }
                    if (e.dyn_interface && !e.args.empty() && e.args[0] &&
                        e.args[0]->type.element) {
                        const Type& concrete = *e.args[0]->type.element;
                        std::string_view key = concrete.name.str();
                        if (program.structures) {
                            if (const auto st = program.structures->find(concrete.name);
                                st != program.structures->end() && st->second->instance_of) {
                                key = st->second->instance_of->type.name.str();
                            }
                        }
                        if (program.enumerations && key == concrete.name.str()) {
                            if (const auto en = program.enumerations->find(concrete.name);
                                en != program.enumerations->end() && en->second->instance_of) {
                                key = en->second->instance_of->type.name.str();
                            }
                        }
                        const std::string lookup_key(key);
                        for (const auto& req : e.dyn_interface->requirements) {
                            const auto met = program.conformance_methods.find(
                                {e.dyn_interface, lookup_key, "", req.name});
                            if (met != program.conformance_methods.end() && met->second.first &&
                                met->second.first->generics.empty()) {
                                record_link(met->second.first->link_name);
                            }
                        }
                    }
                }
            };
            typed_walk::walk_reach_stmt_impl(*f.body, walk_plain, record_type);
            std::sort(callees.begin(), callees.end());
            callees.erase(std::unique(callees.begin(), callees.end()), callees.end());
            for (const auto& c : callees) {
                items.push_back("src:" + c);
            }
            std::sort(nominals.begin(), nominals.end());
            nominals.erase(std::unique(nominals.begin(), nominals.end()), nominals.end());
            for (const auto& nom : nominals) {
                items.push_back("srn:" + nom);
            }
            return;
        }
        std::function<void(const Expr&)> walk_expr;
        auto on_type = [&](const Type& t) { add_type_nominals("nom:", t); };
        walk_expr = [&](const Expr& e) {
            if (e.instance_call && e.instance_call->generic && !e.instance_call->generic->builtin) {
                add_call("inst:", *e.instance_call);
            }
            if (!e.link_name.empty() && e.kind != Expr::Cast) {
                items.push_back("call:" + e.link_name.str());
            }
            if (e.kind == Expr::Cast &&
                (e.dyn_interface || e.type.interface_reference() || e.type.owned_closure())) {
                for (const auto& slot : e.field_names) {
                    items.push_back("slot:" + slot);
                }
                if (e.dyn_slot_calls) {
                    for (const auto& call : *e.dyn_slot_calls) {
                        if (call && call->generic && !call->generic->builtin) {
                            add_call("dyn:", *call);
                        }
                    }
                }
            }
        };
        typed_walk::walk_reach_stmt_impl(*f.body, walk_expr, on_type);
    };
    for (const auto& f : unit.module.functions) {
        visit_non_generic(f);
    }
    for (const auto& fp : unit.module.synthesized_methods) {
        visit_non_generic(*fp);
    }
    for (const auto& g : unit.module.globals) {
        if (g.is_static) {
            add_type_nominals("stat:", g.type);
        }
    }

    std::sort(items.begin(), items.end());
    Hasher hasher;
    hasher.update("crux-unit-fx-multiset-1\n");
    field(hasher, std::to_string(items.size()));
    for (const auto& item : items) {
        field(hasher, item);
    }
    return hasher.digest();
}

Digest unit_placement_digest(const Digest& secret, const Program& program, size_t index,
                             const SummaryReachMap* summary_reach) {
    const auto& unit = *program.units.at(index);
    const auto& text = unit.source->text;
    Hasher hasher(secret);
    hasher.update("crux-unit-placement-2\n");
    field(hasher, unit_provider_context_digest(program, index));
    // PartitionMemo caches the exact per-CGU `non_generic_fns` list, so include every function's
    // link_name (including private helpers and closures omitted from the downstream provider ctx).
    field(hasher, "allfns=" + std::to_string(unit.module.functions.size()));
    for (const auto& f : unit.module.functions) {
        field(hasher, f.link_name);
    }
    field(hasher, "allsynth=" + std::to_string(unit.module.synthesized_methods.size()));
    for (const auto& fp : unit.module.synthesized_methods) {
        if (fp) {
            field(hasher, fp->link_name);
        }
    }
    field(hasher, unit_effect_multiset_digest(program, index, summary_reach));

    // Generic template body slices (unit_provider_context_digest masks generic bodies).
    std::vector<const Function*> templates;
    for (const auto& f : unit.module.functions) {
        if (!f.generics.empty()) {
            templates.push_back(&f);
        }
    }
    for (const auto& fp : unit.module.synthesized_methods) {
        if (!fp->generics.empty()) {
            templates.push_back(fp.get());
        }
    }
    field(hasher, "tpls=" + std::to_string(templates.size()));
    for (const Function* tmpl : templates) {
        field(hasher, tmpl->link_name);
        const bool has_span = tmpl->span.start < tmpl->span.end && tmpl->span.end <= text.size();
        const bool has_body = tmpl->body && tmpl->body->span.start < tmpl->body->span.end &&
                              tmpl->body->span.end <= text.size();
        if (!has_span || !has_body) {
            field(hasher, "no-slice");
        } else {
            const auto [fn_line, fn_col] = unit.source->position(tmpl->span.start);
            const auto [body_line, body_col] = unit.source->position(tmpl->body->span.start);
            field(hasher, std::to_string(fn_line) + ':' + std::to_string(fn_col));
            field(hasher, std::to_string(body_line) + ':' + std::to_string(body_col));
            const size_t s0 = std::min(tmpl->span.start, tmpl->body->span.start);
            const size_t s1 = std::max(tmpl->span.end, tmpl->body->span.end);
            field(hasher, hash_bytes(std::string_view(text.data() + s0, s1 - s0)));
        }
    }

    // D36 LPT bucket assignment weights when unit exceeds 64 KiB.
    constexpr size_t bucket_bytes = 65536;
    const size_t bytes = text.size();
    const size_t buckets = std::max<size_t>(1, bytes == 0 ? 0 : (bytes - 1) / bucket_bytes + 1);
    field(hasher, "buckets=" + std::to_string(buckets));
    if (buckets > 1) {
        auto hash_fn_weight = [&](const Function& f) {
            if (!f.generics.empty()) {
                return;
            }
            const size_t sw = f.span.end > f.span.start ? f.span.end - f.span.start : 0;
            const size_t pw = f.async_poll && f.async_poll->span.end > f.async_poll->span.start
                                  ? f.async_poll->span.end - f.async_poll->span.start
                                  : 0;
            field(hasher, f.link_name);
            field(hasher, std::to_string(sw + 64 + pw));
        };
        for (const auto& f : unit.module.functions) {
            hash_fn_weight(f);
        }
        for (const auto& fp : unit.module.synthesized_methods) {
            hash_fn_weight(*fp);
        }
    }
    return hasher.digest();
}

Digest digest_from_raw(std::string_view raw) {
    Digest out{};
    if (raw.size() == out.size()) {
        std::memcpy(out.data(), raw.data(), out.size());
    }
    return out;
}

bool parse_u64_decimal(std::string_view sv, uint64_t& out) {
    if (sv.empty()) {
        return false;
    }
    const auto [ptr, ec] = std::from_chars(sv.data(), sv.data() + sv.size(), out);
    return ec == std::errc{} && ptr == sv.data() + sv.size();
}
} // namespace

size_t partition_memo_size_bound(size_t units) {
    const uint64_t floor = uint64_t{16} << 20;
    const uint64_t scaled = floor + static_cast<uint64_t>(units) * 8192;
    return static_cast<size_t>(std::min<uint64_t>(scaled, partition_memo_max_bytes));
}

bool partition_memo_enabled() {
    if (const auto val = environment_value("AGNI_INTERNAL_PARTITION_MEMO")) {
        if (*val == "off" || *val == "0" || *val == "false") {
            return false;
        }
    }
    return true;
}

std::optional<fs::path> partition_memo_directory() {
    if (const auto val = agni_env("PARTITION_CACHE"); val && !val->empty()) {
        return fs::path(*val).lexically_normal();
    }
    const auto secret_path = cache_secret_path();
    if (secret_path.empty() || secret_path.parent_path().empty()) {
        return std::nullopt;
    }
    return (secret_path.parent_path() / "partition-memo").lexically_normal();
}

std::string encode_memo_type(const Program& program, const Type& type) {
    std::string out;
    if (!encode_memo_type_into(program, type, out, 0)) {
        return {};
    }
    return out;
}

std::optional<Type> decode_memo_type(const Program& program, std::string_view encoded) {
    if (encoded.empty()) {
        return std::nullopt;
    }
    std::string_view cur = encoded;
    auto t = decode_memo_type_from(program, cur, 0);
    if (!t || !cur.empty()) {
        return std::nullopt;
    }
    return t;
}

Digest compute_partition_slot_key(const Digest& secret, const Program& program, int opt_level,
                                  const ReachabilityOptions& reach_opts) {
    Hasher hasher(secret);
    hasher.update("crux-partition-slot-1\n");
    field(hasher, partition_compiler_fingerprint(program));
    field(hasher, std::to_string(opt_level));
    const auto o2_env = environment_value("AGNI_INTERNAL_O2_CGUS");
    field(hasher, o2_env && *o2_env == "whole" ? "whole" : "module");
    const auto inst_env = environment_value("AGNI_INTERNAL_INSTANCES");
    field(hasher, inst_env && *inst_env == "copies" ? "copies" : "owned");
    field(hasher, reach_opts.disabled ? "reach=0" : "reach=1");
    field(hasher, reach_opts.is_exec ? "exec=1" : "exec=0");
    field(hasher, reach_opts.library ? "lib=1" : "lib=0");
    field(hasher, reach_opts.test_build ? "test=1" : "test=0");
    field(hasher, reach_opts.bench_build ? "bench=1" : "bench=0");
    field(hasher, reach_opts.whole_program ? "whole=1" : "whole=0");
    field(hasher, reach_opts.fuzz_target);
    field(hasher, program.target ? target_description_json(*program.target) : "");
    if (!program.units.empty()) {
        field(hasher, program.units[0]->source->path);
        field(hasher, program.units[0]->package_id);
    }
    return hasher.digest();
}

PartitionMemoKeyInfo compute_partition_memo_key(const Digest& secret, const Program& program,
                                                int opt_level,
                                                const ReachabilityOptions& reach_opts,
                                                const SummaryReachMap* summary_reach,
                                                const PartitionMemo* candidate) {
    PartitionMemoKeyInfo info;
    info.slot_key = compute_partition_slot_key(secret, program, opt_level, reach_opts);
    const size_t n = program.units.size();
    info.unit_placements.resize(n);

    std::vector<size_t> missing_units;
    missing_units.reserve(n);
    const bool can_reuse_placements = candidate && candidate->unit_inputs.size() == n &&
                                      candidate->unit_placements.size() == n &&
                                      digest_equal(candidate->slot_key, info.slot_key);
    for (size_t u = 0; u < n; ++u) {
        if (can_reuse_placements && program.body_summaries && program.body_summaries->skips(u) &&
            program.body_summaries->used[u] &&
            digest_equal(program.body_summaries->used[u]->input, candidate->unit_inputs[u])) {
            info.unit_placements[u] = candidate->unit_placements[u];
        } else {
            missing_units.push_back(u);
        }
    }
    if (!missing_units.empty()) {
        precompute_interface_surfaces(program, default_workers(missing_units.size()));
        const auto escaped =
            run_pool(default_workers(missing_units.size()), missing_units.size(), [&](size_t idx) {
                const size_t u = missing_units[idx];
                info.unit_placements[u] = unit_placement_digest(secret, program, u, summary_reach);
                return true;
            });
        for (const auto& error : escaped) {
            if (error) {
                std::rethrow_exception(error);
            }
        }
    }

    if (!candidate) {
        info.unit_inputs.resize(n);
        if (n > 0) {
            const auto raw_inputs = unit_input_digests(program, default_workers(n));
            for (size_t u = 0; u < n; ++u) {
                info.unit_inputs[u] = digest_from_raw(raw_inputs[u]);
            }
        }
    }

    Hasher prog_hasher(secret);
    prog_hasher.update("crux-partition-program-1\n");
    field(prog_hasher, info.slot_key);
    field(prog_hasher, std::to_string(program.order.size()));
    for (const size_t u : program.order) {
        const auto& unit = *program.units[u];
        field(prog_hasher, std::to_string(u));
        field(prog_hasher, unit.module.name);
        field(prog_hasher, unit.package_id);
        field(prog_hasher, unit.source->path);
        field(prog_hasher, unit.shipped_std ? "std=1" : "std=0");
        field(prog_hasher, info.unit_placements[u]);
    }
    info.program_digest = prog_hasher.digest();
    return info;
}

std::optional<std::string> format_partition_memo(const Digest& secret, const PartitionMemo& memo) {
    if (memo.unit_inputs.size() > partition_memo_unit_limit ||
        memo.unit_placements.size() != memo.unit_inputs.size() ||
        memo.instances.size() > partition_memo_instance_limit ||
        memo.cgus.size() > partition_memo_cgu_limit) {
        return std::nullopt;
    }
    std::string body;
    body.reserve(4096 + memo.unit_inputs.size() * 140 + memo.instances.size() * 128 +
                 memo.cgus.size() * 96);
    body += "slot " + to_hex(memo.slot_key) + '\n';
    body += "program " + to_hex(memo.program_digest) + '\n';
    body += "flags " + std::string(memo.instances_owned ? "1 " : "0 ") +
            (memo.cross_unit_inline ? "1 " : "0 ") + (memo.reachability_pruned ? "1 " : "0 ") +
            std::to_string(memo.instances_placed) + '\n';

    body += "units " + std::to_string(memo.unit_inputs.size()) + '\n';
    for (size_t u = 0; u < memo.unit_inputs.size(); ++u) {
        body += "u " + to_hex(memo.unit_inputs[u]) + ' ' + to_hex(memo.unit_placements[u]) + '\n';
    }

    auto put_len_str = [&](std::string_view sv) { append_len_prefixed(body, sv); };
    body += "exports " + std::to_string(memo.exported_fns.size()) + '\n';
    for (const auto& name : memo.exported_fns) {
        body += "x ";
        put_len_str(name);
        body.push_back('\n');
    }

    auto write_refs = [&](std::string_view sec, std::string_view tag,
                          const std::vector<MemoFnRef>& refs) {
        body += std::string(sec) + ' ' + std::to_string(refs.size()) + '\n';
        for (const auto& ref : refs) {
            body += std::string(tag) + ' ' + std::to_string(ref.unit) + ' ';
            put_len_str(ref.link_name);
            body.push_back('\n');
        }
    };
    write_refs("extfns", "ef", memo.reached_extern_functions);
    write_refs("extglobs", "eg", memo.reached_extern_globals);
    write_refs("constfor", "cf", memo.const_for_fns);

    body += "instances " + std::to_string(memo.instances.size()) + '\n';
    for (const auto& inst : memo.instances) {
        body += "i " + std::to_string(inst.unit) + (inst.is_async_poll ? " 1 " : " 0 ");
        put_len_str(inst.template_link_name);
        body.push_back(' ');
        put_len_str(inst.link_name);
        body += ' ' + std::to_string(inst.encoded_args.size());
        for (const auto& a : inst.encoded_args) {
            body.push_back(' ');
            put_len_str(a);
        }
        body += ' ' + std::to_string(inst.layout_types.size());
        for (const auto& lt : inst.layout_types) {
            body.push_back(' ');
            put_len_str(lt);
        }
        body.push_back('\n');
    }

    body += "cgus " + std::to_string(memo.cgus.size()) + '\n';
    for (const auto& cgu : memo.cgus) {
        body += "c " + std::to_string(cgu.unit) + ' ' + std::to_string(cgu.bucket) + ' ' +
                std::to_string(cgu.buckets) + (cgu.entry ? " 1" : " 0") +
                (cgu.whole_program ? " 1" : " 0") + (cgu.statics ? " 1" : " 0") +
                (cgu.instances ? " 1" : " 0") + (cgu.std_instances ? " 1 " : " 0 ") +
                std::to_string(cgu.non_generic_fns.size()) + ' ' +
                std::to_string(cgu.placed_instances.size()) + ' ' +
                std::to_string(cgu.providers.size()) + ' ' +
                std::to_string(cgu.generic_providers.size()) + ' ' +
                std::to_string(cgu.layout_types.size()) + '\n';
        for (const auto& fn : cgu.non_generic_fns) {
            body += "fn " + std::to_string(fn.unit) + ' ';
            put_len_str(fn.link_name);
            body.push_back('\n');
        }
        for (const uint32_t idx : cgu.placed_instances) {
            body += "ii " + std::to_string(idx) + '\n';
        }
        for (const uint32_t p : cgu.providers) {
            body += "pv " + std::to_string(p) + '\n';
        }
        for (const auto& gp : cgu.generic_providers) {
            body += "gp " + std::to_string(gp.unit) + ' ';
            put_len_str(gp.link_name);
            body.push_back('\n');
        }
        for (const auto& lt : cgu.layout_types) {
            body += "lt ";
            put_len_str(lt);
            body.push_back('\n');
        }
    }

    if (partition_memo_header.size() + 69 + body.size() > partition_memo_max_bytes) {
        return std::nullopt;
    }
    return std::string(partition_memo_header) + "mac " + to_hex(partition_memo_mac(secret, body)) +
           '\n' + body;
}

std::optional<PartitionMemo> parse_partition_memo(const Digest& secret, std::string_view bytes,
                                                  size_t max_bytes) {
    if (bytes.size() > max_bytes || !bytes.starts_with(partition_memo_header)) {
        return std::nullopt;
    }
    bytes.remove_prefix(partition_memo_header.size());
    if (!bytes.starts_with("mac ")) {
        return std::nullopt;
    }
    bytes.remove_prefix(4);
    const size_t mac_nl = bytes.find('\n');
    if (mac_nl == std::string_view::npos) {
        return std::nullopt;
    }
    const auto recorded_mac = parse_hex(bytes.substr(0, mac_nl));
    if (!recorded_mac) {
        return std::nullopt;
    }
    bytes.remove_prefix(mac_nl + 1);
    if (!digest_equal(*recorded_mac, partition_memo_mac(secret, bytes))) {
        return std::nullopt;
    }

    auto next_line = [&]() -> std::optional<std::string_view> {
        const size_t nl = bytes.find('\n');
        if (nl == std::string_view::npos) {
            return std::nullopt;
        }
        const std::string_view line = bytes.substr(0, nl);
        bytes.remove_prefix(nl + 1);
        return line;
    };
    auto next_token = [](std::string_view& line) -> std::optional<std::string_view> {
        while (!line.empty() && line.front() == ' ') {
            line.remove_prefix(1);
        }
        if (line.empty()) {
            return std::nullopt;
        }
        const size_t sp = line.find(' ');
        const std::string_view tok = line.substr(0, sp);
        line.remove_prefix(sp == std::string_view::npos ? line.size() : sp + 1);
        return tok;
    };
    auto parse_bool_tok = [](std::string_view tok, bool& out) -> bool {
        if (tok == "0") {
            out = false;
            return true;
        }
        if (tok == "1") {
            out = true;
            return true;
        }
        return false;
    };
    auto parse_u32_tok = [](std::string_view tok, uint32_t& out) -> bool {
        uint64_t val = 0;
        if (!parse_u64_decimal(tok, val) || val > UINT32_MAX) {
            return false;
        }
        out = static_cast<uint32_t>(val);
        return true;
    };
    auto take_len_field = [](std::string_view& line, std::string& out) -> bool {
        while (!line.empty() && line.front() == ' ') {
            line.remove_prefix(1);
        }
        const auto sv = take_len_prefixed_sv(line, summary_effect_str_limit);
        if (!sv) {
            return false;
        }
        out.assign(*sv);
        if (!line.empty() && line.front() == ' ') {
            line.remove_prefix(1);
        }
        return true;
    };

    PartitionMemo memo;
    auto l_slot = next_line();
    auto l_prog = next_line();
    auto l_flags = next_line();
    if (!l_slot || !l_prog || !l_flags || !l_slot->starts_with("slot ") ||
        !l_prog->starts_with("program ") || !l_flags->starts_with("flags ")) {
        return std::nullopt;
    }
    const auto d_slot = parse_hex(l_slot->substr(5));
    const auto d_prog = parse_hex(l_prog->substr(8));
    if (!d_slot || !d_prog) {
        return std::nullopt;
    }
    memo.slot_key = *d_slot;
    memo.program_digest = *d_prog;

    std::string_view fl = l_flags->substr(6);
    auto t0 = next_token(fl), t1 = next_token(fl), t2 = next_token(fl), t3 = next_token(fl);
    if (!t0 || !t1 || !t2 || !t3 || next_token(fl) || !parse_bool_tok(*t0, memo.instances_owned) ||
        !parse_bool_tok(*t1, memo.cross_unit_inline) ||
        !parse_bool_tok(*t2, memo.reachability_pruned) ||
        !parse_u64_decimal(*t3, memo.instances_placed)) {
        return std::nullopt;
    }

    auto l_units = next_line();
    uint64_t unit_count = 0;
    if (!l_units || !l_units->starts_with("units ") ||
        !parse_u64_decimal(l_units->substr(6), unit_count) ||
        unit_count > partition_memo_unit_limit) {
        return std::nullopt;
    }
    memo.unit_inputs.reserve(static_cast<size_t>(unit_count));
    memo.unit_placements.reserve(static_cast<size_t>(unit_count));
    for (uint64_t u = 0; u < unit_count; ++u) {
        auto lu = next_line();
        if (!lu || !lu->starts_with("u ")) {
            return std::nullopt;
        }
        std::string_view sv = lu->substr(2);
        auto h0 = next_token(sv), h1 = next_token(sv);
        if (!h0 || !h1 || next_token(sv)) {
            return std::nullopt;
        }
        auto d0 = parse_hex(*h0), d1 = parse_hex(*h1);
        if (!d0 || !d1) {
            return std::nullopt;
        }
        memo.unit_inputs.push_back(*d0);
        memo.unit_placements.push_back(*d1);
    }

    auto l_exp = next_line();
    uint64_t exp_count = 0;
    if (!l_exp || !l_exp->starts_with("exports ") ||
        !parse_u64_decimal(l_exp->substr(8), exp_count) || exp_count > partition_memo_fn_limit) {
        return std::nullopt;
    }
    memo.exported_fns.reserve(static_cast<size_t>(exp_count));
    for (uint64_t i = 0; i < exp_count; ++i) {
        auto lx = next_line();
        if (!lx || !lx->starts_with("x ")) {
            return std::nullopt;
        }
        std::string_view sv = lx->substr(2);
        std::string name;
        if (!take_len_field(sv, name) || !sv.empty()) {
            return std::nullopt;
        }
        memo.exported_fns.push_back(std::move(name));
    }

    auto read_refs = [&](std::string_view sec, std::string_view tag,
                         std::vector<MemoFnRef>& out) -> bool {
        auto lh = next_line();
        uint64_t cnt = 0;
        if (!lh || !lh->starts_with(sec) || lh->size() <= sec.size() || (*lh)[sec.size()] != ' ' ||
            !parse_u64_decimal(lh->substr(sec.size() + 1), cnt) || cnt > partition_memo_fn_limit) {
            return false;
        }
        out.reserve(static_cast<size_t>(cnt));
        for (uint64_t i = 0; i < cnt; ++i) {
            auto lr = next_line();
            if (!lr || !lr->starts_with(tag) || lr->size() <= tag.size() ||
                (*lr)[tag.size()] != ' ') {
                return false;
            }
            std::string_view sv = lr->substr(tag.size() + 1);
            auto ut = next_token(sv);
            MemoFnRef ref;
            if (!ut || !parse_u32_tok(*ut, ref.unit) || ref.unit >= unit_count ||
                !take_len_field(sv, ref.link_name) || ref.link_name.empty() || !sv.empty()) {
                return false;
            }
            out.push_back(std::move(ref));
        }
        return true;
    };
    if (!read_refs("extfns", "ef", memo.reached_extern_functions) ||
        !read_refs("extglobs", "eg", memo.reached_extern_globals) ||
        !read_refs("constfor", "cf", memo.const_for_fns)) {
        return std::nullopt;
    }

    auto l_insts = next_line();
    uint64_t inst_count = 0;
    if (!l_insts || !l_insts->starts_with("instances ") ||
        !parse_u64_decimal(l_insts->substr(10), inst_count) ||
        inst_count > partition_memo_instance_limit) {
        return std::nullopt;
    }
    memo.instances.reserve(static_cast<size_t>(inst_count));
    for (uint64_t i = 0; i < inst_count; ++i) {
        auto li = next_line();
        if (!li || !li->starts_with("i ")) {
            return std::nullopt;
        }
        std::string_view sv = li->substr(2);
        MemoInstanceSpec spec;
        auto ut = next_token(sv), pt = next_token(sv);
        if (!ut || !pt || !parse_u32_tok(*ut, spec.unit) || spec.unit >= unit_count ||
            !parse_bool_tok(*pt, spec.is_async_poll) ||
            !take_len_field(sv, spec.template_link_name) || spec.template_link_name.empty() ||
            !take_len_field(sv, spec.link_name) || spec.link_name.empty()) {
            return std::nullopt;
        }
        auto ac_tok = next_token(sv);
        uint64_t argc = 0;
        if (!ac_tok || !parse_u64_decimal(*ac_tok, argc) || argc > summary_effect_arg_limit) {
            return std::nullopt;
        }
        spec.encoded_args.resize(static_cast<size_t>(argc));
        for (uint64_t k = 0; k < argc; ++k) {
            if (!take_len_field(sv, spec.encoded_args[static_cast<size_t>(k)])) {
                return std::nullopt;
            }
        }
        auto lc_tok = next_token(sv);
        uint64_t layoutc = 0;
        if (!lc_tok || !parse_u64_decimal(*lc_tok, layoutc) || layoutc > partition_memo_fn_limit) {
            return std::nullopt;
        }
        spec.layout_types.resize(static_cast<size_t>(layoutc));
        for (uint64_t k = 0; k < layoutc; ++k) {
            if (!take_len_field(sv, spec.layout_types[static_cast<size_t>(k)])) {
                return std::nullopt;
            }
        }
        if (!sv.empty()) {
            return std::nullopt;
        }
        memo.instances.push_back(std::move(spec));
    }

    auto l_cgus = next_line();
    uint64_t cgu_count = 0;
    if (!l_cgus || !l_cgus->starts_with("cgus ") ||
        !parse_u64_decimal(l_cgus->substr(5), cgu_count) || cgu_count > partition_memo_cgu_limit) {
        return std::nullopt;
    }
    memo.cgus.reserve(static_cast<size_t>(cgu_count));
    for (uint64_t c = 0; c < cgu_count; ++c) {
        auto lc = next_line();
        if (!lc || !lc->starts_with("c ")) {
            return std::nullopt;
        }
        std::string_view sv = lc->substr(2);
        MemoCguSpec cgu;
        auto tok_u = next_token(sv), tok_b = next_token(sv), tok_bs = next_token(sv);
        auto tok_en = next_token(sv), tok_wh = next_token(sv), tok_st = next_token(sv);
        auto tok_in = next_token(sv), tok_si = next_token(sv);
        auto tok_ng = next_token(sv), tok_pi = next_token(sv), tok_pv = next_token(sv);
        auto tok_gp = next_token(sv), tok_lt = next_token(sv);
        uint64_t ngc = 0, pic = 0, pvc = 0, gpc = 0, ltc = 0;
        if (!tok_u || !tok_b || !tok_bs || !tok_en || !tok_wh || !tok_st || !tok_in || !tok_si ||
            !tok_ng || !tok_pi || !tok_pv || !tok_gp || !tok_lt || next_token(sv) ||
            !parse_u32_tok(*tok_u, cgu.unit) || (unit_count > 0 && cgu.unit >= unit_count) ||
            !parse_u32_tok(*tok_b, cgu.bucket) || !parse_u32_tok(*tok_bs, cgu.buckets) ||
            !parse_bool_tok(*tok_en, cgu.entry) || !parse_bool_tok(*tok_wh, cgu.whole_program) ||
            !parse_bool_tok(*tok_st, cgu.statics) || !parse_bool_tok(*tok_in, cgu.instances) ||
            !parse_bool_tok(*tok_si, cgu.std_instances) || !parse_u64_decimal(*tok_ng, ngc) ||
            !parse_u64_decimal(*tok_pi, pic) || !parse_u64_decimal(*tok_pv, pvc) ||
            !parse_u64_decimal(*tok_gp, gpc) || !parse_u64_decimal(*tok_lt, ltc) ||
            ngc > partition_memo_fn_limit || pic > partition_memo_instance_limit ||
            pvc > partition_memo_unit_limit || gpc > partition_memo_fn_limit ||
            ltc > partition_memo_fn_limit) {
            return std::nullopt;
        }
        cgu.non_generic_fns.reserve(static_cast<size_t>(ngc));
        for (uint64_t k = 0; k < ngc; ++k) {
            auto lf = next_line();
            if (!lf || !lf->starts_with("fn ")) {
                return std::nullopt;
            }
            std::string_view fsv = lf->substr(3);
            MemoFnRef ref;
            auto u_tok = next_token(fsv);
            if (!u_tok || !parse_u32_tok(*u_tok, ref.unit) || ref.unit >= unit_count ||
                !take_len_field(fsv, ref.link_name) || ref.link_name.empty() || !fsv.empty()) {
                return std::nullopt;
            }
            cgu.non_generic_fns.push_back(std::move(ref));
        }
        cgu.placed_instances.reserve(static_cast<size_t>(pic));
        for (uint64_t k = 0; k < pic; ++k) {
            auto li = next_line();
            uint32_t idx = 0;
            if (!li || !li->starts_with("ii ") || !parse_u32_tok(li->substr(3), idx) ||
                idx >= inst_count) {
                return std::nullopt;
            }
            cgu.placed_instances.push_back(idx);
        }
        cgu.providers.reserve(static_cast<size_t>(pvc));
        for (uint64_t k = 0; k < pvc; ++k) {
            auto lp = next_line();
            uint32_t pv = 0;
            if (!lp || !lp->starts_with("pv ") || !parse_u32_tok(lp->substr(3), pv) ||
                pv >= unit_count) {
                return std::nullopt;
            }
            cgu.providers.push_back(pv);
        }
        cgu.generic_providers.reserve(static_cast<size_t>(gpc));
        for (uint64_t k = 0; k < gpc; ++k) {
            auto lg = next_line();
            if (!lg || !lg->starts_with("gp ")) {
                return std::nullopt;
            }
            std::string_view gsv = lg->substr(3);
            MemoFnRef ref;
            auto u_tok = next_token(gsv);
            if (!u_tok || !parse_u32_tok(*u_tok, ref.unit) || ref.unit >= unit_count ||
                !take_len_field(gsv, ref.link_name) || ref.link_name.empty() || !gsv.empty()) {
                return std::nullopt;
            }
            cgu.generic_providers.push_back(std::move(ref));
        }
        cgu.layout_types.reserve(static_cast<size_t>(ltc));
        for (uint64_t k = 0; k < ltc; ++k) {
            auto ll = next_line();
            if (!ll || !ll->starts_with("lt ")) {
                return std::nullopt;
            }
            std::string_view lsv = ll->substr(3);
            std::string lt;
            if (!take_len_field(lsv, lt) || lt.empty() || !lsv.empty()) {
                return std::nullopt;
            }
            cgu.layout_types.push_back(std::move(lt));
        }
        memo.cgus.push_back(std::move(cgu));
    }

    if (!bytes.empty()) {
        return std::nullopt;
    }
    return memo;
}

namespace {
bool atomic_write_file(const fs::path& dir, const std::string& name, std::string_view label,
                       const std::string& content) {
    if (dir.empty()) {
        return false;
    }
    std::error_code ec;
    const fs::path norm = dir.lexically_normal();
    if (!norm.parent_path().empty()) {
        require_no_links(norm.parent_path(), norm.filename(), std::string(label) + " directory");
    }
    if (!fs::exists(norm, ec)) {
        fs::create_directories(norm, ec);
        if (ec) {
            return false;
        }
    }
    require_no_links(norm, name, label);
    const fs::path target = norm / name;
    static std::atomic<uint64_t> write_seq{0};
#ifdef _WIN32
    const unsigned long pid = static_cast<unsigned long>(_getpid());
#else
    const unsigned long pid = static_cast<unsigned long>(::getpid());
#endif
    const fs::path staged =
        norm / ("." + name + ".tmp-" + std::to_string(pid) + "-" + std::to_string(++write_seq));
    stage_file(staged, content, target);
    for (int attempt = 0;; ++attempt) {
        fs::rename(staged, target, ec);
        if (!ec) {
            return true;
        }
        if (attempt == 4) {
            break;
        }
#ifdef _WIN32
        std::this_thread::sleep_for(std::chrono::milliseconds(4));
#else
        break;
#endif
    }
    try {
        publish_file(staged, target);
        return true;
    } catch (const std::exception&) {
        std::error_code ignored;
        fs::remove(staged, ignored);
        return false;
    }
}

constexpr std::string_view instance_verdict_header = "crux-instance-verdict 1\n";
constexpr std::string_view instance_verdict_mac_domain = "crux-instance-verdict-mac-1\n";
} // namespace

std::optional<PartitionMemo> read_partition_memo(const Digest& secret, const fs::path& file,
                                                 size_t max_bytes) {
    max_bytes = std::min(max_bytes, partition_memo_max_bytes);
    try {
        if (file.empty() || !file.parent_path().empty()) {
            const fs::path parent = file.parent_path();
            if (!parent.empty()) {
                require_no_links(parent, file.filename(), "partition memo file");
            }
        }
        const auto read = read_bounded(file, max_bytes);
        if (read.status != BoundedRead::Ok) {
            return std::nullopt;
        }
        return parse_partition_memo(secret, read.text, max_bytes);
    } catch (const std::exception&) {
        return std::nullopt;
    }
}

bool write_partition_memo(const Digest& secret, const fs::path& dir, const PartitionMemo& memo) {
    try {
        const auto formatted = format_partition_memo(secret, memo);
        if (!formatted) {
            return false;
        }
        return atomic_write_file(dir, to_hex(memo.slot_key) + ".pmem", "partition memo",
                                 *formatted);
    } catch (const std::exception&) {
        return false;
    }
}

size_t instance_verdict_size_bound(size_t entries) {
    const uint64_t floor = uint64_t{8} << 20;
    const uint64_t scaled = floor + static_cast<uint64_t>(entries) * 1024;
    return static_cast<size_t>(std::min<uint64_t>(scaled, instance_verdict_max_bytes));
}

bool instance_verdict_cache_enabled() {
    if (const auto val = environment_value("AGNI_INTERNAL_INSTANCE_VERDICT_CACHE")) {
        if (*val == "off" || *val == "0" || *val == "false") {
            return false;
        }
    }
    return true;
}

std::optional<fs::path> instance_verdict_cache_directory() {
    if (const auto custom = agni_env("INSTANCE_VERDICT_CACHE"); custom && !custom->empty()) {
        return fs::path(*custom);
    }
    const auto secret_path = cache_secret_path();
    if (secret_path.empty()) {
        return std::nullopt;
    }
    return secret_path.parent_path() / "instance-verdicts";
}

Digest InstanceVerdictKeyInputs::combined_key(const Digest& secret) const {
    Hasher hasher(secret);
    hasher.update("crux-instance-verdict-key-1\n");
    field(hasher, instance_id);
    field(hasher, slot_digest);
    field(hasher, template_digest);
    field(hasher, substitution_digest);
    field(hasher, layout_digest);
    field(hasher, impl_digest);
    field(hasher, const_digest);
    field(hasher, receiver_result_digest);
    std::vector<Digest> deps = dep_keys;
    std::sort(deps.begin(), deps.end(), [](const Digest& a, const Digest& b) {
        return std::lexicographical_compare(a.begin(), a.end(), b.begin(), b.end());
    });
    field(hasher, std::to_string(deps.size()));
    for (const auto& dep : deps) {
        field(hasher, dep);
    }
    return hasher.digest();
}

Digest compute_instance_verdict_slot_key(const Digest& secret, const Program& program,
                                         bool whole_program, bool cross_unit_inline,
                                         bool recheck_borrows) {
    Hasher hasher(secret);
    hasher.update("crux-instance-verdict-slot-1\n");
    field(hasher, partition_compiler_fingerprint(program));
    field(hasher, whole_program ? "1" : "0");
    field(hasher, cross_unit_inline ? "1" : "0");
    field(hasher, recheck_borrows ? "1" : "0");
    field(hasher, program.executable_build ? "1" : "0");
    field(hasher, program.library_build ? "1" : "0");
    field(hasher, program.target ? target_description_json(*program.target) : "");
    if (!program.units.empty()) {
        field(hasher, program.units[0]->source ? program.units[0]->source->path : "");
        field(hasher, program.units[0]->package_id);
    }
    return hasher.digest();
}

std::optional<std::string> format_instance_verdict_cache(const Digest& secret,
                                                         const InstanceVerdictCache& cache) {
    if (cache.entries.size() > instance_verdict_entry_limit) {
        return std::nullopt;
    }
    std::string body;
    body.reserve(1024 + cache.entries.size() * 640);
    body += "slot " + to_hex(cache.slot_key) + '\n';
    body += "entries " + std::to_string(cache.entries.size()) + '\n';
    for (const auto& entry : cache.entries) {
        if (entry.dep_keys.size() > instance_verdict_dep_limit ||
            entry.instance_id.size() > summary_effect_str_limit) {
            return std::nullopt;
        }
        body += "e ";
        append_len_prefixed(body, entry.instance_id);
        body += ' ';
        body += entry.passed ? '1' : '0';
        body += ' ';
        body += entry.is_async ? '1' : '0';
        body += ' ' + to_hex(entry.verdict_key);
        body += ' ' + to_hex(entry.template_digest);
        body += ' ' + to_hex(entry.substitution_digest);
        body += ' ' + to_hex(entry.layout_digest);
        body += ' ' + to_hex(entry.impl_digest);
        body += ' ' + to_hex(entry.const_digest);
        body += ' ' + to_hex(entry.receiver_result_digest);
        body += ' ' + std::to_string(entry.dep_keys.size()) + '\n';
        for (const auto& dep : entry.dep_keys) {
            body += "d " + to_hex(dep) + '\n';
        }
    }
    if (instance_verdict_header.size() + 69 + body.size() > instance_verdict_max_bytes) {
        return std::nullopt;
    }
    Hasher mac_hasher(secret);
    mac_hasher.update(instance_verdict_mac_domain).update(body);
    return std::string(instance_verdict_header) + "mac " + to_hex(mac_hasher.digest()) + '\n' +
           body;
}

std::optional<InstanceVerdictCache>
parse_instance_verdict_cache(const Digest& secret, std::string_view bytes, size_t max_bytes) {
    if (bytes.size() > max_bytes || bytes.size() > instance_verdict_max_bytes ||
        !bytes.starts_with(instance_verdict_header)) {
        return std::nullopt;
    }
    bytes.remove_prefix(instance_verdict_header.size());
    constexpr std::string_view mac_tag = "mac ";
    if (bytes.size() < mac_tag.size() + 64 + 1 || !bytes.starts_with(mac_tag) ||
        bytes[mac_tag.size() + 64] != '\n') {
        return std::nullopt;
    }
    const auto recorded = parse_hex(bytes.substr(mac_tag.size(), 64));
    if (!recorded) {
        return std::nullopt;
    }
    bytes.remove_prefix(mac_tag.size() + 64 + 1);
    Hasher mac_hasher(secret);
    mac_hasher.update(instance_verdict_mac_domain).update(bytes);
    const Digest computed = mac_hasher.digest();
    if (!digest_equal(*recorded, computed)) {
        return std::nullopt;
    }

    auto next_line = [&](std::string_view& line) -> bool {
        if (bytes.empty()) {
            return false;
        }
        const size_t nl = bytes.find('\n');
        if (nl == std::string_view::npos) {
            return false;
        }
        line = bytes.substr(0, nl);
        bytes.remove_prefix(nl + 1);
        return true;
    };
    auto take_tok = [](std::string_view& cur) -> std::optional<std::string_view> {
        if (cur.empty()) {
            return std::nullopt;
        }
        const size_t sp = cur.find(' ');
        if (sp == std::string_view::npos) {
            auto out = cur;
            cur = {};
            return out;
        }
        auto out = cur.substr(0, sp);
        cur.remove_prefix(sp + 1);
        return out;
    };
    auto take_digest = [&](std::string_view& cur) -> std::optional<Digest> {
        const auto tok = take_tok(cur);
        return tok ? parse_hex(*tok) : std::nullopt;
    };
    auto parse_u64 = [](std::string_view sv, size_t max_val) -> std::optional<size_t> {
        if (sv.empty()) {
            return std::nullopt;
        }
        size_t v = 0;
        const auto [ptr, ec] = std::from_chars(sv.data(), sv.data() + sv.size(), v);
        if (ec != std::errc{} || ptr != sv.data() + sv.size() || v > max_val) {
            return std::nullopt;
        }
        return v;
    };

    InstanceVerdictCache cache;
    std::string_view line;
    if (!next_line(line) || !line.starts_with("slot ")) {
        return std::nullopt;
    }
    line.remove_prefix(5);
    const auto slot = parse_hex(line);
    if (!slot) {
        return std::nullopt;
    }
    cache.slot_key = *slot;

    if (!next_line(line) || !line.starts_with("entries ")) {
        return std::nullopt;
    }
    line.remove_prefix(8);
    const auto count = parse_u64(line, instance_verdict_entry_limit);
    if (!count) {
        return std::nullopt;
    }
    cache.entries.reserve(*count);

    for (size_t i = 0; i < *count; ++i) {
        if (!next_line(line) || !line.starts_with("e ")) {
            return std::nullopt;
        }
        line.remove_prefix(2);
        const auto id_sv = take_len_prefixed_sv(line, summary_effect_str_limit);
        if (!id_sv || line.empty() || line.front() != ' ') {
            return std::nullopt;
        }
        line.remove_prefix(1);
        const auto passed_tok = take_tok(line);
        const auto async_tok = take_tok(line);
        if (!passed_tok || !async_tok || (*passed_tok != "0" && *passed_tok != "1") ||
            (*async_tok != "0" && *async_tok != "1")) {
            return std::nullopt;
        }
        const auto vk = take_digest(line);
        const auto td = take_digest(line);
        const auto sd = take_digest(line);
        const auto ld = take_digest(line);
        const auto id = take_digest(line);
        const auto cd = take_digest(line);
        const auto rd = take_digest(line);
        const auto dep_tok = take_tok(line);
        if (!vk || !td || !sd || !ld || !id || !cd || !rd || !dep_tok || !line.empty()) {
            return std::nullopt;
        }
        const auto dep_count = parse_u64(*dep_tok, instance_verdict_dep_limit);
        if (!dep_count) {
            return std::nullopt;
        }
        InstanceVerdictEntry entry;
        entry.instance_id = std::string(*id_sv);
        entry.passed = (*passed_tok == "1");
        entry.is_async = (*async_tok == "1");
        entry.verdict_key = *vk;
        entry.template_digest = *td;
        entry.substitution_digest = *sd;
        entry.layout_digest = *ld;
        entry.impl_digest = *id;
        entry.const_digest = *cd;
        entry.receiver_result_digest = *rd;
        entry.dep_keys.reserve(*dep_count);
        for (size_t d = 0; d < *dep_count; ++d) {
            if (!next_line(line) || !line.starts_with("d ")) {
                return std::nullopt;
            }
            line.remove_prefix(2);
            const auto dep_d = parse_hex(line);
            if (!dep_d) {
                return std::nullopt;
            }
            entry.dep_keys.push_back(*dep_d);
        }
        cache.entries.push_back(std::move(entry));
    }

    if (!bytes.empty()) {
        return std::nullopt;
    }
    return cache;
}

std::optional<InstanceVerdictCache>
read_instance_verdict_cache(const Digest& secret, const fs::path& file, size_t max_bytes) {
    max_bytes = std::min(max_bytes, instance_verdict_max_bytes);
    try {
        if (file.empty()) {
            return std::nullopt;
        }
        const fs::path parent = file.parent_path();
        if (!parent.empty()) {
            require_no_links(parent, file.filename(), "instance verdict file");
        }
        const auto read = read_bounded(file, max_bytes);
        if (read.status != BoundedRead::Ok) {
            return std::nullopt;
        }
        return parse_instance_verdict_cache(secret, read.text, max_bytes);
    } catch (const std::exception&) {
        return std::nullopt;
    }
}

bool write_instance_verdict_cache(const Digest& secret, const fs::path& dir,
                                  const InstanceVerdictCache& cache) {
    try {
        const auto formatted = format_instance_verdict_cache(secret, cache);
        if (!formatted) {
            return false;
        }
        return atomic_write_file(dir, to_hex(cache.slot_key) + ".iver", "instance verdict",
                                 *formatted);
    } catch (const std::exception&) {
        return false;
    }
}

namespace {
constexpr std::string_view surface_deps_header = "crux-surface-deps 1\n";
constexpr std::string_view surface_deps_mac_domain = "crux-surface-deps-mac-1\n";

Digest hash_surface_facet(std::string_view domain, std::string_view text) {
    Hasher hasher;
    hasher.update(domain).update(text);
    return hasher.digest();
}

std::optional<size_t> parse_strict_decimal(std::string_view sv, size_t min_val, size_t max_val) {
    if (sv.empty() || sv.size() > 20 || (sv.size() > 1 && sv.front() == '0')) {
        return std::nullopt;
    }
    size_t value = 0;
    const auto [ptr, ec] = std::from_chars(sv.data(), sv.data() + sv.size(), value);
    if (ec != std::errc{} || ptr != sv.data() + sv.size() || value < min_val || value > max_val) {
        return std::nullopt;
    }
    return value;
}
} // namespace

size_t surface_dep_size_bound(size_t entries) {
    const uint64_t scaled = 256 + static_cast<uint64_t>(entries) * 340;
    return static_cast<size_t>(std::min<uint64_t>(scaled, surface_dep_max_bytes));
}

SplitSurfaceHash compute_split_surface_hash(std::string_view decl_text,
                                            std::string_view layout_text,
                                            std::string_view borrow_text,
                                            std::string_view inline_text) {
    SplitSurfaceHash out;
    out.decl = hash_surface_facet("crux-surface-decl-1\n", decl_text);
    out.layout = hash_surface_facet("crux-surface-layout-1\n", layout_text);
    out.borrow_export = hash_surface_facet("crux-surface-borrow-1\n", borrow_text);
    out.inline_body = hash_surface_facet("crux-surface-inline-1\n", inline_text);
    return out;
}

uint8_t split_surface_changed_mask(const SplitSurfaceHash& prev, const SplitSurfaceHash& next) {
    uint8_t changed = 0;
    if (!digest_equal(prev.decl, next.decl)) {
        changed |= surface_facet_mask(SurfaceFacet::Decl);
    }
    if (!digest_equal(prev.layout, next.layout)) {
        changed |= surface_facet_mask(SurfaceFacet::Layout);
    }
    if (!digest_equal(prev.borrow_export, next.borrow_export)) {
        changed |= surface_facet_mask(SurfaceFacet::BorrowExport);
    }
    if (!digest_equal(prev.inline_body, next.inline_body)) {
        changed |= surface_facet_mask(SurfaceFacet::Inline);
    }
    return changed;
}

bool surface_dependency_matches(const SurfaceDependency& recorded, const SplitSurfaceHash& upstream,
                                bool current_replace_bit) {
    if (!valid_surface_mask(recorded.consumed_mask) ||
        recorded.replace_bit != current_replace_bit) {
        return false;
    }
    return (split_surface_changed_mask(recorded.surface, upstream) & recorded.consumed_mask) == 0;
}

Digest consumed_surface_digest(const Digest& secret, const Digest& unit_key, uint8_t consumed_mask,
                               bool replace_bit, const SplitSurfaceHash& upstream) {
    Hasher hasher(secret);
    hasher.update("crux-consumed-surface-1\n");
    field(hasher, unit_key);
    field(hasher, std::to_string(consumed_mask));
    field(hasher, replace_bit ? "1" : "0");
    if ((consumed_mask & surface_facet_mask(SurfaceFacet::Decl)) != 0) {
        field(hasher, "decl");
        field(hasher, upstream.decl);
    }
    if ((consumed_mask & surface_facet_mask(SurfaceFacet::Layout)) != 0) {
        field(hasher, "layout");
        field(hasher, upstream.layout);
    }
    if ((consumed_mask & surface_facet_mask(SurfaceFacet::BorrowExport)) != 0) {
        field(hasher, "borrow");
        field(hasher, upstream.borrow_export);
    }
    if ((consumed_mask & surface_facet_mask(SurfaceFacet::Inline)) != 0) {
        field(hasher, "inline");
        field(hasher, upstream.inline_body);
    }
    return hasher.digest();
}

Digest combine_consumed_surface_key(const Digest& secret,
                                    const std::vector<SurfaceDependency>& deps) {
    std::vector<SurfaceDependency> sorted = deps;
    std::sort(sorted.begin(), sorted.end(),
              [](const SurfaceDependency& a, const SurfaceDependency& b) {
                  return std::lexicographical_compare(a.unit_key.begin(), a.unit_key.end(),
                                                      b.unit_key.begin(), b.unit_key.end());
              });
    Hasher hasher(secret);
    hasher.update("crux-importer-surface-key-1\n");
    field(hasher, std::to_string(sorted.size()));
    for (const auto& dep : sorted) {
        field(hasher, consumed_surface_digest(secret, dep.unit_key, dep.consumed_mask,
                                              dep.replace_bit, dep.surface));
    }
    return hasher.digest();
}

std::optional<std::string> format_surface_deps(const Digest& secret,
                                               const SurfaceDepManifest& manifest) {
    if (manifest.deps.size() > surface_dep_entry_limit) {
        return std::nullopt;
    }
    std::unordered_set<std::string> seen;
    seen.reserve(manifest.deps.size());
    std::string body;
    body.reserve(128 + manifest.deps.size() * 340);
    body += "slot " + to_hex(manifest.slot_key) + '\n';
    body += "deps " + std::to_string(manifest.deps.size()) + '\n';
    for (const auto& dep : manifest.deps) {
        if (!valid_surface_mask(dep.consumed_mask) ||
            !seen.emplace(reinterpret_cast<const char*>(dep.unit_key.data()), dep.unit_key.size())
                 .second) {
            return std::nullopt;
        }
        body += "sdep " + to_hex(dep.unit_key) + ' ' +
                std::to_string(static_cast<unsigned>(dep.consumed_mask)) + ' ' +
                (dep.replace_bit ? '1' : '0') + ' ' + to_hex(dep.surface.decl) + ' ' +
                to_hex(dep.surface.layout) + ' ' + to_hex(dep.surface.borrow_export) + ' ' +
                to_hex(dep.surface.inline_body) + '\n';
    }
    if (surface_deps_header.size() + 69 + body.size() > surface_dep_max_bytes) {
        return std::nullopt;
    }
    Hasher mac_hasher(secret);
    mac_hasher.update(surface_deps_mac_domain).update(body);
    return std::string(surface_deps_header) + "mac " + to_hex(mac_hasher.digest()) + '\n' + body;
}

std::optional<SurfaceDepManifest> parse_surface_deps(const Digest& secret, std::string_view bytes,
                                                     size_t max_bytes) {
    if (bytes.size() > max_bytes || bytes.size() > surface_dep_max_bytes ||
        !bytes.starts_with(surface_deps_header)) {
        return std::nullopt;
    }
    bytes.remove_prefix(surface_deps_header.size());
    constexpr std::string_view mac_tag = "mac ";
    if (bytes.size() < mac_tag.size() + 64 + 1 || !bytes.starts_with(mac_tag) ||
        bytes[mac_tag.size() + 64] != '\n') {
        return std::nullopt;
    }
    const auto recorded = parse_hex(bytes.substr(mac_tag.size(), 64));
    if (!recorded) {
        return std::nullopt;
    }
    bytes.remove_prefix(mac_tag.size() + 64 + 1);
    Hasher mac_hasher(secret);
    mac_hasher.update(surface_deps_mac_domain).update(bytes);
    if (!digest_equal(*recorded, mac_hasher.digest())) {
        return std::nullopt;
    }

    auto next_line = [&](std::string_view& line) -> bool {
        const size_t nl = bytes.find('\n');
        if (nl == std::string_view::npos) {
            return false;
        }
        line = bytes.substr(0, nl);
        bytes.remove_prefix(nl + 1);
        return true;
    };
    auto take_tok = [](std::string_view& cur) -> std::optional<std::string_view> {
        if (cur.empty()) {
            return std::nullopt;
        }
        const size_t sp = cur.find(' ');
        if (sp == std::string_view::npos) {
            auto out = cur;
            cur = {};
            return out;
        }
        auto out = cur.substr(0, sp);
        cur.remove_prefix(sp + 1);
        return out;
    };
    auto take_digest = [&](std::string_view& cur) -> std::optional<Digest> {
        const auto tok = take_tok(cur);
        return tok ? parse_hex(*tok) : std::nullopt;
    };

    SurfaceDepManifest out;
    std::string_view line;
    if (!next_line(line) || !line.starts_with("slot ")) {
        return std::nullopt;
    }
    line.remove_prefix(5);
    const auto slot = parse_hex(line);
    if (!slot) {
        return std::nullopt;
    }
    out.slot_key = *slot;

    if (!next_line(line) || !line.starts_with("deps ")) {
        return std::nullopt;
    }
    line.remove_prefix(5);
    const auto count = parse_strict_decimal(line, 0, surface_dep_entry_limit);
    if (!count || *count > bytes.size() / 320) {
        return std::nullopt;
    }
    out.deps.reserve(*count);

    std::unordered_set<std::string> seen;
    seen.reserve(*count);
    for (size_t i = 0; i < *count; ++i) {
        if (!next_line(line) || !line.starts_with("sdep ")) {
            return std::nullopt;
        }
        line.remove_prefix(5);
        const auto unit_key = take_digest(line);
        const auto mask_tok = take_tok(line);
        const auto rep_tok = take_tok(line);
        const auto decl = take_digest(line);
        const auto layout = take_digest(line);
        const auto borrow_export = take_digest(line);
        const auto inline_body = take_digest(line);
        if (!unit_key || !mask_tok || !rep_tok || !decl || !layout || !borrow_export ||
            !inline_body || !line.empty()) {
            return std::nullopt;
        }
        const auto mask = parse_strict_decimal(*mask_tok, 1, surface_facet_mask(SurfaceFacet::All));
        if (!mask || !valid_surface_mask(static_cast<uint8_t>(*mask)) ||
            (*rep_tok != "0" && *rep_tok != "1")) {
            return std::nullopt;
        }
        if (!seen.emplace(reinterpret_cast<const char*>(unit_key->data()), unit_key->size())
                 .second) {
            return std::nullopt;
        }
        SurfaceDependency dep;
        dep.unit_key = *unit_key;
        dep.consumed_mask = static_cast<uint8_t>(*mask);
        dep.replace_bit = (*rep_tok == "1");
        dep.surface = {*decl, *layout, *borrow_export, *inline_body};
        out.deps.push_back(dep);
    }
    if (!bytes.empty()) {
        return std::nullopt;
    }
    return out;
}

std::optional<SurfaceDepManifest> read_surface_deps(const Digest& secret, const fs::path& file,
                                                    size_t max_bytes) {
    max_bytes = std::min(max_bytes, surface_dep_max_bytes);
    try {
        if (file.empty()) {
            return std::nullopt;
        }
        const fs::path parent = file.parent_path();
        if (!parent.empty()) {
            require_no_links(parent, file.filename(), "surface dependency file");
        }
        const auto read = read_bounded(file, max_bytes);
        if (read.status != BoundedRead::Ok) {
            return std::nullopt;
        }
        return parse_surface_deps(secret, read.text, max_bytes);
    } catch (const std::exception&) {
        return std::nullopt;
    }
}

bool write_surface_deps(const Digest& secret, const fs::path& dir,
                        const SurfaceDepManifest& manifest) {
    try {
        const auto formatted = format_surface_deps(secret, manifest);
        if (!formatted) {
            return false;
        }
        return atomic_write_file(dir, to_hex(manifest.slot_key) + ".sdep", "surface dependency",
                                 *formatted);
    } catch (const std::exception&) {
        return false;
    }
}

Digest package_surface_context_digest(const Digest& secret, std::string_view summary_context,
                                      std::string_view package_id, const fs::path& package_root,
                                      const std::vector<PackageSnapshotDep>& upstream_deps) {
    std::vector<PackageSnapshotDep> sorted = upstream_deps;
    std::sort(sorted.begin(), sorted.end(),
              [](const PackageSnapshotDep& a, const PackageSnapshotDep& b) {
                  return a.package_id < b.package_id;
              });
    Hasher hasher(secret);
    hasher.update("crux-pkg-snapshot-ctx-1\n");
    field(hasher, summary_context);
    field(hasher, package_id);
    field(hasher, package_root.generic_string());
    field(hasher, std::to_string(sorted.size()));
    for (const auto& dep : sorted) {
        field(hasher, dep.package_id);
        field(hasher, consumed_surface_digest(secret, dep.surface_key, dep.consumed_mask,
                                              dep.replace_bit, dep.surface));
    }
    return hasher.digest();
}

bool package_snapshot_deps_match(
    const std::vector<PackageSnapshotDep>& recorded,
    const std::unordered_map<std::string, std::pair<SplitSurfaceHash, bool>>& upstream_states) {
    for (const auto& dep : recorded) {
        const auto it = upstream_states.find(dep.package_id);
        if (it == upstream_states.end()) {
            return false;
        }
        const SurfaceDependency rec{dep.surface_key, dep.consumed_mask, dep.replace_bit,
                                    dep.surface};
        if (!surface_dependency_matches(rec, it->second.first, it->second.second)) {
            return false;
        }
    }
    return true;
}

bool write_regular_cache_file(const fs::path& dir, std::string_view name, std::string_view label,
                              std::string_view bytes) {
    try {
        return atomic_write_file(dir, std::string(name), label, std::string(bytes));
    } catch (const std::exception&) {
        return false;
    }
}

std::optional<std::string> read_regular_cache_file(const fs::path& file, std::string_view label,
                                                   size_t max_bytes) {
    try {
        if (file.empty()) {
            return std::nullopt;
        }
        const fs::path norm = file.lexically_normal();
        const fs::path parent = norm.parent_path();
        if (!parent.empty()) {
            if (!parent.parent_path().empty() && !parent.filename().empty()) {
                require_no_links(parent.parent_path(), parent.filename() / norm.filename(), label);
            }
            require_no_links(parent, norm.filename(), label);
        }
        const auto read = read_bounded(file, max_bytes);
        if (read.status != BoundedRead::Ok) {
            return std::nullopt;
        }
        return read.text;
    } catch (const std::exception&) {
        return std::nullopt;
    }
}
} // namespace crux
