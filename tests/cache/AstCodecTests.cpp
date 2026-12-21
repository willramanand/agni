#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "base/Digest.hpp"
#include "cache/snapshot/SyntaxCodec.hpp"
#include "daemon.hpp"
#include "daemon/DaemonCache.hpp"
#include "daemon/ModuleCache.hpp"
#include "model/Annotation.hpp"
#include "model/Arena.hpp"
#include "model/Declarations.hpp"
#include "model/Module.hpp"
#include "ParsedModuleEquivalence.hpp"
#include "platform/FileStat.hpp"
#include "source/ModuleLookup.hpp"
#include "source/SourceFile.hpp"
#include "syntax/Layout.hpp"
#include "syntax/Lexer.hpp"
#include "syntax/Parser.hpp"

namespace
{

auto BuildSignedRecord(std::string_view payload) -> std::string
{
    std::string prefix;
    prefix.reserve(Agni::k_AstCodecPrefixBytes);
    prefix.append(Agni::k_AstCodecMagic, sizeof(Agni::k_AstCodecMagic));
    const uint32_t k_Ver = Agni::k_AstCodecVersion;
    const uint32_t k_Flg = 0;
    const uint32_t k_Len = static_cast<uint32_t>(payload.size());
    for (const uint32_t k_V : {k_Ver, k_Flg, k_Len})
    {
        prefix.push_back(static_cast<char>(k_V & 0xFFu));
        prefix.push_back(static_cast<char>((k_V >> 8u) & 0xFFu));
        prefix.push_back(static_cast<char>((k_V >> 16u) & 0xFFu));
        prefix.push_back(static_cast<char>((k_V >> 24u) & 0xFFu));
    }
    const Agni::Digest k_D = Agni::AstCodecChecksum(prefix, payload);
    std::string out;
    out.reserve(Agni::k_AstCodecHeaderBytes + payload.size());
    out.append(prefix);
    out.append(reinterpret_cast<const char*>(k_D.data()), k_D.size());
    out.append(payload);
    return out;
}

void PushVaru(std::string& out, uint64_t v)
{
    while (v >= 0x80u)
    {
        out.push_back(static_cast<char>((v & 0x7Fu) | 0x80u));
        v >>= 7u;
    }
    out.push_back(static_cast<char>(v));
}

auto TestRoundtripCorpus() -> bool
{
    const std::string k_SrcText = R"CX(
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

    Agni::Source source{"corpus.agni", k_SrcText, {}};
    try
    {
        if (!source.TryValidate())
        {
            std::cerr << "FAIL: corpus validate failed\n";
            return false;
        }
        const auto k_Tokens = Agni::Lex(source);
        const Agni::Module k_Parsed = Agni::Parse(source, k_Tokens);
        if (!source.m_Diagnostics.empty())
        {
            std::cerr << "FAIL: corpus parse had " << source.m_Diagnostics.size()
                      << " diagnostics: " << source.m_Diagnostics.front().m_Message << "\n";
            return false;
        }
        const auto k_Encoded = Agni::EncodeModuleAst(k_Parsed);
        if (!k_Encoded)
        {
            std::cerr << "FAIL: encode_module_ast returned nullopt\n";
            return false;
        }
        Agni::Module decoded;
        if (!Agni::DecodeModuleAst(k_Encoded->m_Bytes, source.m_Text.size(), decoded))
        {
            std::cerr << "FAIL: decode_module_ast failed on valid corpus\n";
            return false;
        }
        std::string mismatch;
        if (!Agni::ParsedModulesEquivalent(k_Parsed, decoded, &mismatch))
        {
            std::cerr << "FAIL: decoded module != parsed: " << mismatch << "\n";
            return false;
        }
        // L10.10 Part 1: verify AST + codec roundtrip for async interface
        // requirements, H.m.Op / Self.m.Op associated op paths, async closures, and
        // async fn main.
        const std::string k_L1010Src = R"CX(module l10_10_codec;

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
        Agni::Source l10Source{"l10_10_codec.agni", k_L1010Src, {}};
        if (!l10Source.TryValidate())
        {
            std::cerr << "FAIL: l10_10 validate failed\n";
            return false;
        }
        const auto k_L10Tokens = Agni::Lex(l10Source);
        Agni::SyntaxLayout l10Layout;
        Agni::Module l10Parsed = Agni::Parse(l10Source, k_L10Tokens, {.m_Layout = &l10Layout});
        if (!l10Source.m_Diagnostics.empty())
        {
            std::cerr << "FAIL: l10_10 parse had " << l10Source.m_Diagnostics.size()
                      << " diagnostics: " << l10Source.m_Diagnostics.front().m_Message << "\n";
            return false;
        }
        if (l10Parsed.m_Interfaces.size() != 1 || !l10Parsed.m_Interfaces[0].HasAsyncRequirement())
        {
            std::cerr << "FAIL: interface async requirement flag missing in AST\n";
            return false;
        }
        bool sawAsyncClosure = false;
        bool sawAsyncMain = false;
        for (const auto& fn : l10Parsed.m_Functions)
        {
            if (fn.IsAsyncClosure())
            {
                sawAsyncClosure = true;
            }
            if (fn.m_Name == "main" && fn.m_AsyncFunction)
            {
                sawAsyncMain = true;
            }
        }
        if (!sawAsyncClosure || !sawAsyncMain)
        {
            std::cerr << "FAIL: async closure or async fn main missing in AST\n";
            return false;
        }
        const auto k_L10Enc = Agni::EncodeModuleAst(l10Parsed);
        if (!k_L10Enc)
        {
            std::cerr << "FAIL: encode_module_ast failed on l10_10 fixture\n";
            return false;
        }
        Agni::Module l10Dec;
        if (!Agni::DecodeModuleAst(k_L10Enc->m_Bytes, l10Source.m_Text.size(), l10Dec))
        {
            std::cerr << "FAIL: decode_module_ast failed on l10_10 fixture\n";
            return false;
        }
        if (!Agni::ParsedModulesEquivalent(l10Parsed, l10Dec, &mismatch))
        {
            std::cerr << "FAIL: decoded l10_10 module != parsed: " << mismatch << "\n";
            return false;
        }
        return true;
    }
    catch (const std::exception& ex)
    {
        std::cerr << "FAIL: exception in corpus test: " << ex.what() << "\n";
        for (const auto& d : source.m_Diagnostics)
        {
            std::cerr << "  diag: " << d.m_Message << "\n";
        }
        return false;
    }
}

auto TestRejectMalformedAndBounds() -> bool
{
    Agni::Source source{"tiny.agni", "module tiny;\npub fn f(x: i32): i32 { return x + 1; }\n", {}};
    if (!source.TryValidate())
    {
        std::cerr << "FAIL: tiny validate failed\n";
        return false;
    }
    const auto k_Tokens = Agni::Lex(source);
    const Agni::Module k_Parsed = Agni::Parse(source, k_Tokens);
    auto enc = Agni::EncodeModuleAst(k_Parsed);
    if (!enc)
    {
        std::cerr << "FAIL: tiny encode failed\n";
        return false;
    }
    const std::string k_Valid = enc->m_Bytes;
    Agni::Module out;

    // 1. Bad magic
    {
        std::string bad = k_Valid;
        bad[0] = 'X';
        if (Agni::DecodeModuleAst(bad, source.m_Text.size(), out))
        {
            std::cerr << "FAIL: bad magic accepted\n";
            return false;
        }
    }
    // 2. Wrong version
    {
        std::string bad = k_Valid;
        bad[8] = 99;
        if (Agni::DecodeModuleAst(bad, source.m_Text.size(), out))
        {
            std::cerr << "FAIL: bad version accepted\n";
            return false;
        }
    }
    // 3. Bit flip in payload (checksum mismatch)
    {
        std::string bad = k_Valid;
        bad.back() ^= 0x01;
        if (Agni::DecodeModuleAst(bad, source.m_Text.size(), out))
        {
            std::cerr << "FAIL: corrupted payload accepted\n";
            return false;
        }
    }
    // 4. Truncated at every header and body cut point
    for (size_t cut = 0; cut < k_Valid.size(); ++cut)
    {
        if (Agni::DecodeModuleAst(std::string_view(k_Valid).substr(0, cut), source.m_Text.size(), out))
        {
            std::cerr << "FAIL: truncated record at " << cut << " accepted\n";
            return false;
        }
    }
    // 5. Trailing garbage (both outside length header and signed inside payload)
    {
        std::string bad = k_Valid;
        bad.push_back('\x42');
        if (Agni::DecodeModuleAst(bad, source.m_Text.size(), out))
        {
            std::cerr << "FAIL: trailing outer bytes accepted\n";
            return false;
        }
        std::string signedTrailing = k_Valid.substr(Agni::k_AstCodecHeaderBytes);
        signedTrailing.push_back('\x42');
        if (Agni::DecodeModuleAst(BuildSignedRecord(signedTrailing), source.m_Text.size(), out))
        {
            std::cerr << "FAIL: trailing signed payload bytes accepted\n";
            return false;
        }
    }
    // 6. Valid checksum + oversized string table count
    {
        std::string p;
        PushVaru(p, Agni::k_AstCodecMaxStrings + 1);
        if (Agni::DecodeModuleAst(BuildSignedRecord(p), SIZE_MAX, out))
        {
            std::cerr << "FAIL: oversized string table count accepted\n";
            return false;
        }
    }
    // 7. Valid checksum + string length > remaining bytes / > cap
    {
        std::string p;
        PushVaru(p, 1);
        PushVaru(p, 999999);
        p.append("abc");
        if (Agni::DecodeModuleAst(BuildSignedRecord(p), SIZE_MAX, out))
        {
            std::cerr << "FAIL: oversized string length accepted\n";
            return false;
        }
    }
    // 8. Valid checksum + truncated / huge vector count in functions
    {
        std::string p;
        PushVaru(p, 1);
        PushVaru(p, 1);
        p.push_back('m');
        // module name=0, std_root={0,0}, doc={0,0}, inactive=0, functions
        // count=500000
        PushVaru(p, 0);
        PushVaru(p, 0);
        PushVaru(p, 0);
        PushVaru(p, 0);
        PushVaru(p, 0);
        p.push_back(0);
        PushVaru(p, Agni::k_AstCodecMaxVecItems + 10);
        if (Agni::DecodeModuleAst(BuildSignedRecord(p), SIZE_MAX, out))
        {
            std::cerr << "FAIL: oversized vector count accepted\n";
            return false;
        }
    }
    // 9. Deeply nested expression > kAstCodecMaxDepth (512) rejected on encode
    // AND decode
    {
        Agni::Module deep;
        Agni::EnsureArena(deep);
        const Agni::AstArenaScope k_Scope(deep.m_Arena.get());
        auto e = Agni::MakeExpr<Agni::Expr>();
        e->m_Kind = Agni::Expr::Kind::Integer;
        e->m_Text = "1";
        for (size_t i = 0; i < Agni::k_AstCodecMaxDepth + 8; ++i)
        {
            auto wrap = Agni::MakeExpr<Agni::Expr>();
            wrap->m_Kind = Agni::Expr::Kind::Unary;
            wrap->m_Text = "-";
            wrap->m_Args.push_back(std::move(e));
            e = std::move(wrap);
        }
        Agni::Constant c;
        c.m_Name = "DEEP";
        c.m_Expr = std::move(e);
        c.m_PublicSymbol = false;
        deep.m_Constants.push_back(std::move(c));
        if (Agni::EncodeModuleAst(deep).has_value())
        {
            std::cerr << "FAIL: encoder accepted depth > ast_codec_max_depth\n";
            return false;
        }
    }
    // 10. Crafted nested TargetPredicate > kAstCodecMaxDepth with valid
    // checksum rejected on decode
    {
        std::string p;
        // String table: 1 empty string
        PushVaru(p, 1);
        PushVaru(p, 0);
        // Module name=0, std_root={0,0}, doc={0,0}, inactive=0
        PushVaru(p, 0);
        PushVaru(p, 0);
        PushVaru(p, 0);
        PushVaru(p, 0);
        PushVaru(p, 0);
        p.push_back(0);
        // 13 empty vecs up to target_conditions:
        // functions, constants, aliases, imports, structures, enumerations,
        // globals, interfaces, std_only, pkg_only, conformances,
        // associated_definitions, explicit_owner_args, static_asserts,
        // condition_inputs (15 counts)
        for (int i = 0; i < 15; ++i)
        {
            PushVaru(p, 0);
        }
        // target_conditions count = 1, nested Not chain of depth (max_depth + 5)
        PushVaru(p, 1);
        for (size_t d = 0; d < Agni::k_AstCodecMaxDepth + 5; ++d)
        {
            p.push_back(static_cast<char>(Agni::TargetPredicate::Kind::Not));
            PushVaru(p, 0);
            PushVaru(p, 0);
            PushVaru(p, 0);
            PushVaru(p, 0);
            PushVaru(p, 1); // 1 child
        }
        if (Agni::DecodeModuleAst(BuildSignedRecord(p), SIZE_MAX, out))
        {
            std::cerr << "FAIL: deep recursion bomb accepted by decoder\n";
            return false;
        }
    }
    return true;
}

auto TestDaemonAstCacheLifecycle() -> bool
{
    namespace Fs = std::filesystem;
    std::error_code ec;
    const Fs::path k_TempDir = Fs::temp_directory_path(ec);
    if (ec)
    {
        std::cerr << "FAIL: cannot resolve temp dir\n";
        return false;
    }
    const Fs::path k_Work = k_TempDir / ("agni_ast_cache_selftest_" +
                                         std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    Fs::create_directories(k_Work, ec);
    if (ec)
    {
        std::cerr << "FAIL: cannot create temp dir\n";
        return false;
    }

    Fs::path modPath = Fs::weakly_canonical(k_Work / "mod.agni", ec);
    if (ec)
    {
        modPath = k_Work / "mod.agni";
    }
    const std::string k_V1 = "module mod;\npub fn add1(x: i32): i32 { return x + 1; }\n";
    {
        std::ofstream f(modPath, std::ios::binary);
        f << k_V1;
    }

    Agni::daemon_set_server_process(true);
    Agni::DaemonCacheEvictAll();
    Agni::DaemonResetAstReuseCount();

    Agni::Source s1{modPath.string(), k_V1, {}};
    if (!s1.TryValidate())
    {
        std::cerr << "FAIL: s1 validate failed\n";
        Fs::remove_all(k_Work, ec);
        return false;
    }
    const auto k_Tok1 = Agni::Lex(s1);
    const Agni::Module k_M1 = Agni::Parse(s1, k_Tok1);
    const auto k_St1 = Agni::QueryFileStat(modPath);
    if (!k_St1)
    {
        std::cerr << "FAIL: QueryFileStat returned nullopt\n";
        Fs::remove_all(k_Work, ec);
        return false;
    }

    Agni::DaemonStoreModuleAst(modPath, *k_St1, s1, {}, k_M1);

    Agni::ModuleAstLookup hit;
    if (!Agni::DaemonLookupModuleAst(modPath, 1U << 20, hit) || !hit.m_SourceHit || !hit.m_AstHit || !hit.m_AstBytes)
    {
        std::cerr << "FAIL: warm daemon AST lookup missed\n";
        Fs::remove_all(k_Work, ec);
        return false;
    }

    Agni::Module m1Dec;
    if (!Agni::DaemonDecodeModuleAst(modPath, *hit.m_AstBytes, hit.m_SourceText.size(), m1Dec))
    {
        std::cerr << "FAIL: daemon_decode_module_ast failed\n";
        Fs::remove_all(k_Work, ec);
        return false;
    }
    if (Agni::DaemonAstReuseCount() != 1)
    {
        std::cerr << "FAIL: expected ast reuse count == 1\n";
        Fs::remove_all(k_Work, ec);
        return false;
    }
    std::string mismatch;
    if (!Agni::ParsedModulesEquivalent(k_M1, m1Dec, &mismatch))
    {
        std::cerr << "FAIL: cached decoded AST mismatch: " << mismatch << "\n";
        Fs::remove_all(k_Work, ec);
        return false;
    }

    // Corrupt AST bytes fallback safely without crashing or incrementing reuse
    // count.
    std::string badBlob = *hit.m_AstBytes;
    badBlob[badBlob.size() / 2] ^= 0x55;
    Agni::Module mBad;
    if (Agni::DaemonDecodeModuleAst(modPath, badBlob, hit.m_SourceText.size(), mBad))
    {
        std::cerr << "FAIL: corrupted daemon AST blob decoded cleanly\n";
        Fs::remove_all(k_Work, ec);
        return false;
    }
    if (Agni::DaemonAstReuseCount() != 1)
    {
        std::cerr << "FAIL: corrupt decode incremented reuse count\n";
        Fs::remove_all(k_Work, ec);
        return false;
    }

    // Mutate file on disk (even within same second/racily-clean window): lookup
    // MUST invalidate.
    const std::string k_V2 = "module mod;\npub fn add2(x: i32): i32 { return x + 2; }\n";
    {
        std::ofstream f(modPath, std::ios::binary | std::ios::trunc);
        f << k_V2;
    }
    Agni::ModuleAstLookup miss;
    if (Agni::DaemonLookupModuleAst(modPath, 1U << 20, miss) || miss.m_AstHit || miss.m_AstBytes)
    {
        std::cerr << "FAIL: mutated file still hit stale AST cache\n";
        Fs::remove_all(k_Work, ec);
        return false;
    }

    Agni::DaemonCacheEvictAll();
    Agni::daemon_set_server_process(false);
    Fs::remove_all(k_Work, ec);
    return true;
}

} // namespace

auto main() -> int
{
    try
    {
        if (!TestRoundtripCorpus())
        {
            return 1;
        }
        if (!TestRejectMalformedAndBounds())
        {
            return 1;
        }
        if (!TestDaemonAstCacheLifecycle())
        {
            return 1;
        }
        std::cout << "AST_CODEC_SELFTEST: OK\n";
        return 0;
    }
    catch (const std::exception& e)
    {
        std::fprintf(stderr, "FAIL: %s\n", e.what());
        return 1;
    }
    catch (...)
    {
        std::fprintf(stderr, "FAIL: unknown exception\n");
        return 1;
    }
}
