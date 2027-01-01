// Transport: stdin framing (reader thread) and stdout / stderr output.
#include "lsp/Transport.hpp"

#ifdef _WIN32
#include <io.h> // IWYU pragma: keep
#else
#include <unistd.h>
#endif

#include <array>
#include <charconv>
#include <cstddef>
#include <cstdio>
#include <optional>
#include <string>
#include <system_error>
#include <utility>
#include <variant>
#include <vector>

#include "lsp/Bounds.hpp"
#include "lsp/Positions.hpp"
#include "protocol/Json.hpp"
#include "support/ToolName.hpp"

namespace Agni::Lsp
{
using Agni::Protocol::Json;
namespace
{
auto ReadInput(char* buffer, size_t size) -> size_t
{
#ifdef _WIN32
    const int k_Count = _read(0, buffer, static_cast<unsigned>(size));
#else
    const auto k_Count = ::read(0, buffer, size);
#endif
    return k_Count > 0 ? static_cast<size_t>(k_Count) : 0;
}
auto Trim(const std::string& text) -> std::string
{
    const auto k_First = text.find_first_not_of(" \t");
    if (k_First == std::string::npos)
    {
        return {};
    }
    return text.substr(k_First, text.find_last_not_of(" \t") - k_First + 1);
}
// Returns the body length declared by one header section, or an error message.
auto ContentLength(const std::string& headers) -> std::variant<size_t, std::string>
{
    std::optional<size_t> length;
    size_t start = 0;
    while (start < headers.size())
    {
        auto end = headers.find("\r\n", start);
        if (end == std::string::npos)
        {
            end = headers.size();
        }
        const auto k_Line = headers.substr(start, end - start);
        start = end + 2;
        const auto k_Colon = k_Line.find(':');
        if (k_Colon == std::string::npos || k_Colon == 0)
        {
            return std::string("malformed header line");
        }
        const auto k_Name = LowerAscii(Trim(k_Line.substr(0, k_Colon)));
        const auto k_Value = Trim(k_Line.substr(k_Colon + 1));
        if (k_Name != "content-length")
        {
            continue;
        }
        if (length)
        {
            return std::string("duplicate Content-Length header");
        }
        if (k_Value.empty() || k_Value.size() > 12 || k_Value.find_first_not_of("0123456789") != std::string::npos)
        {
            return std::string("invalid Content-Length value");
        }
        unsigned long long parsed = 0;
        const auto [k_EndPtr, k_Ec] = std::from_chars(k_Value.data(), k_Value.data() + k_Value.size(), parsed);
        if (k_Ec != std::errc{} || k_EndPtr != k_Value.data() + k_Value.size())
        {
            return std::string("invalid Content-Length value");
        }
        if (parsed > k_MaxMessageBytes)
        {
            return "Content-Length " + k_Value + " exceeds the 16 MiB message limit";
        }
        length = static_cast<size_t>(parsed);
    }
    if (!length)
    {
        return std::string("missing Content-Length header");
    }
    return *length;
}
} // namespace
// What a frame counts against max_queued_bytes: its body plus a fixed
// per-message share, so a flood of empty frames is bounded too.
auto FrameCost(const Frame& frame) -> size_t
{
    return frame.m_Body.size() + 256;
}
auto TakeFrames(std::string& buffer, std::vector<Frame>& batch) -> std::string
{
    while (true)
    {
        const auto k_HeaderEnd = buffer.find("\r\n\r\n");
        if (k_HeaderEnd == std::string::npos)
        {
            // A split "\r\n\r\n" terminator may leave up to 3 delimiter bytes at
            // the end of the buffer; count them separately from header content.
            size_t tail = 0;
            if (buffer.ends_with("\r\n\r"))
            {
                tail = 3;
            }
            else if (buffer.ends_with("\r\n"))
            {
                tail = 2;
            }
            else if (buffer.ends_with('\r'))
            {
                tail = 1;
            }
            if (buffer.size() - tail > k_MaxHeaderBytes)
            {
                return "header section exceeds 8192 bytes";
            }
            return {};
        }
        if (k_HeaderEnd > k_MaxHeaderBytes)
        {
            return "header section exceeds 8192 bytes";
        }
        const auto k_Length = ContentLength(buffer.substr(0, k_HeaderEnd));
        if (const auto* error = std::get_if<std::string>(&k_Length))
        {
            return *error;
        }
        const auto k_Total = k_HeaderEnd + 4 + std::get<size_t>(k_Length);
        if (buffer.size() < k_Total)
        {
            return {};
        }
        batch.push_back({buffer.substr(k_HeaderEnd + 4, k_Total - k_HeaderEnd - 4), false, {}});
        buffer.erase(0, k_Total);
    }
}
void ReadMessages(Inbox& inbox)
{
    std::string buffer;
    std::array<char, 65536> chunk{};
    while (true)
    {
        const auto k_Count = ReadInput(chunk.data(), chunk.size());
        if (k_Count == 0)
        {
            inbox.Push({Frame{{}, true, {}}});
            return;
        }
        buffer.append(chunk.data(), k_Count);
        std::vector<Frame> batch;
        const auto k_Fatal = TakeFrames(buffer, batch);
        if (!k_Fatal.empty())
        {
            batch.push_back({{}, false, k_Fatal});
            inbox.Push(std::move(batch));
            return;
        }
        if (!batch.empty())
        {
            inbox.Push(std::move(batch));
        }
    }
}
// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables) -- Public fuzz seam (tests/fuzz/fuzz_lsp.cpp).
TransportHooks g_TransportHooks;
void Send(const Json& message)
{
    const auto k_Body = message.Dump();
    if (g_TransportHooks.m_Output)
    {
        g_TransportHooks.m_Output(k_Body);
        return;
    }
    const auto k_Header = "Content-Length: " + std::to_string(k_Body.size()) + "\r\n\r\n";
    std::fwrite(k_Header.data(), 1, k_Header.size(), stdout);
    std::fwrite(k_Body.data(), 1, k_Body.size(), stdout);
    std::fflush(stdout);
}
void Log(const std::string& message)
{
    if (g_TransportHooks.m_Log)
    {
        g_TransportHooks.m_Log(message);
        return;
    }
    const auto k_Cli = k_ToolName;
    std::fprintf(stderr, "%.*s lsp: %s\n", static_cast<int>(k_Cli.size()), k_Cli.data(), message.c_str());
    std::fflush(stderr);
}
} // namespace Agni::Lsp
