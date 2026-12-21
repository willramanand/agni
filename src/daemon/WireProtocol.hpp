#pragma once

#include "daemon.hpp"

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace Agni::DaemonInternal
{

// --- Little-endian binary serialization helpers ---

void AppendU8(std::string& out, uint8_t v);
void AppendU32(std::string& out, uint32_t v);
void AppendI32(std::string& out, int32_t v);
void AppendU64(std::string& out, uint64_t v);
auto AppendStr(std::string& out, std::string_view s, size_t maxTotal) -> bool;

class WireReader
{
public:
    explicit WireReader(std::string_view data) : m_Data(data)
    {
    }

    [[nodiscard]]
    auto Remaining() const noexcept -> size_t
    {
        return m_Data.size() - m_Pos;
    }

    auto ReadU8(uint8_t& out) -> bool
    {
        if (Remaining() < 1)
        {
            return false;
        }
        out = static_cast<uint8_t>(m_Data[m_Pos++]);
        return true;
    }

    auto ReadBool(bool& out) -> bool
    {
        uint8_t v = 0;
        if (!ReadU8(v) || v > 1)
        {
            return false;
        }
        out = v != 0;
        return true;
    }

    auto ReadU32(uint32_t& out) -> bool
    {
        if (Remaining() < 4)
        {
            return false;
        }
        const auto k_B0 = static_cast<uint32_t>(static_cast<uint8_t>(m_Data[m_Pos]));
        const auto k_B1 = static_cast<uint32_t>(static_cast<uint8_t>(m_Data[m_Pos + 1]));
        const auto k_B2 = static_cast<uint32_t>(static_cast<uint8_t>(m_Data[m_Pos + 2]));
        const auto k_B3 = static_cast<uint32_t>(static_cast<uint8_t>(m_Data[m_Pos + 3]));
        out = k_B0 | (k_B1 << 8U) | (k_B2 << 16U) | (k_B3 << 24U);
        m_Pos += 4;
        return true;
    }

    auto ReadI32(int32_t& out) -> bool
    {
        uint32_t u = 0;
        if (!ReadU32(u))
        {
            return false;
        }
        out = static_cast<int32_t>(u);
        return true;
    }

    auto ReadU64(uint64_t& out) -> bool
    {
        if (Remaining() < 8)
        {
            return false;
        }
        uint64_t v = 0;
        for (unsigned i = 0; i < 8; ++i)
        {
            v |= static_cast<uint64_t>(static_cast<uint8_t>(m_Data[m_Pos + i])) << (i * 8U);
        }
        out = v;
        m_Pos += 8;
        return true;
    }

    auto ReadStr(std::string& out) -> bool
    {
        uint32_t len = 0;
        if (!ReadU32(len) || len > Remaining())
        {
            return false;
        }
        out.assign(m_Data.data() + m_Pos, len);
        m_Pos += len;
        return true;
    }

    [[nodiscard]]
    auto AtEnd() const noexcept -> bool
    {
        return m_Pos == m_Data.size();
    }

private:
    std::string_view m_Data;
    size_t m_Pos = 0;
};

auto ValidMsgType(uint32_t raw) -> bool;
auto AsciiIequals(std::string_view a, std::string_view b) -> bool;
auto AsciiIstartsWith(std::string_view s, std::string_view prefix) -> bool;

} // namespace Agni::DaemonInternal
