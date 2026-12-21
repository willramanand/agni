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

namespace {

std::string BuildSignedRecord(std::string_view payload) {
  std::string prefix;
  prefix.reserve(Agni::kAstCodecPrefixBytes);
  prefix.append(Agni::kAstCodecMagic, sizeof(Agni::kAstCodecMagic));
  const uint32_t ver = Agni::kAstCodecVersion;
  const uint32_t flg = 0;
  const uint32_t len = static_cast<uint32_t>(payload.size());
  for (uint32_t v : {ver, flg, len}) {
    prefix.push_back(static_cast<char>(v & 0xFFu));
    prefix.push_back(static_cast<char>((v >> 8u) & 0xFFu));
    prefix.push_back(static_cast<char>((v >> 16u) & 0xFFu));
    prefix.push_back(static_cast<char>((v >> 24u) & 0xFFu));
  }
  const Agni::Digest d = Agni::AstCodecChecksum(prefix, payload);
  std::string out;
  out.reserve(Agni::kAstCodecHeaderBytes + payload.size());
  out.append(prefix);
  out.append(reinterpret_cast<const char*>(d.data()), d.size());
  out.append(payload);
  return out;
}

void PushVaru(std::string& out, uint64_t v) {
  while (v >= 0x80u) {
    out.push_back(static_cast<char>((v & 0x7Fu) | 0x80u));
    v >>= 7u;
  }
  out.push_back(static_cast<char>(v));
}

bool TestRoundtripCorpus() {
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

  Agni::Source source{"corpus.agni", src_text, {}};
  try {
    if (!source.TryValidate()) {
      std::cerr << "FAIL: corpus validate failed\n";
      return false;
    }
    auto tokens = Agni::Lex(source);
    Agni::Module parsed = Agni::Parse(source, tokens);
    if (!source.m_Diagnostics.empty()) {
      std::cerr << "FAIL: corpus parse had " << source.m_Diagnostics.size()
                << " diagnostics: " << source.m_Diagnostics.front().m_Message
                << "\n";
      return false;
    }
    const auto encoded = Agni::EncodeModuleAst(parsed);
    if (!encoded) {
      std::cerr << "FAIL: encode_module_ast returned nullopt\n";
      return false;
    }
    Agni::Module decoded;
    if (!Agni::DecodeModuleAst(encoded->bytes, source.m_Text.size(), decoded)) {
      std::cerr << "FAIL: decode_module_ast failed on valid corpus\n";
      return false;
    }
    std::string mismatch;
    if (!Agni::ParsedModulesEquivalent(parsed, decoded, &mismatch)) {
      std::cerr << "FAIL: decoded module != parsed: " << mismatch << "\n";
      return false;
    }
    // L10.10 Part 1: verify AST + codec roundtrip for async interface
    // requirements, H.m.Op / Self.m.Op associated op paths, async closures, and
    // async fn main.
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
    Agni::Source l10_source{"l10_10_codec.agni", l10_10_src, {}};
    if (!l10_source.TryValidate()) {
      std::cerr << "FAIL: l10_10 validate failed\n";
      return false;
    }
    auto l10_tokens = Agni::Lex(l10_source);
    Agni::SyntaxLayout l10_layout;
    Agni::Module l10_parsed =
        Agni::Parse(l10_source, l10_tokens, {.m_Layout = &l10_layout});
    if (!l10_source.m_Diagnostics.empty()) {
      std::cerr << "FAIL: l10_10 parse had " << l10_source.m_Diagnostics.size()
                << " diagnostics: " << l10_source.m_Diagnostics.front().m_Message
                << "\n";
      return false;
    }
    if (l10_parsed.m_Interfaces.size() != 1 ||
        !l10_parsed.m_Interfaces[0].HasAsyncRequirement()) {
      std::cerr << "FAIL: interface async requirement flag missing in AST\n";
      return false;
    }
    bool saw_async_closure = false;
    bool saw_async_main = false;
    for (const auto& fn : l10_parsed.m_Functions) {
      if (fn.IsAsyncClosure()) {
        saw_async_closure = true;
      }
      if (fn.m_Name == "main" && fn.m_AsyncFunction) {
        saw_async_main = true;
      }
    }
    if (!saw_async_closure || !saw_async_main) {
      std::cerr << "FAIL: async closure or async fn main missing in AST\n";
      return false;
    }
    const auto l10_enc = Agni::EncodeModuleAst(l10_parsed);
    if (!l10_enc) {
      std::cerr << "FAIL: encode_module_ast failed on l10_10 fixture\n";
      return false;
    }
    Agni::Module l10_dec;
    if (!Agni::DecodeModuleAst(l10_enc->bytes, l10_source.m_Text.size(),
                               l10_dec)) {
      std::cerr << "FAIL: decode_module_ast failed on l10_10 fixture\n";
      return false;
    }
    if (!Agni::ParsedModulesEquivalent(l10_parsed, l10_dec, &mismatch)) {
      std::cerr << "FAIL: decoded l10_10 module != parsed: " << mismatch
                << "\n";
      return false;
    }
    return true;
  } catch (const std::exception& ex) {
    std::cerr << "FAIL: exception in corpus test: " << ex.what() << "\n";
    for (const auto& d : source.m_Diagnostics) {
      std::cerr << "  diag: " << d.m_Message << "\n";
    }
    return false;
  }
}

bool TestRejectMalformedAndBounds() {
  Agni::Source source{"tiny.agni",
                      "module tiny;\npub fn f(x: i32): i32 { return x + 1; }\n",
                      {}};
  if (!source.TryValidate()) {
    std::cerr << "FAIL: tiny validate failed\n";
    return false;
  }
  auto tokens = Agni::Lex(source);
  Agni::Module parsed = Agni::Parse(source, tokens);
  auto enc = Agni::EncodeModuleAst(parsed);
  if (!enc) {
    std::cerr << "FAIL: tiny encode failed\n";
    return false;
  }
  const std::string valid = enc->bytes;
  Agni::Module out;

  // 1. Bad magic
  {
    std::string bad = valid;
    bad[0] = 'X';
    if (Agni::DecodeModuleAst(bad, source.m_Text.size(), out)) {
      std::cerr << "FAIL: bad magic accepted\n";
      return false;
    }
  }
  // 2. Wrong version
  {
    std::string bad = valid;
    bad[8] = 99;
    if (Agni::DecodeModuleAst(bad, source.m_Text.size(), out)) {
      std::cerr << "FAIL: bad version accepted\n";
      return false;
    }
  }
  // 3. Bit flip in payload (checksum mismatch)
  {
    std::string bad = valid;
    bad.back() ^= 0x01;
    if (Agni::DecodeModuleAst(bad, source.m_Text.size(), out)) {
      std::cerr << "FAIL: corrupted payload accepted\n";
      return false;
    }
  }
  // 4. Truncated at every header and body cut point
  for (size_t cut = 0; cut < valid.size(); ++cut) {
    if (Agni::DecodeModuleAst(std::string_view(valid).substr(0, cut),
                              source.m_Text.size(), out)) {
      std::cerr << "FAIL: truncated record at " << cut << " accepted\n";
      return false;
    }
  }
  // 5. Trailing garbage (both outside length header and signed inside payload)
  {
    std::string bad = valid;
    bad.push_back('\x42');
    if (Agni::DecodeModuleAst(bad, source.m_Text.size(), out)) {
      std::cerr << "FAIL: trailing outer bytes accepted\n";
      return false;
    }
    std::string signed_trailing = valid.substr(Agni::kAstCodecHeaderBytes);
    signed_trailing.push_back('\x42');
    if (Agni::DecodeModuleAst(BuildSignedRecord(signed_trailing),
                              source.m_Text.size(), out)) {
      std::cerr << "FAIL: trailing signed payload bytes accepted\n";
      return false;
    }
  }
  // 6. Valid checksum + oversized string table count
  {
    std::string p;
    PushVaru(p, Agni::kAstCodecMaxStrings + 1);
    if (Agni::DecodeModuleAst(BuildSignedRecord(p), SIZE_MAX, out)) {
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
    if (Agni::DecodeModuleAst(BuildSignedRecord(p), SIZE_MAX, out)) {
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
    PushVaru(p, Agni::kAstCodecMaxVecItems + 10);
    if (Agni::DecodeModuleAst(BuildSignedRecord(p), SIZE_MAX, out)) {
      std::cerr << "FAIL: oversized vector count accepted\n";
      return false;
    }
  }
  // 9. Deeply nested expression > kAstCodecMaxDepth (512) rejected on encode
  // AND decode
  {
    Agni::Module deep;
    Agni::EnsureArena(deep);
    Agni::AstArenaScope scope(deep.m_Arena.get());
    auto e = Agni::MakeExpr<Agni::Expr>();
    e->m_Kind = Agni::Expr::Kind::Integer;
    e->m_Text = "1";
    for (size_t i = 0; i < Agni::kAstCodecMaxDepth + 8; ++i) {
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
    if (Agni::EncodeModuleAst(deep).has_value()) {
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
    for (int i = 0; i < 15; ++i) {
      PushVaru(p, 0);
    }
    // target_conditions count = 1, nested Not chain of depth (max_depth + 5)
    PushVaru(p, 1);
    for (size_t d = 0; d < Agni::kAstCodecMaxDepth + 5; ++d) {
      p.push_back(static_cast<char>(Agni::TargetPredicate::Kind::Not));
      PushVaru(p, 0);
      PushVaru(p, 0);
      PushVaru(p, 0);
      PushVaru(p, 0);
      PushVaru(p, 1);  // 1 child
    }
    if (Agni::DecodeModuleAst(BuildSignedRecord(p), SIZE_MAX, out)) {
      std::cerr << "FAIL: deep recursion bomb accepted by decoder\n";
      return false;
    }
  }
  return true;
}

bool TestDaemonAstCacheLifecycle() {
  namespace fs = std::filesystem;
  std::error_code ec;
  const fs::path temp_dir = fs::temp_directory_path(ec);
  if (ec) {
    std::cerr << "FAIL: cannot resolve temp dir\n";
    return false;
  }
  const fs::path work =
      temp_dir /
      ("agni_ast_cache_selftest_" +
       std::to_string(
           std::chrono::steady_clock::now().time_since_epoch().count()));
  fs::create_directories(work, ec);
  if (ec) {
    std::cerr << "FAIL: cannot create temp dir\n";
    return false;
  }

  fs::path mod_path = fs::weakly_canonical(work / "mod.agni", ec);
  if (ec) {
    mod_path = work / "mod.agni";
  }
  const std::string v1 =
      "module mod;\npub fn add1(x: i32): i32 { return x + 1; }\n";
  {
    std::ofstream f(mod_path, std::ios::binary);
    f << v1;
  }

  Agni::daemon_set_server_process(true);
  Agni::DaemonCacheEvictAll();
  Agni::DaemonResetAstReuseCount();

  Agni::Source s1{mod_path.string(), v1, {}};
  if (!s1.TryValidate()) {
    std::cerr << "FAIL: s1 validate failed\n";
    fs::remove_all(work, ec);
    return false;
  }
  auto tok1 = Agni::Lex(s1);
  Agni::Module m1 = Agni::Parse(s1, tok1);
  const auto st1 = Agni::QueryFileStat(mod_path);
  if (!st1) {
    std::cerr << "FAIL: QueryFileStat returned nullopt\n";
    fs::remove_all(work, ec);
    return false;
  }

  Agni::DaemonStoreModuleAst(mod_path, *st1, s1, {}, m1);

  Agni::ModuleAstLookup hit;
  if (!Agni::DaemonLookupModuleAst(mod_path, 1U << 20, hit) ||
      !hit.m_SourceHit || !hit.m_AstHit || !hit.m_AstBytes) {
    std::cerr << "FAIL: warm daemon AST lookup missed\n";
    fs::remove_all(work, ec);
    return false;
  }

  Agni::Module m1_dec;
  if (!Agni::DaemonDecodeModuleAst(mod_path, *hit.m_AstBytes,
                                   hit.m_SourceText.size(), m1_dec)) {
    std::cerr << "FAIL: daemon_decode_module_ast failed\n";
    fs::remove_all(work, ec);
    return false;
  }
  if (Agni::DaemonAstReuseCount() != 1) {
    std::cerr << "FAIL: expected ast reuse count == 1\n";
    fs::remove_all(work, ec);
    return false;
  }
  std::string mismatch;
  if (!Agni::ParsedModulesEquivalent(m1, m1_dec, &mismatch)) {
    std::cerr << "FAIL: cached decoded AST mismatch: " << mismatch << "\n";
    fs::remove_all(work, ec);
    return false;
  }

  // Corrupt AST bytes fallback safely without crashing or incrementing reuse
  // count.
  std::string bad_blob = *hit.m_AstBytes;
  bad_blob[bad_blob.size() / 2] ^= 0x55;
  Agni::Module m_bad;
  if (Agni::DaemonDecodeModuleAst(mod_path, bad_blob, hit.m_SourceText.size(),
                                  m_bad)) {
    std::cerr << "FAIL: corrupted daemon AST blob decoded cleanly\n";
    fs::remove_all(work, ec);
    return false;
  }
  if (Agni::DaemonAstReuseCount() != 1) {
    std::cerr << "FAIL: corrupt decode incremented reuse count\n";
    fs::remove_all(work, ec);
    return false;
  }

  // Mutate file on disk (even within same second/racily-clean window): lookup
  // MUST invalidate.
  const std::string v2 =
      "module mod;\npub fn add2(x: i32): i32 { return x + 2; }\n";
  {
    std::ofstream f(mod_path, std::ios::binary | std::ios::trunc);
    f << v2;
  }
  Agni::ModuleAstLookup miss;
  if (Agni::DaemonLookupModuleAst(mod_path, 1U << 20, miss) || miss.m_AstHit ||
      miss.m_AstBytes) {
    std::cerr << "FAIL: mutated file still hit stale AST cache\n";
    fs::remove_all(work, ec);
    return false;
  }

  Agni::DaemonCacheEvictAll();
  Agni::daemon_set_server_process(false);
  fs::remove_all(work, ec);
  return true;
}

}  // namespace

int main() {
  try {
    if (!TestRoundtripCorpus()) {
      return 1;
    }
    if (!TestRejectMalformedAndBounds()) {
      return 1;
    }
    if (!TestDaemonAstCacheLifecycle()) {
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
