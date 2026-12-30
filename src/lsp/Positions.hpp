#pragma once

// Text positions (compiler spans are UTF-8 bytes; LSP positions use the
// negotiated encoding), paths and URIs.
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

#include "protocol/Json.hpp"
#include "source/Span.hpp"

namespace Agni::Lsp
{
namespace Fs = std::filesystem;
auto SequenceLength(unsigned char lead) -> size_t;
class LineIndex
{
    const std::string& m_Text;
    std::vector<size_t> m_Starts{0};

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
        const auto k_End = std::min(byte, ContentEnd(k_Line));
        size_t units = 0;
        for (size_t at = m_Starts[k_Line]; at < k_End;)
        {
            const auto k_Width = SequenceLength(static_cast<unsigned char>(m_Text[at]));
            units += utf8 ? k_Width : (k_Width == 4 ? 2 : 1);
            at += k_Width;
        }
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
        auto at = m_Starts[k_Row];
        const auto k_End = ContentEnd(k_Row);
        int64_t units = 0;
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
