#ifndef AGNI_SRC_CACHE_SNAPSHOT_SYNTAX_WRITER_INTERNAL_HPP_
#define AGNI_SRC_CACHE_SNAPSHOT_SYNTAX_WRITER_INTERNAL_HPP_

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "base/StringHash.hpp"
#include "cache/snapshot/SyntaxCodec.hpp"
#include "model/Annotation.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/GenericParam.hpp"
#include "model/Module.hpp"
#include "model/Type.hpp"
#include "model/WideConstant.hpp"
#include "source/Span.hpp"

namespace Agni::SyntaxCodecInternal
{

inline void AppendU32Le(std::string& out, uint32_t v)
{
    out.push_back(static_cast<char>(v & 0xFFu));
    out.push_back(static_cast<char>((v >> 8u) & 0xFFu));
    out.push_back(static_cast<char>((v >> 16u) & 0xFFu));
    out.push_back(static_cast<char>((v >> 24u) & 0xFFu));
}

inline void AppendU64Le(std::string& out, uint64_t v)
{
    for (unsigned i = 0; i < 8; ++i)
    {
        out.push_back(static_cast<char>((v >> (8u * i)) & 0xFFu));
    }
}

class CodecWriter
{
public:
    std::string m_Buf;
    std::vector<std::string> m_Strings;
    StringUnorderedMap<uint32_t> m_StrIndex;
    std::unordered_map<const Expr*, uint32_t> m_ExprIds;
    std::unordered_map<const Stmt*, uint32_t> m_StmtIds;
    std::unordered_map<const MatchArm*, uint32_t> m_ArmIds;
    uint32_t m_NextExprId = 0;
    uint32_t m_NextStmtId = 0;
    uint32_t m_NextArmId = 0;
    uint64_t m_NodeCount = 0;
    size_t m_Depth = 0;
    bool m_Failed = false;

    void Fail() noexcept
    {
        m_Failed = true;
    }

    auto CountNode() noexcept -> bool
    {
        if (m_Failed || m_NodeCount >= k_AstCodecMaxNodes)
        {
            m_Failed = true;
            return false;
        }
        ++m_NodeCount;
        return true;
    }

    auto RegisterExpr(const Expr* e) -> uint32_t
    {
        const uint32_t k_Id = m_NextExprId++;
        m_ExprIds.emplace(e, k_Id);
        return k_Id;
    }

    auto RegisterStmt(const Stmt* s) -> uint32_t
    {
        const uint32_t k_Id = m_NextStmtId++;
        m_StmtIds.emplace(s, k_Id);
        return k_Id;
    }

    auto RegisterArm(const MatchArm* arm) -> uint32_t
    {
        const uint32_t k_Id = m_NextArmId++;
        m_ArmIds.emplace(arm, k_Id);
        return k_Id;
    }

    auto Intern(std::string_view s) -> uint32_t
    {
        if (m_Failed || s.size() > k_AstCodecMaxStringBytes)
        {
            m_Failed = true;
            return 0;
        }
        if (const auto k_It = m_StrIndex.find(s); k_It != m_StrIndex.end())
        {
            return k_It->second;
        }
        if (m_Strings.size() >= k_AstCodecMaxStrings)
        {
            m_Failed = true;
            return 0;
        }
        const auto k_Id = static_cast<uint32_t>(m_Strings.size());
        m_Strings.emplace_back(s);
        m_StrIndex.emplace(m_Strings.back(), k_Id);
        return k_Id;
    }

    void CheckBufLimit() noexcept
    {
        if (!m_Failed && m_Buf.size() > k_AstCodecMaxBytes)
        {
            m_Failed = true;
        }
    }

    void WriteU8(uint8_t v)
    {
        if (m_Failed)
        {
            return;
        }
        m_Buf.push_back(static_cast<char>(v));
        CheckBufLimit();
    }

    void WriteBool(bool v)
    {
        WriteU8(v ? 1u : 0u);
    }

    void WriteU16(uint16_t v)
    {
        if (m_Failed)
        {
            return;
        }
        m_Buf.push_back(static_cast<char>(v & 0xFFu));
        m_Buf.push_back(static_cast<char>((v >> 8u) & 0xFFu));
        CheckBufLimit();
    }

    void WriteU32(uint32_t v)
    {
        if (m_Failed)
        {
            return;
        }
        AppendU32Le(m_Buf, v);
        CheckBufLimit();
    }

    void WriteU64(uint64_t v)
    {
        if (m_Failed)
        {
            return;
        }
        AppendU64Le(m_Buf, v);
        CheckBufLimit();
    }

    void WriteVarUint(uint64_t v)
    {
        if (m_Failed)
        {
            return;
        }
        while (v >= 0x80u)
        {
            m_Buf.push_back(static_cast<char>((v & 0x7Fu) | 0x80u));
            v >>= 7u;
        }
        m_Buf.push_back(static_cast<char>(v));
        CheckBufLimit();
    }

    void WriteVarInt(int64_t v)
    {
        const uint64_t k_Uv = static_cast<uint64_t>(v);
        const uint64_t k_Zz = (k_Uv << 1u) ^ static_cast<uint64_t>(v >> 63);
        WriteVarUint(k_Zz);
    }

    void WriteF64(double v)
    {
        uint64_t bits = 0;
        std::memcpy(&bits, &v, sizeof(bits));
        WriteU64(bits);
    }

    void WriteString(std::string_view s)
    {
        WriteVarUint(Intern(s));
    }

    void WriteSpan(const Span& s)
    {
        WriteVarUint(s.m_Start);
        WriteVarUint(s.m_End);
    }

    void VecSize(size_t n)
    {
        if (n > k_AstCodecMaxVecItems)
        {
            m_Failed = true;
            return;
        }
        WriteVarUint(n);
    }

    void WriteWide(const Wide& w)
    {
        if (w >= static_cast<Wide>(INT64_MIN) && w <= static_cast<Wide>(INT64_MAX))
        {
            WriteU8(0);
            WriteVarInt(static_cast<int64_t>(w));
        }
        else
        {
            WriteU8(1);
            using UWide = unsigned _BitInt(256);
            const UWide k_Uw = static_cast<UWide>(w);
            for (unsigned k = 0; k < 4; ++k)
            {
                WriteU64(static_cast<uint64_t>(k_Uw >> (k * 64u)));
            }
        }
    }

    void WriteWideConst(const WideConstant& c)
    {
        if (!c)
        {
            WriteU8(0);
        }
        else
        {
            WriteU8(1);
            WriteWide(*c);
        }
    }

    struct DepthGuard
    {
        CodecWriter& m_W;
        bool m_Ok = false;
        explicit DepthGuard(CodecWriter& writer) noexcept : m_W(writer)
        {
            if (!m_W.m_Failed && m_W.m_Depth < k_AstCodecMaxDepth)
            {
                ++m_W.m_Depth;
                m_Ok = true;
            }
            else
            {
                m_W.m_Failed = true;
            }
        }
        ~DepthGuard()
        {
            if (m_Ok)
            {
                --m_W.m_Depth;
            }
        }
    };

    [[nodiscard]]
    auto BuildPayload() const -> std::optional<std::string>
    {
        if (m_Failed || m_Strings.size() > k_AstCodecMaxStrings)
        {
            return std::nullopt;
        }
        std::string hdr;
        const auto k_PushVaru = [&](uint64_t v)
        {
            while (v >= 0x80u)
            {
                hdr.push_back(static_cast<char>((v & 0x7Fu) | 0x80u));
                v >>= 7u;
            }
            hdr.push_back(static_cast<char>(v));
        };
        k_PushVaru(m_Strings.size());
        for (const auto& s : m_Strings)
        {
            if (s.size() > k_AstCodecMaxStringBytes)
            {
                return std::nullopt;
            }
            k_PushVaru(s.size());
            hdr.append(s);
            if (hdr.size() + m_Buf.size() > k_AstCodecMaxBytes)
            {
                return std::nullopt;
            }
        }
        std::string payload;
        payload.reserve(hdr.size() + m_Buf.size());
        payload.append(hdr);
        payload.append(m_Buf);
        if (payload.size() > k_AstCodecMaxBytes)
        {
            return std::nullopt;
        }
        return payload;
    }
};

struct AstEncoder
{
    CodecWriter& m_W;

    void WriteTargetPred(const TargetPredicate& p);
    void WriteTargetPreds(const std::vector<TargetPredicate>& v);
    void WriteBuiltinAnn(const BuiltinAnnotation& a);
    void WriteBuiltinAnns(const std::vector<BuiltinAnnotation>& v);
    void WriteUserAnn(const UserAnnotation& u);
    void WriteUserAnns(const std::vector<UserAnnotation>& v);
    void WriteTypeArg(const TypeArgument& a);
    void WriteTypeArgs(const TypeArguments& args);
    void WriteType(const Type& t);
    void WriteOptType(const OptionalType& ot);
    void WriteGenericParam(const GenericParam& g);
    void WriteGenericParams(const std::vector<GenericParam>& gs);

    void WriteOptExpr(const Expr* e);
    void WriteOptStmt(const Stmt* s);
    void WriteMatchPattern(const MatchPattern& p);
    void WriteMatchArm(const MatchArm& arm);
    void WriteExpr(const Expr& e);
    void WriteStmt(const Stmt& s);

    void WriteReceiverView(const ReceiverView& rv);
    void WriteFunction(const Function& f);

    void WriteField(const Field& f);
    void WriteAssocType(const AssociatedType& at);
    void WriteModule(const Module& m);
};

} // namespace Agni::SyntaxCodecInternal

#endif // AGNI_SRC_CACHE_SNAPSHOT_SYNTAX_WRITER_INTERNAL_HPP_
