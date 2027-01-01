#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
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
#include "Daemon.hpp"
#include "daemon/DaemonCache.hpp"
#include "daemon/ModuleCache.hpp"
#include "model/Annotation.hpp"
#include "model/Arena.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/LanguageMode.hpp"
#include "model/Module.hpp"
#include "model/Type.hpp"
#include "ParsedModuleEquivalence.hpp"
#include "platform/Environment.hpp"
#include "platform/FileStat.hpp"
#include "source/ModuleLookup.hpp"
#include "source/SourceFile.hpp"
#include "syntax/Layout.hpp"
#include "syntax/Lexer.hpp"
#include "syntax/Parser.hpp"

namespace
{

class EnvOverrideGuard
{
public:
    explicit EnvOverrideGuard(std::string key) : m_Key(std::move(key))
    {
        auto prev = Agni::TryEnvironmentValue(m_Key.c_str());
        if (prev.has_value())
        {
            m_Previous = std::move(*prev);
        }
        (void)Agni::ProcessVariable(m_Key).Apply();
    }

    ~EnvOverrideGuard()
    {
        if (m_Previous.has_value())
        {
            (void)Agni::ProcessVariable(m_Key, *m_Previous).Apply();
        }
        else
        {
            (void)Agni::ProcessVariable(m_Key).Apply();
        }
    }

    EnvOverrideGuard(const EnvOverrideGuard&) = delete;
    auto operator=(const EnvOverrideGuard&) -> EnvOverrideGuard& = delete;

private:
    std::string m_Key;
    std::optional<std::string> m_Previous;
};

class ServerProcessGuard
{
public:
    explicit ServerProcessGuard(bool enabled)
    {
        Agni::DaemonSetServerProcess(enabled);
    }

    ~ServerProcessGuard()
    {
        Agni::DaemonCacheEvictAll();
        Agni::DaemonSetServerProcess(false);
    }

    ServerProcessGuard(const ServerProcessGuard&) = delete;
    auto operator=(const ServerProcessGuard&) -> ServerProcessGuard& = delete;
};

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
    const size_t k_DigestOffset = out.size();
    out.resize(k_DigestOffset + k_D.size());
    std::memcpy(out.data() + k_DigestOffset, k_D.data(), k_D.size());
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
    fn score(): i32 {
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

pub struct Widget<T>: Measurable {
    pub value: T;
}

pub struct OwnBox<linear T> {
    pub value: T;
}

OwnBox<T> impl not Copy;
OwnBox<T: Share> impl unsafe Share;

type Widget::Item = i32;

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
    async fn handle(req: i32): i32;
    fn peek_op(op: Self::handle::Op): i32;
}

pub fn hold_op<H: Handler>(op: Holder<H::handle::Op>): H::handle::Op {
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
    const Agni::Module k_L10Parsed = Agni::Parse(l10Source, k_L10Tokens, {.m_Layout = &l10Layout});
    if (!l10Source.m_Diagnostics.empty())
    {
        std::cerr << "FAIL: l10_10 parse had " << l10Source.m_Diagnostics.size()
                  << " diagnostics: " << l10Source.m_Diagnostics.front().m_Message << "\n";
        return false;
    }
    if (k_L10Parsed.m_Interfaces.size() != 1 || !k_L10Parsed.m_Interfaces[0].HasAsyncRequirement())
    {
        std::cerr << "FAIL: interface async requirement flag missing in AST\n";
        return false;
    }
    bool sawAsyncClosure = false;
    bool sawAsyncMain = false;
    for (const auto& fn : k_L10Parsed.m_Functions)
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
    const auto k_L10Enc = Agni::EncodeModuleAst(k_L10Parsed);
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
    if (!Agni::ParsedModulesEquivalent(k_L10Parsed, l10Dec, &mismatch))
    {
        std::cerr << "FAIL: decoded l10_10 module != parsed: " << mismatch << "\n";
        return false;
    }
    return true;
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
        bad.back() = static_cast<char>(static_cast<unsigned char>(bad.back()) ^ 0x01U);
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

auto RoundtripCheck(const Agni::Module& orig, const char* label) -> bool
{
    const auto k_Enc = Agni::EncodeModuleAst(orig);
    if (!k_Enc)
    {
        std::cerr << "FAIL: encode failed for " << label << "\n";
        return false;
    }
    Agni::Module dec;
    if (!Agni::DecodeModuleAst(k_Enc->m_Bytes, SIZE_MAX, dec))
    {
        std::cerr << "FAIL: decode failed for " << label << "\n";
        return false;
    }
    std::string mismatch;
    if (!Agni::ParsedModulesEquivalent(orig, dec, &mismatch))
    {
        std::cerr << "FAIL: roundtrip mismatch for " << label << ": " << mismatch << "\n";
        return false;
    }
    return true;
}

auto RequireNotEquiv(const Agni::Module& a, const Agni::Module& b, const char* label) -> bool
{
    if (Agni::ParsedModulesEquivalent(a, b))
    {
        std::cerr << "FAIL: expected inequality for " << label << "\n";
        return false;
    }
    return true;
}

auto TestEquivalenceMutations() -> bool
{
    // CR-327: parameter default presence, span, and expression.
    {
        const auto k_MakeParamDefaultMod = [](bool hasDefault, Agni::Span defSpan, const char* litText) -> Agni::Module
        {
            Agni::Module m;
            m.m_Name = "param_defaults";
            Agni::EnsureArena(m);
            Agni::Function fn;
            fn.m_Name = "connect";
            fn.m_Result = Agni::Type{"void"};
            Agni::Parameter p;
            p.m_Name = "port";
            p.m_Type = Agni::Type{"u16"};
            p.m_Span = {10, 19};
            p.m_HasDefault = hasDefault;
            if (hasDefault)
            {
                p.m_DefaultSpan = defSpan;
                auto expr = std::make_shared<Agni::Expr>();
                expr->m_Kind = Agni::Expr::Kind::Integer;
                expr->m_Text = litText;
                expr->m_Span = defSpan;
                p.m_DefaultExpr = std::move(expr);
            }
            fn.m_Parameters.push_back(std::move(p));
            m.m_Functions.push_back(std::move(fn));
            return m;
        };

        const Agni::Module k_Base = k_MakeParamDefaultMod(true, {22, 25}, "443");
        const Agni::Module k_NoDefault = k_MakeParamDefaultMod(false, {}, "");
        const Agni::Module k_DiffSpan = k_MakeParamDefaultMod(true, {23, 26}, "443");
        const Agni::Module k_DiffExpr = k_MakeParamDefaultMod(true, {22, 25}, "8443");
        if (!RoundtripCheck(k_Base, "CR-327 base") || !RoundtripCheck(k_NoDefault, "CR-327 no default") ||
            !RequireNotEquiv(k_Base, k_NoDefault, "CR-327 default presence") ||
            !RequireNotEquiv(k_Base, k_DiffSpan, "CR-327 default span") ||
            !RequireNotEquiv(k_Base, k_DiffExpr, "CR-327 default expr"))
        {
            return false;
        }
    }

    // CR-328: module language mode round-trips and participates in equivalence.
    {
        Agni::Module legacy;
        legacy.m_Name = "lang_mode";
        legacy.m_LanguageMode = Agni::LanguageMode::Legacy;
        Agni::Module beta;
        beta.m_Name = "lang_mode";
        beta.m_LanguageMode = Agni::LanguageMode::Beta2026;
        if (!RoundtripCheck(legacy, "CR-328 legacy") || !RoundtripCheck(beta, "CR-328 beta2026") ||
            !RequireNotEquiv(legacy, beta, "CR-328 language mode"))
        {
            return false;
        }
    }

    // CR-329: enum backing-type metadata (m_ReprSpan, m_ColonSingleTarget, m_ColonSingleSpan).
    {
        const auto k_MakeEnumMod = [](Agni::Span reprSpan, const char* colonTarget,
                                      Agni::Span colonSpan) -> Agni::Module
        {
            Agni::Module m;
            m.m_Name = "enum_meta";
            Agni::Enumeration en;
            en.m_Name = "Status";
            en.m_ModuleName = "enum_meta";
            en.m_Type = Agni::Type{"Status"};
            en.m_Span = {0, 30};
            en.m_ReprType = Agni::Type{"u8"};
            en.m_ReprSpan = reprSpan;
            if (colonTarget != nullptr)
            {
                en.m_ColonSingleTarget = Agni::Type{colonTarget};
                en.m_ColonSingleSpan = colonSpan;
            }
            m.m_Enumerations.push_back(std::move(en));
            return m;
        };

        const Agni::Module k_Base = k_MakeEnumMod({14, 16}, "Tag", {14, 17});
        const Agni::Module k_DiffReprSpan = k_MakeEnumMod({15, 17}, "Tag", {14, 17});
        const Agni::Module k_DiffColonTarget = k_MakeEnumMod({14, 16}, "Other", {14, 17});
        const Agni::Module k_NoColonTarget = k_MakeEnumMod({14, 16}, nullptr, {0, 0});
        const Agni::Module k_DiffColonSpan = k_MakeEnumMod({14, 16}, "Tag", {15, 18});
        if (!RoundtripCheck(k_Base, "CR-329 base") || !RequireNotEquiv(k_Base, k_DiffReprSpan, "CR-329 repr span") ||
            !RequireNotEquiv(k_Base, k_DiffColonTarget, "CR-329 colon single target") ||
            !RequireNotEquiv(k_Base, k_NoColonTarget, "CR-329 colon single presence") ||
            !RequireNotEquiv(k_Base, k_DiffColonSpan, "CR-329 colon single span"))
        {
            return false;
        }
    }

    // CR-330: Type::m_ShareQualified.
    {
        const auto k_MakeShareMod = [](bool shareQualified) -> Agni::Module
        {
            Agni::Module m;
            m.m_Name = "share_qual";
            Agni::Type t;
            t.m_Form = Agni::Type::Form::Interface;
            t.m_Name = "Reader";
            t.m_ShareQualified = shareQualified;
            Agni::TypeAlias alias;
            alias.m_Name = "SharedReader";
            alias.m_Target = std::move(t);
            m.m_Aliases.push_back(std::move(alias));
            return m;
        };

        const Agni::Module k_Plain = k_MakeShareMod(false);
        const Agni::Module k_Shared = k_MakeShareMod(true);
        if (!RoundtripCheck(k_Plain, "CR-330 plain") || !RoundtripCheck(k_Shared, "CR-330 shared") ||
            !RequireNotEquiv(k_Plain, k_Shared, "CR-330 m_ShareQualified"))
        {
            return false;
        }
    }

    // CR-331: interface parent declarations (count, target/type arg, order, span).
    {
        const auto k_MakeParent = [](const char* name, const char* argName, Agni::Span span)
        {
            Agni::Interface::ParentInterface p;
            p.m_Type.m_Form = Agni::Type::Form::Named;
            p.m_Type.m_Name = name;
            if (argName != nullptr)
            {
                auto args = std::make_shared<Agni::TypeArguments>();
                Agni::TypeArgument a;
                a.m_Type = Agni::Type{argName};
                a.m_Span = span;
                args->push_back(std::move(a));
                p.m_Type.m_Args = std::move(args);
            }
            p.m_Span = span;
            return p;
        };
        const auto k_MakeIfaceMod = [&](std::vector<Agni::Interface::ParentInterface> parents) -> Agni::Module
        {
            Agni::Module m;
            m.m_Name = "iface_parents";
            Agni::Interface iface;
            iface.m_Name = "Child";
            iface.m_ModuleName = "iface_parents";
            iface.m_Parents = std::move(parents);
            m.m_Interfaces.push_back(std::move(iface));
            return m;
        };

        const Agni::Module k_Base =
            k_MakeIfaceMod({k_MakeParent("Alpha", "i32", {18, 28}), k_MakeParent("Beta", nullptr, {30, 34})});
        const Agni::Module k_Removed = k_MakeIfaceMod({k_MakeParent("Alpha", "i32", {18, 28})});
        const Agni::Module k_Replaced =
            k_MakeIfaceMod({k_MakeParent("Gamma", "i32", {18, 28}), k_MakeParent("Beta", nullptr, {30, 34})});
        const Agni::Module k_DiffArg =
            k_MakeIfaceMod({k_MakeParent("Alpha", "u64", {18, 28}), k_MakeParent("Beta", nullptr, {30, 34})});
        const Agni::Module k_Reordered =
            k_MakeIfaceMod({k_MakeParent("Beta", nullptr, {30, 34}), k_MakeParent("Alpha", "i32", {18, 28})});
        const Agni::Module k_DiffSpan =
            k_MakeIfaceMod({k_MakeParent("Alpha", "i32", {19, 29}), k_MakeParent("Beta", nullptr, {30, 34})});
        if (!RoundtripCheck(k_Base, "CR-331 base") || !RequireNotEquiv(k_Base, k_Removed, "CR-331 removed parent") ||
            !RequireNotEquiv(k_Base, k_Replaced, "CR-331 replaced parent") ||
            !RequireNotEquiv(k_Base, k_DiffArg, "CR-331 parent type arg") ||
            !RequireNotEquiv(k_Base, k_Reordered, "CR-331 reordered parents") ||
            !RequireNotEquiv(k_Base, k_DiffSpan, "CR-331 parent span"))
        {
            return false;
        }
    }

    // CR-332: vector contents (m_StdOnly, m_PkgOnly, m_ExplicitOwnerArgs) with fixed counts.
    {
        const auto k_MakeModMeta = [](std::string stdName, Agni::Span stdSpan, std::string pkgName, Agni::Span pkgSpan,
                                      std::string owner, std::string suggestion, Agni::Span eoSpan,
                                      std::string respell) -> Agni::Module
        {
            Agni::Module m;
            m.m_Name = "mod_meta";
            m.m_StdOnly.emplace_back(std::move(stdName), stdSpan);
            m.m_PkgOnly.emplace_back(std::move(pkgName), pkgSpan);
            Agni::Module::ExplicitOwnerArgs eo;
            eo.m_Owner = std::move(owner);
            eo.m_Suggestion = std::move(suggestion);
            eo.m_Span = eoSpan;
            eo.m_Respell.push_back(std::move(respell));
            m.m_ExplicitOwnerArgs.push_back(std::move(eo));
            return m;
        };

        const Agni::Module k_Base =
            k_MakeModMeta("s_item", {1, 5}, "p_item", {6, 10}, "Holder", "fn Holder.m", {11, 14}, "T");
        if (!RoundtripCheck(k_Base, "CR-332 base") ||
            !RequireNotEquiv(
                k_Base, k_MakeModMeta("s_other", {1, 5}, "p_item", {6, 10}, "Holder", "fn Holder.m", {11, 14}, "T"),
                "CR-332 std_only name") ||
            !RequireNotEquiv(k_Base,
                             k_MakeModMeta("s_item", {2, 5}, "p_item", {6, 10}, "Holder", "fn Holder.m", {11, 14}, "T"),
                             "CR-332 std_only span") ||
            !RequireNotEquiv(
                k_Base, k_MakeModMeta("s_item", {1, 5}, "p_other", {6, 10}, "Holder", "fn Holder.m", {11, 14}, "T"),
                "CR-332 pkg_only name") ||
            !RequireNotEquiv(k_Base,
                             k_MakeModMeta("s_item", {1, 5}, "p_item", {7, 10}, "Holder", "fn Holder.m", {11, 14}, "T"),
                             "CR-332 pkg_only span") ||
            !RequireNotEquiv(k_Base,
                             k_MakeModMeta("s_item", {1, 5}, "p_item", {6, 10}, "Other", "fn Holder.m", {11, 14}, "T"),
                             "CR-332 explicit owner") ||
            !RequireNotEquiv(k_Base,
                             k_MakeModMeta("s_item", {1, 5}, "p_item", {6, 10}, "Holder", "fn Other.m", {11, 14}, "T"),
                             "CR-332 explicit suggestion") ||
            !RequireNotEquiv(k_Base,
                             k_MakeModMeta("s_item", {1, 5}, "p_item", {6, 10}, "Holder", "fn Holder.m", {12, 15}, "T"),
                             "CR-332 explicit span") ||
            !RequireNotEquiv(k_Base,
                             k_MakeModMeta("s_item", {1, 5}, "p_item", {6, 10}, "Holder", "fn Holder.m", {11, 14}, "U"),
                             "CR-332 explicit respell"))
        {
            return false;
        }
    }

    // CR-333: expression m_UpdateBase, m_UpdateBaseSpan, and m_OwnerTypeArgs.
    {
        const auto k_MakeExprMod = [](const char* baseName, Agni::Span baseSpan,
                                      const char* ownerArgName) -> Agni::Module
        {
            Agni::Module m;
            m.m_Name = "expr_extra";
            Agni::EnsureArena(m);
            const Agni::AstArenaScope k_Scope(m.m_Arena.get());
            auto init = Agni::MakeExpr<Agni::Expr>();
            init->m_Kind = Agni::Expr::Kind::Initializer;
            init->m_Type = Agni::Type{"Settings"};
            auto base = Agni::MakeExpr<Agni::Expr>();
            base->m_Kind = Agni::Expr::Kind::Name;
            base->m_Text = baseName;
            base->m_Span = baseSpan;
            init->m_UpdateBase = std::move(base);
            init->m_UpdateBaseSpan = baseSpan;
            auto ownerArgs = std::make_shared<Agni::TypeArguments>();
            Agni::TypeArgument oa;
            oa.m_Type = Agni::Type{ownerArgName};
            oa.m_Span = {1, 4};
            ownerArgs->push_back(std::move(oa));
            init->m_OwnerTypeArgs = std::move(ownerArgs);
            Agni::Constant c;
            c.m_Name = "CFG";
            c.m_Expr = std::move(init);
            m.m_Constants.push_back(std::move(c));
            return m;
        };

        const Agni::Module k_Base = k_MakeExprMod("base_a", {10, 16}, "User");
        const Agni::Module k_DiffBase = k_MakeExprMod("base_b", {10, 16}, "User");
        const Agni::Module k_DiffBaseSpan = k_MakeExprMod("base_a", {11, 17}, "User");
        const Agni::Module k_DiffOwnerArg = k_MakeExprMod("base_a", {10, 16}, "Admin");
        if (!RoundtripCheck(k_Base, "CR-333 base") || !RequireNotEquiv(k_Base, k_DiffBase, "CR-333 update base expr") ||
            !RequireNotEquiv(k_Base, k_DiffBaseSpan, "CR-333 update base span") ||
            !RequireNotEquiv(k_Base, k_DiffOwnerArg, "CR-333 owner type arg"))
        {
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

    const EnvOverrideGuard k_ClearAstFault("AGNI_DAEMON_AST_FAULT");
    const ServerProcessGuard k_Server(true);
    if (Agni::DaemonAstFaultInjectionActive())
    {
        std::cerr << "FAIL: ambient AST fault injection remained active after clear\n";
        Fs::remove_all(k_Work, ec);
        return false;
    }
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
    if (!Agni::DaemonLookupModuleAst(modPath, 1U << 20U, hit) || !hit.m_SourceHit || !hit.m_AstHit || !hit.m_AstBytes)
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
    auto& mid = badBlob[badBlob.size() / 2];
    mid = static_cast<char>(static_cast<unsigned char>(mid) ^ 0x55U);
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
        std::ofstream f(modPath, std::ios::binary);
        f << k_V2;
    }
    Agni::ModuleAstLookup miss;
    if (Agni::DaemonLookupModuleAst(modPath, 1U << 20U, miss) || miss.m_AstHit || miss.m_AstBytes)
    {
        std::cerr << "FAIL: mutated file still hit stale AST cache\n";
        Fs::remove_all(k_Work, ec);
        return false;
    }

    Fs::remove_all(k_Work, ec);
    return true;
}

} // namespace

auto main() -> int
{
    if (!TestRoundtripCorpus())
    {
        return 1;
    }
    if (!TestRejectMalformedAndBounds())
    {
        return 1;
    }
    if (!TestEquivalenceMutations())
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
