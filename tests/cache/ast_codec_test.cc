#include "ast_codec.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "base/digest.h"
#include "model/arena.h"
#include "model/module.h"
#include "source/source_file.h"
#include "syntax/layout.h"
#include "syntax/lexer.h"
#include "syntax/parser.h"

#include "build_cache.hpp"
#include "daemon.hpp"
#include "daemon_cache.hpp"

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <thread>


namespace {

std::string build_signed_record(std::string_view payload) {
    std::string prefix;
    prefix.reserve(crux::ast_codec_prefix_bytes);
    prefix.append(crux::ast_codec_magic, sizeof(crux::ast_codec_magic));
    const uint32_t ver = crux::ast_codec_version;
    const uint32_t flg = 0;
    const uint32_t len = static_cast<uint32_t>(payload.size());
    for (uint32_t v : {ver, flg, len}) {
        prefix.push_back(static_cast<char>(v & 0xFFu));
        prefix.push_back(static_cast<char>((v >> 8u) & 0xFFu));
        prefix.push_back(static_cast<char>((v >> 16u) & 0xFFu));
        prefix.push_back(static_cast<char>((v >> 24u) & 0xFFu));
    }
    const crux::Digest d = crux::ast_codec_checksum(prefix, payload);
    std::string out;
    out.reserve(crux::ast_codec_header_bytes + payload.size());
    out.append(prefix);
    out.append(reinterpret_cast<const char*>(d.data()), d.size());
    out.append(payload);
    return out;
}

void push_varu(std::string& out, uint64_t v) {
    while (v >= 0x80u) {
        out.push_back(static_cast<char>((v & 0x7Fu) | 0x80u));
        v >>= 7u;
    }
    out.push_back(static_cast<char>(v));
}

bool test_roundtrip_corpus() {
    const std::string src_text = R"CX(
module ast_corpus;

@meta::annotation("field", "struct")
pub struct Tag { pub rank: i32; }

@target::os("windows")
pub const OS_FLAG: i32 = 1;

pub const BIG_U128: u128 = 340282366920938463463374607431768211455;
pub const PI_APPROX: f64 = 3.1415926535;
pub static COUNTER: i32 = 7;

pub type Pair<T> = (T, T);

pub enum Choice<T> {
    None,
    Some { value: T },
    RangeVal { a: i32, b: i32 },
}

pub interface Measurable {
    fn score(self: &Self): i32 {
        return 42;
    }
    type Item;
}

@ast_corpus::Tag { rank: 9 }
pub struct PlainConfig {
    @ast_corpus::Tag { rank: 1 }
    pub id: i32 = 10;
    pub label: StringView;
    pub arr: i32[4];
}

pub struct Widget<T> impl Measurable {
    pub value: T;
}

pub struct OwnBox<linear T> {
    pub value: T;
}

OwnBox<T> impl not Copy;
OwnBox<T: Share> impl unsafe Share;

type Widget.Item = i32;

pub fn make_match(c: Choice<i32>): i32 {
    return match (c) {
        .None => 0,
        .Some { value } if value > 10 => value,
        @target::os("windows")
        .RangeVal { a, b } => a + b,
        _ => -1,
    };
}

pub async fn compute(x: i32): i32 {
    @target::os("windows") {
        let local: i32 = x + 1;
        return local;
    }
    let f = fn(k: i32): i32 => k * 2;
    return f(x);
}

static_assert(1 + 1 == 2, "math works");

test "corpus_smoke" {
    assert(1 == 1);
}
)CX";

    crux::Source source{"corpus.agni", src_text, {}};
    try {
        source.validate();
        auto tokens = crux::lex(source);
        crux::Module parsed = crux::parse(source, tokens);
        if (!source.diagnostics.empty()) {
            std::cerr << "FAIL: corpus parse had " << source.diagnostics.size()
                      << " diagnostics: " << source.diagnostics.front().message << "\n";
            return false;
        }
        const auto encoded = crux::encode_module_ast(parsed);
        if (!encoded) {
            std::cerr << "FAIL: encode_module_ast returned nullopt\n";
            return false;
        }
        crux::Module decoded;
        if (!crux::decode_module_ast(encoded->bytes, source.text.size(), decoded)) {
            std::cerr << "FAIL: decode_module_ast failed on valid corpus\n";
            return false;
        }
        std::string mismatch;
        if (!crux::parsed_modules_equivalent(parsed, decoded, &mismatch)) {
            std::cerr << "FAIL: decoded module != parsed: " << mismatch << "\n";
            return false;
        }
        // L10.10 Part 1: verify AST + codec roundtrip for async interface requirements,
        // H.m.Op / Self.m.Op associated op paths, async closures, and async fn main.
        const std::string l10_10_src = R"CX(module l10_10_codec;

pub struct Holder<T> {
    pub item: T;
}

pub interface Handler {
    async fn handle(self: &Self, req: i32): i32;
    fn peek_op(op: Self.handle.Op): i32;
}

pub fn hold_op<H: Handler>(op: Holder<H.handle.Op>): H.handle.Op {
    return op.item;
}

pub async fn main(): i32 {
    let base: i32 = 4;
    let c1 = async fn(x: i32): i32 => x + 1;
    let c2 = new async fn [move base](x: i32): i32 { return base + x; };
    return 0;
}
)CX";
        crux::Source l10_source{"l10_10_codec.agni", l10_10_src, {}};
        l10_source.validate();
        auto l10_tokens = crux::lex(l10_source);
        crux::SyntaxLayout l10_layout;
        crux::Module l10_parsed = crux::parse(l10_source, l10_tokens, &l10_layout);
        if (!l10_source.diagnostics.empty()) {
            std::cerr << "FAIL: l10_10 parse had " << l10_source.diagnostics.size()
                      << " diagnostics: " << l10_source.diagnostics.front().message << "\n";
            return false;
        }
        if (l10_parsed.interfaces.size() != 1 ||
            !l10_parsed.interfaces[0].has_async_requirement()) {
            std::cerr << "FAIL: interface async requirement flag missing in AST\n";
            return false;
        }
        bool saw_async_closure = false;
        bool saw_async_main = false;
        for (const auto& fn : l10_parsed.functions) {
            if (fn.is_async_closure()) {
                saw_async_closure = true;
            }
            if (fn.name == "main" && fn.async_function) {
                saw_async_main = true;
            }
        }
        if (!saw_async_closure || !saw_async_main) {
            std::cerr << "FAIL: async closure or async fn main missing in AST\n";
            return false;
        }
        const auto l10_enc = crux::encode_module_ast(l10_parsed);
        if (!l10_enc) {
            std::cerr << "FAIL: encode_module_ast failed on l10_10 fixture\n";
            return false;
        }
        crux::Module l10_dec;
        if (!crux::decode_module_ast(l10_enc->bytes, l10_source.text.size(), l10_dec)) {
            std::cerr << "FAIL: decode_module_ast failed on l10_10 fixture\n";
            return false;
        }
        if (!crux::parsed_modules_equivalent(l10_parsed, l10_dec, &mismatch)) {
            std::cerr << "FAIL: decoded l10_10 module != parsed: " << mismatch << "\n";
            return false;
        }
        return true;
    } catch (const std::exception& ex) {
        std::cerr << "FAIL: exception in corpus test: " << ex.what() << "\n";
        for (const auto& d : source.diagnostics) {
            std::cerr << "  diag: " << d.message << "\n";
        }
        return false;
    }
}

bool test_reject_malformed_and_bounds() {
    crux::Source source{"tiny.agni", "module tiny;\npub fn f(x: i32): i32 { return x + 1; }\n", {}};
    source.validate();
    auto tokens = crux::lex(source);
    crux::Module parsed = crux::parse(source, tokens);
    auto enc = crux::encode_module_ast(parsed);
    if (!enc) {
        std::cerr << "FAIL: tiny encode failed\n";
        return false;
    }
    const std::string valid = enc->bytes;
    crux::Module out;

    // 1. Bad magic
    {
        std::string bad = valid;
        bad[0] = 'X';
        if (crux::decode_module_ast(bad, source.text.size(), out)) {
            std::cerr << "FAIL: bad magic accepted\n";
            return false;
        }
    }
    // 2. Wrong version
    {
        std::string bad = valid;
        bad[8] = 99;
        if (crux::decode_module_ast(bad, source.text.size(), out)) {
            std::cerr << "FAIL: bad version accepted\n";
            return false;
        }
    }
    // 3. Bit flip in payload (checksum mismatch)
    {
        std::string bad = valid;
        bad.back() ^= 0x01;
        if (crux::decode_module_ast(bad, source.text.size(), out)) {
            std::cerr << "FAIL: corrupted payload accepted\n";
            return false;
        }
    }
    // 4. Truncated at every header and body cut point
    for (size_t cut = 0; cut < valid.size(); ++cut) {
        if (crux::decode_module_ast(std::string_view(valid).substr(0, cut), source.text.size(),
                                    out)) {
            std::cerr << "FAIL: truncated record at " << cut << " accepted\n";
            return false;
        }
    }
    // 5. Trailing garbage (both outside length header and signed inside payload)
    {
        std::string bad = valid;
        bad.push_back('\x42');
        if (crux::decode_module_ast(bad, source.text.size(), out)) {
            std::cerr << "FAIL: trailing outer bytes accepted\n";
            return false;
        }
        std::string signed_trailing = valid.substr(crux::ast_codec_header_bytes);
        signed_trailing.push_back('\x42');
        if (crux::decode_module_ast(build_signed_record(signed_trailing), source.text.size(),
                                    out)) {
            std::cerr << "FAIL: trailing signed payload bytes accepted\n";
            return false;
        }
    }
    // 6. Valid checksum + oversized string table count
    {
        std::string p;
        push_varu(p, crux::ast_codec_max_strings + 1);
        if (crux::decode_module_ast(build_signed_record(p), SIZE_MAX, out)) {
            std::cerr << "FAIL: oversized string table count accepted\n";
            return false;
        }
    }
    // 7. Valid checksum + string length > remaining bytes / > cap
    {
        std::string p;
        push_varu(p, 1);
        push_varu(p, 999999);
        p.append("abc");
        if (crux::decode_module_ast(build_signed_record(p), SIZE_MAX, out)) {
            std::cerr << "FAIL: oversized string length accepted\n";
            return false;
        }
    }
    // 8. Valid checksum + truncated / huge vector count in functions
    {
        std::string p;
        push_varu(p, 1);
        push_varu(p, 1);
        p.push_back('m');
        // module name=0, std_root={0,0}, doc={0,0}, inactive=0, functions count=500000
        push_varu(p, 0);
        push_varu(p, 0);
        push_varu(p, 0);
        push_varu(p, 0);
        push_varu(p, 0);
        p.push_back(0);
        push_varu(p, crux::ast_codec_max_vec_items + 10);
        if (crux::decode_module_ast(build_signed_record(p), SIZE_MAX, out)) {
            std::cerr << "FAIL: oversized vector count accepted\n";
            return false;
        }
    }
    // 9. Deeply nested expression > ast_codec_max_depth (512) rejected on encode AND decode
    {
        crux::Module deep;
        crux::ensure_arena(deep);
        crux::AstArenaScope scope(deep.arena.get());
        auto e = crux::make_expr<crux::Expr>();
        e->kind = crux::Expr::Integer;
        e->text = "1";
        for (size_t i = 0; i < crux::ast_codec_max_depth + 8; ++i) {
            auto wrap = crux::make_expr<crux::Expr>();
            wrap->kind = crux::Expr::Unary;
            wrap->text = "-";
            wrap->args.push_back(std::move(e));
            e = std::move(wrap);
        }
        crux::Constant c;
        c.name = "DEEP";
        c.expr = std::move(e);
        c.public_symbol = false;
        deep.constants.push_back(std::move(c));
        if (crux::encode_module_ast(deep).has_value()) {
            std::cerr << "FAIL: encoder accepted depth > ast_codec_max_depth\n";
            return false;
        }
    }
    // 10. Crafted nested TargetPredicate > ast_codec_max_depth with valid checksum rejected on
    // decode
    {
        std::string p;
        // String table: 1 empty string
        push_varu(p, 1);
        push_varu(p, 0);
        // Module name=0, std_root={0,0}, doc={0,0}, inactive=0
        push_varu(p, 0);
        push_varu(p, 0);
        push_varu(p, 0);
        push_varu(p, 0);
        push_varu(p, 0);
        p.push_back(0);
        // 13 empty vecs up to target_conditions:
        // functions, constants, aliases, imports, structures, enumerations, globals, interfaces,
        // std_only, pkg_only, conformances, associated_definitions, explicit_owner_args,
        // static_asserts, condition_inputs (15 counts)
        for (int i = 0; i < 15; ++i) {
            push_varu(p, 0);
        }
        // target_conditions count = 1, nested Not chain of depth (max_depth + 5)
        push_varu(p, 1);
        for (size_t d = 0; d < crux::ast_codec_max_depth + 5; ++d) {
            p.push_back(static_cast<char>(crux::TargetPredicate::Not));
            push_varu(p, 0);
            push_varu(p, 0);
            push_varu(p, 0);
            push_varu(p, 0);
            push_varu(p, 1); // 1 child
        }
        if (crux::decode_module_ast(build_signed_record(p), SIZE_MAX, out)) {
            std::cerr << "FAIL: deep recursion bomb accepted by decoder\n";
            return false;
        }
    }
    return true;
}

bool test_daemon_ast_cache_lifecycle() {
    namespace fs = std::filesystem;
    std::error_code ec;
    const fs::path temp_dir = fs::temp_directory_path(ec);
    if (ec) {
        std::cerr << "FAIL: cannot resolve temp dir\n";
        return false;
    }
    const fs::path work =
        temp_dir / ("agni_ast_cache_selftest_" +
                    std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    fs::create_directories(work, ec);
    if (ec) {
        std::cerr << "FAIL: cannot create temp dir\n";
        return false;
    }

    fs::path mod_path = fs::weakly_canonical(work / "mod.agni", ec);
    if (ec) {
        mod_path = work / "mod.agni";
    }
    const std::string v1 = "module mod;\npub fn add1(x: i32): i32 { return x + 1; }\n";
    {
        std::ofstream f(mod_path, std::ios::binary);
        f << v1;
    }

    crux::daemon_set_server_process(true);
    crux::daemon_cache_evict_all();
    crux::daemon_reset_ast_reuse_count();

    crux::Source s1{mod_path.string(), v1, {}};
    s1.validate();
    auto tok1 = crux::lex(s1);
    crux::Module m1 = crux::parse(s1, tok1);
    const auto st1 = crux::query_file_stat(mod_path);
    if (!st1) {
        std::cerr << "FAIL: query_file_stat returned nullopt\n";
        fs::remove_all(work, ec);
        return false;
    }

    crux::daemon_store_module_ast(mod_path, *st1, s1, {}, m1);

    crux::ModuleAstLookup hit;
    if (!crux::daemon_lookup_module_ast(mod_path, 1U << 20, hit) || !hit.source_hit ||
        !hit.ast_hit || !hit.ast_bytes) {
        std::cerr << "FAIL: warm daemon AST lookup missed\n";
        fs::remove_all(work, ec);
        return false;
    }

    crux::Module m1_dec;
    if (!crux::daemon_decode_module_ast(mod_path, *hit.ast_bytes, hit.source_text.size(), m1_dec)) {
        std::cerr << "FAIL: daemon_decode_module_ast failed\n";
        fs::remove_all(work, ec);
        return false;
    }
    if (crux::daemon_ast_reuse_count() != 1) {
        std::cerr << "FAIL: expected ast reuse count == 1\n";
        fs::remove_all(work, ec);
        return false;
    }
    std::string mismatch;
    if (!crux::parsed_modules_equivalent(m1, m1_dec, &mismatch)) {
        std::cerr << "FAIL: cached decoded AST mismatch: " << mismatch << "\n";
        fs::remove_all(work, ec);
        return false;
    }

    // Corrupt AST bytes fallback safely without crashing or incrementing reuse count.
    std::string bad_blob = *hit.ast_bytes;
    bad_blob[bad_blob.size() / 2] ^= 0x55;
    crux::Module m_bad;
    if (crux::daemon_decode_module_ast(mod_path, bad_blob, hit.source_text.size(), m_bad)) {
        std::cerr << "FAIL: corrupted daemon AST blob decoded cleanly\n";
        fs::remove_all(work, ec);
        return false;
    }
    if (crux::daemon_ast_reuse_count() != 1) {
        std::cerr << "FAIL: corrupt decode incremented reuse count\n";
        fs::remove_all(work, ec);
        return false;
    }

    // Mutate file on disk (even within same second/racily-clean window): lookup MUST invalidate.
    const std::string v2 = "module mod;\npub fn add2(x: i32): i32 { return x + 2; }\n";
    {
        std::ofstream f(mod_path, std::ios::binary | std::ios::trunc);
        f << v2;
    }
    crux::ModuleAstLookup miss;
    if (crux::daemon_lookup_module_ast(mod_path, 1U << 20, miss) || miss.ast_hit ||
        miss.ast_bytes) {
        std::cerr << "FAIL: mutated file still hit stale AST cache\n";
        fs::remove_all(work, ec);
        return false;
    }

    crux::daemon_cache_evict_all();
    crux::daemon_set_server_process(false);
    fs::remove_all(work, ec);
    return true;
}

} // namespace

int main() {
    try {
        if (!test_roundtrip_corpus()) {
            return 1;
        }
        if (!test_reject_malformed_and_bounds()) {
            return 1;
        }
        if (!test_daemon_ast_cache_lifecycle()) {
            return 1;
        }
        std::cout << "AST_CODEC_SELFTEST: OK\n";
        return 0;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "FAIL: %s\n", e.what());
        return 1;
    } catch (...) {
        std::fprintf(stderr, "FAIL: unknown exception\n");
        return 1;
    }
}
