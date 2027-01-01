#pragma once

// Text positions (compiler spans are UTF-8 bytes; LSP positions use the
// negotiated encoding), paths and URIs.
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <iterator>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

#include "protocol/Json.hpp"
#include "source/Span.hpp"

namespace Agni::Lsp
{
namespace Fs = std::filesystem;
auto SequenceLength(unsigned char lead) -> size_t;
class LineIndex
{
    static constexpr size_t k_CheckpointStride = 256;
    struct Checkpoint
    {
        size_t m_Byte = 0;
        size_t m_Utf16 = 0;
    };
    struct Cursor
    {
        size_t m_Line = 0;
        size_t m_Byte = 0;
        size_t m_Units = 0;
        bool m_Utf8 = false;
        bool m_Valid = false;
    };
    const std::string& m_Text;
    std::vector<size_t> m_Starts{0};
    mutable std::unordered_map<size_t, std::vector<Checkpoint>> m_Checkpoints;
    mutable Cursor m_Cursor;

    auto EnsureCheckpoints(size_t line, size_t lineStart, size_t lineEnd) const -> const std::vector<Checkpoint>&
    {
        const auto k_Found = m_Checkpoints.find(line);
        if (k_Found != m_Checkpoints.end())
        {
            return k_Found->second;
        }
        std::vector<Checkpoint> points;
        points.reserve((lineEnd - lineStart) / k_CheckpointStride + 1);
        size_t at = lineStart;
        size_t utf16 = 0;
        size_t nextMark = lineStart;
        while (at < lineEnd)
        {
            if (at >= nextMark)
            {
                points.push_back({at, utf16});
                nextMark = at + k_CheckpointStride;
            }
            const auto k_Width = SequenceLength(static_cast<unsigned char>(m_Text[at]));
            utf16 += k_Width == 4 ? 2 : 1;
            at += k_Width;
        }
        return m_Checkpoints.emplace(line, std::move(points)).first->second;
    }

public:
    explicit LineIndex(const std::string& source) : m_Text(source)
    {
        for (size_t i = 0; i < m_Text.size(); ++i)
        {
            if (m_Text[i] == '\r')
            {
                if (i + 1 < m_Text.size() && m_Text[i + 1] == '\n')
                {
                    ++i;
                }
                m_Starts.push_back(i + 1);
            }
            else if (m_Text[i] == '\n')
            {
                m_Starts.push_back(i + 1);
            }
        }
    }
    [[nodiscard]]
    auto LineOf(size_t byte) const -> size_t
    {
        return static_cast<size_t>(std::upper_bound(m_Starts.begin(), m_Starts.end(), byte) - m_Starts.begin() - 1);
    }
    [[nodiscard]]
    auto LineStart(size_t line) const -> size_t
    {
        return m_Starts[line];
    }
    [[nodiscard]]
    auto ContentEnd(size_t line) const -> size_t
    {
        auto end = line + 1 < m_Starts.size() ? m_Starts[line + 1] : m_Text.size();
        if (end > m_Starts[line] && m_Text[end - 1] == '\n')
        {
            --end;
        }
        if (end > m_Starts[line] && m_Text[end - 1] == '\r')
        {
            --end;
        }
        return end;
    }
    [[nodiscard]]
    auto Position(size_t byte, bool utf8) const -> Agni::Protocol::Json
    {
        byte = std::min(byte, m_Text.size());
        const auto k_Line =
            static_cast<size_t>(std::upper_bound(m_Starts.begin(), m_Starts.end(), byte) - m_Starts.begin() - 1);
        const auto k_Start = m_Starts[k_Line];
        const auto k_LineEnd = ContentEnd(k_Line);
        const auto k_End = std::min(byte, k_LineEnd);
        size_t at = k_Start;
        size_t units = 0;
        if (m_Cursor.m_Valid && m_Cursor.m_Line == k_Line && m_Cursor.m_Utf8 == utf8 && m_Cursor.m_Byte <= k_End &&
            k_End - m_Cursor.m_Byte <= k_CheckpointStride)
        {
            at = m_Cursor.m_Byte;
            units = m_Cursor.m_Units;
        }
        else if (k_End - k_Start > k_CheckpointStride)
        {
            const auto& points = EnsureCheckpoints(k_Line, k_Start, k_LineEnd);
            const auto k_It = std::upper_bound(points.begin(), points.end(), k_End,
                                               [](size_t value, const Checkpoint& cp)
                                               {
                                                   return value < cp.m_Byte;
                                               });
            if (k_It != points.begin())
            {
                const auto& cp = *std::prev(k_It);
                at = cp.m_Byte;
                units = utf8 ? (cp.m_Byte - k_Start) : cp.m_Utf16;
            }
        }
        while (at < k_End)
        {
            const auto k_Width = SequenceLength(static_cast<unsigned char>(m_Text[at]));
            units += utf8 ? k_Width : (k_Width == 4 ? 2 : 1);
            at += k_Width;
        }
        m_Cursor = {k_Line, at, units, utf8, true};
        return Agni::Protocol::Json::Object()
            .Set("line", Agni::Protocol::Json::Number(static_cast<int64_t>(k_Line)))
            .Set("character", Agni::Protocol::Json::Number(static_cast<int64_t>(units)));
    }
    [[nodiscard]]
    auto Range(Span span, bool utf8) const -> Agni::Protocol::Json
    {
        return Agni::Protocol::Json::Object()
            .Set("start", Position(span.m_Start, utf8))
            .Set("end", Position(std::max(span.m_Start, span.m_End), utf8));
    }
    // Clamps past-the-end lines/characters and rounds positions inside a scalar
    // down.
    [[nodiscard]]
    auto Offset(int64_t line, int64_t character, bool utf8) const -> size_t
    {
        if (line < 0)
        {
            return 0;
        }
        if (static_cast<uint64_t>(line) >= m_Starts.size())
        {
            return m_Text.size();
        }
        const auto k_Row = static_cast<size_t>(line);
        const auto k_Start = m_Starts[k_Row];
        if (character <= 0)
        {
            return k_Start;
        }
        const auto k_End = ContentEnd(k_Row);
        auto at = k_Start;
        int64_t units = 0;
        if (k_End - k_Start > k_CheckpointStride)
        {
            const auto& points = EnsureCheckpoints(k_Row, k_Start, k_End);
            const auto k_Target = static_cast<uint64_t>(character);
            const auto k_It = std::upper_bound(points.begin(), points.end(), k_Target,
                                               [&](uint64_t value, const Checkpoint& cp)
                                               {
                                                   const auto k_CpUnits = utf8 ? (cp.m_Byte - k_Start) : cp.m_Utf16;
                                                   return value < static_cast<uint64_t>(k_CpUnits);
                                               });
            if (k_It != points.begin())
            {
                const auto& cp = *std::prev(k_It);
                at = cp.m_Byte;
                units = static_cast<int64_t>(utf8 ? (cp.m_Byte - k_Start) : cp.m_Utf16);
            }
        }
        while (at < k_End)
        {
            const auto k_Width = SequenceLength(static_cast<unsigned char>(m_Text[at]));
            const int64_t k_Step = utf8 ? static_cast<int64_t>(k_Width) : (k_Width == 4 ? 2 : 1);
            if (units + k_Step > character)
            {
                break;
            }
            units += k_Step;
            at += k_Width;
        }
        return at;
    }
    auto Offset(const Agni::Protocol::Json* position, bool utf8) const -> std::optional<size_t>
    {
        if (!position || !position->IsObject())
        {
            return {};
        }
        const auto k_Line = position->IntegerAt("line");
        const auto k_Character = position->IntegerAt("character");
        if (!k_Line || !k_Character)
        {
            return {};
        }
        return Offset(*k_Line, *k_Character, utf8);
    }
};
auto LowerAscii(std::string text) -> std::string;
auto FromU8(const std::u8string& text) -> std::string;
// Converts `path` to its narrow native string without throwing (Windows code
// page failures return an error message).
auto TryPathString(const Fs::path& path) -> std::expected<std::string, std::string>;
// Display name for syntax-only work (symbols, formatting); never used to locate
// files.
auto DisplayPath(const Fs::path& path) -> std::string;
auto PathKey(const Fs::path& path) -> std::string;
auto UriPath(const std::string& uri) -> std::optional<Fs::path>;
auto PathUri(const Fs::path& path) -> std::string;
} // namespace Agni::Lsp
