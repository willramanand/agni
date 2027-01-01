#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "cache/snapshot/SyntaxCodec.hpp"
#include "model/Annotation.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/GenericParam.hpp"
#include "model/Module.hpp"
#include "model/Type.hpp"
#include "model/TypeName.hpp"
#include "model/WideConstant.hpp"
#include "source/Span.hpp"

namespace Agni::SyntaxCodecInternal
{

inline constexpr uint64_t k_AstCodecMaxDecodedStringBytes = uint64_t{64} << 20u;

class CodecReader
{
public:
    const char* m_Ptr = nullptr;
    const char* m_End = nullptr;
    size_t m_SourceSize = SIZE_MAX;
    bool m_Failed = false;
    size_t m_Depth = 0;
    uint64_t m_NodeCount = 0;
    uint64_t m_DecodedStringBytes = 0;
    uint64_t m_MaxDecodedStringBytes = k_AstCodecMaxDecodedStringBytes;
    std::vector<std::string> m_Strings;
    std::vector<std::optional<TypeName>> m_TypeNames;
    std::vector<Expr*> m_ExprById;
    std::vector<Stmt*> m_StmtById;
    std::vector<MatchArm*> m_ArmById;

    CodecReader(const char* data, size_t size, size_t srcSize) noexcept
        : m_Ptr(data), m_End(data + size), m_SourceSize(srcSize)
    {
    }

    [[nodiscard]]
    auto Remaining() const noexcept -> size_t
    {
        return static_cast<size_t>(m_End - m_Ptr);
    }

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

    struct DepthGuard
    {
        CodecReader& m_R;
        bool m_Ok = false;
        explicit DepthGuard(CodecReader& reader) noexcept : m_R(reader)
        {
            if (!m_R.m_Failed && m_R.m_Depth < k_AstCodecMaxDepth)
            {
                ++m_R.m_Depth;
                m_Ok = true;
            }
            else
            {
                m_R.m_Failed = true;
            }
        }
        ~DepthGuard()
        {
            if (m_Ok)
            {
                --m_R.m_Depth;
            }
        }
    };

    auto ReadU8() noexcept -> uint8_t
    {
        if (m_Failed || Remaining() < 1)
        {
            m_Failed = true;
            return 0;
        }
        return static_cast<uint8_t>(*m_Ptr++);
    }

    auto ReadBool() noexcept -> bool
    {
        const uint8_t k_V = ReadU8();
        if (k_V > 1)
        {
            m_Failed = true;
            return false;
        }
        return k_V == 1;
    }

    auto ReadU16() noexcept -> uint16_t
    {
        if (m_Failed || Remaining() < 2)
        {
            m_Failed = true;
            return 0;
        }
        const uint16_t k_V = static_cast<uint16_t>(static_cast<uint32_t>(static_cast<uint8_t>(m_Ptr[0])) |
                                                   (static_cast<uint32_t>(static_cast<uint8_t>(m_Ptr[1])) << 8u));
        m_Ptr += 2;
        return k_V;
    }

    auto ReadU32() noexcept -> uint32_t
    {
        if (m_Failed || Remaining() < 4)
        {
            m_Failed = true;
            return 0;
        }
        const uint32_t k_V = static_cast<uint32_t>(static_cast<uint8_t>(m_Ptr[0])) |
                             (static_cast<uint32_t>(static_cast<uint8_t>(m_Ptr[1])) << 8u) |
                             (static_cast<uint32_t>(static_cast<uint8_t>(m_Ptr[2])) << 16u) |
                             (static_cast<uint32_t>(static_cast<uint8_t>(m_Ptr[3])) << 24u);
        m_Ptr += 4;
        return k_V;
    }

    auto ReadU64() noexcept -> uint64_t
    {
        if (m_Failed || Remaining() < 8)
        {
            m_Failed = true;
            return 0;
        }
        uint64_t v = 0;
        for (unsigned i = 0; i < 8; ++i)
        {
            v |= static_cast<uint64_t>(static_cast<uint8_t>(m_Ptr[i])) << (8u * i);
        }
        m_Ptr += 8;
        return v;
    }

    auto ReadVarUint() noexcept -> uint64_t
    {
        uint64_t result = 0;
        unsigned shift = 0;
        while (true)
        {
            if (m_Failed || Remaining() < 1 || shift >= 64)
            {
                m_Failed = true;
                return 0;
            }
            const uint8_t k_Byte = static_cast<uint8_t>(*m_Ptr++);
            if (shift == 63 && k_Byte > 1)
            {
                m_Failed = true;
                return 0;
            }
            result |= static_cast<uint64_t>(k_Byte & 0x7Fu) << shift;
            if ((k_Byte & 0x80u) == 0)
            {
                return result;
            }
            shift += 7;
        }
    }

    auto ReadVarInt() noexcept -> int64_t
    {
        const uint64_t k_Zz = ReadVarUint();
        return static_cast<int64_t>((k_Zz >> 1u) ^ (~(k_Zz & 1u) + 1u));
    }

    auto ReadF64() noexcept -> double
    {
        const uint64_t k_Bits = ReadU64();
        double v = 0.0;
        std::memcpy(&v, &k_Bits, sizeof(v));
        return v;
    }

    auto Count(size_t maxItems, size_t minBytesPerItem = 1) noexcept -> size_t
    {
        const uint64_t k_N = ReadVarUint();
        if (m_Failed || k_N > maxItems || (minBytesPerItem > 0 && k_N > Remaining() / minBytesPerItem))
        {
            m_Failed = true;
            return 0;
        }
        return static_cast<size_t>(k_N);
    }

    auto ReadStringTable() -> bool
    {
        const size_t k_N = Count(k_AstCodecMaxStrings, 1);
        if (m_Failed)
        {
            return false;
        }
        m_Strings.resize(k_N);
        m_TypeNames.resize(k_N);
        for (size_t i = 0; i < k_N; ++i)
        {
            const size_t k_Slen = Count(k_AstCodecMaxStringBytes, 1);
            if (m_Failed)
            {
                return false;
            }
            m_Strings[i].assign(m_Ptr, k_Slen);
            m_Ptr += k_Slen;
        }
        return !m_Failed;
    }

    auto ReadString() -> std::string
    {
        const uint64_t k_Idx = ReadVarUint();
        if (m_Failed || k_Idx >= m_Strings.size())
        {
            m_Failed = true;
            return {};
        }
        const auto& str = m_Strings[static_cast<size_t>(k_Idx)];
        if (str.size() > m_MaxDecodedStringBytes || m_DecodedStringBytes > m_MaxDecodedStringBytes - str.size())
        {
            m_Failed = true;
            return {};
        }
        m_DecodedStringBytes += str.size();
        return str;
    }

    auto ReadTypeName() -> TypeName
    {
        const uint64_t k_Idx = ReadVarUint();
        if (m_Failed || k_Idx >= m_Strings.size())
        {
            m_Failed = true;
            return TypeName::VoidName();
        }
        auto& slot = m_TypeNames[static_cast<size_t>(k_Idx)];
        if (!slot)
        {
            slot = TypeName(m_Strings[static_cast<size_t>(k_Idx)]);
        }
        return *slot;
    }

    auto ReadSpan() noexcept -> Span
    {
        Span s;
        const uint64_t k_St = ReadVarUint();
        const uint64_t k_En = ReadVarUint();
        if (m_Failed || k_St > k_En || k_En > m_SourceSize)
        {
            m_Failed = true;
            return {};
        }
        s.m_Start = static_cast<size_t>(k_St);
        s.m_End = static_cast<size_t>(k_En);
        return s;
    }

    auto ReadWide() noexcept -> Wide
    {
        const uint8_t k_Tag = ReadU8();
        if (m_Failed)
        {
            return 0;
        }
        if (k_Tag == 0)
        {
            return static_cast<Wide>(ReadVarInt());
        }
        if (k_Tag == 1)
        {
            using UWide = Agni::UnsignedWide;
            UWide uw = 0;
            for (unsigned k = 0; k < 4; ++k)
            {
                uw |= static_cast<UWide>(ReadU64()) << (k * 64u);
            }
            return static_cast<Wide>(uw);
        }
        m_Failed = true;
        return 0;
    }

    auto ReadWideConst() -> WideConstant
    {
        const uint8_t k_Present = ReadU8();
        if (m_Failed)
        {
            return {};
        }
        if (k_Present == 0)
        {
            return {};
        }
        if (k_Present == 1)
        {
            return WideConstant(ReadWide());
        }
        m_Failed = true;
        return {};
    }
};

struct AstDecoder
{
    CodecReader& m_R;

    void ReadTargetPred(TargetPredicate& p);
    void ReadTargetPreds(std::vector<TargetPredicate>& out);
    void ReadBuiltinAnn(BuiltinAnnotation& a);
    void ReadBuiltinAnns(std::vector<BuiltinAnnotation>& out);
    auto ReadSharedExpr() -> std::shared_ptr<Expr>;
    void ReadUserAnn(UserAnnotation& u);
    void ReadUserAnns(std::vector<UserAnnotation>& out);
    auto ReadTypeArgs() -> std::shared_ptr<const TypeArguments>;
    void ReadType(Type& t);
    void ReadOptType(OptionalType& ot);
    void ReadGenericParam(GenericParam& g);
    void ReadGenericParams(std::vector<GenericParam>& out);

    auto ReadOptExpr() -> AstPtr<Expr>;
    auto ReadOptStmt() -> AstPtr<Stmt>;
    void ReadMatchPattern(MatchPattern& p);
    void ReadMatchArm(MatchArm& arm);
    void ReadExpr(Expr& e);
    void ReadStmt(Stmt& s);

    void ReadReceiverView(ReceiverView& rv);
    void ReadFunction(Function& f);

    void ReadField(Field& f);
    void ReadAssocType(AssociatedType& at);
    void ReadModule(Module& m);
};

} // namespace Agni::SyntaxCodecInternal
