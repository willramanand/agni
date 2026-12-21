// Transport: stdin framing (reader thread) and stdout / stderr output.
#include "lsp/Transport.hpp"

#ifdef _WIN32
#include <io.h>  // IWYU pragma: keep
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

namespace Agni::lsp {
using Agni::Protocol::Json;
namespace {
size_t ReadInput(char* buffer, size_t size) {
#ifdef _WIN32
  const int count = _read(0, buffer, static_cast<unsigned>(size));
#else
  const auto count = ::read(0, buffer, size);
#endif
  return count > 0 ? static_cast<size_t>(count) : 0;
}
std::string Trim(const std::string& text) {
  const auto first = text.find_first_not_of(" \t");
  if (first == std::string::npos) {
    return {};
  }
  return text.substr(first, text.find_last_not_of(" \t") - first + 1);
}
// Returns the body length declared by one header section, or an error message.
std::variant<size_t, std::string> ContentLength(const std::string& headers) {
  std::optional<size_t> length;
  size_t start = 0;
  while (start < headers.size()) {
    auto end = headers.find("\r\n", start);
    if (end == std::string::npos) {
      end = headers.size();
    }
    const auto line = headers.substr(start, end - start);
    start = end + 2;
    const auto colon = line.find(':');
    if (colon == std::string::npos || colon == 0) {
      return std::string("malformed header line");
    }
    const auto name = LowerAscii(Trim(line.substr(0, colon)));
    const auto value = Trim(line.substr(colon + 1));
    if (name != "content-length") {
      continue;
    }
    if (length) {
      return std::string("duplicate Content-Length header");
    }
    if (value.empty() || value.size() > 12 ||
        value.find_first_not_of("0123456789") != std::string::npos) {
      return std::string("invalid Content-Length value");
    }
    unsigned long long parsed = 0;
    const auto [end_ptr, ec] =
        std::from_chars(value.data(), value.data() + value.size(), parsed);
    if (ec != std::errc{} || end_ptr != value.data() + value.size()) {
      return std::string("invalid Content-Length value");
    }
    if (parsed > kMaxMessageBytes) {
      return "Content-Length " + value + " exceeds the 16 MiB message limit";
    }
    length = static_cast<size_t>(parsed);
  }
  if (!length) {
    return std::string("missing Content-Length header");
  }
  return *length;
}
}  // namespace
// What a frame counts against max_queued_bytes: its body plus a fixed
// per-message share, so a flood of empty frames is bounded too.
size_t FrameCost(const Frame& frame) { return frame.body.size() + 256; }
std::string TakeFrames(std::string& buffer, std::vector<Frame>& batch) {
  while (true) {
    const auto header_end = buffer.find("\r\n\r\n");
    if (header_end == std::string::npos) {
      if (buffer.size() > kMaxHeaderBytes) {
        return "header section exceeds 8192 bytes";
      }
      return {};
    }
    if (header_end > kMaxHeaderBytes) {
      return "header section exceeds 8192 bytes";
    }
    const auto length = ContentLength(buffer.substr(0, header_end));
    if (const auto* error = std::get_if<std::string>(&length)) {
      return *error;
    }
    const auto total = header_end + 4 + std::get<size_t>(length);
    if (buffer.size() < total) {
      return {};
    }
    batch.push_back(
        {buffer.substr(header_end + 4, total - header_end - 4), false, {}});
    buffer.erase(0, total);
  }
}
void ReadMessages(Inbox& inbox) {
  std::string buffer;
  std::array<char, 65536> chunk{};
  while (true) {
    const auto count = ReadInput(chunk.data(), chunk.size());
    if (count == 0) {
      inbox.Push({Frame{{}, true, {}}});
      return;
    }
    buffer.append(chunk.data(), count);
    std::vector<Frame> batch;
    const auto fatal = TakeFrames(buffer, batch);
    if (!fatal.empty()) {
      batch.push_back({{}, false, fatal});
      inbox.Push(std::move(batch));
      return;
    }
    if (!batch.empty()) {
      inbox.Push(std::move(batch));
    }
  }
}
TransportHooks transport_hooks;
void Send(const Json& message) {
  const auto body = message.Dump();
  if (transport_hooks.output) {
    transport_hooks.output(body);
    return;
  }
  const auto header =
      "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n";
  std::fwrite(header.data(), 1, header.size(), stdout);
  std::fwrite(body.data(), 1, body.size(), stdout);
  std::fflush(stdout);
}
void Log(const std::string& message) {
  if (transport_hooks.log) {
    transport_hooks.log(message);
    return;
  }
  const auto cli = k_ToolName;
  std::fprintf(stderr, "%.*s lsp: %s\n", static_cast<int>(cli.size()),
               cli.data(), message.c_str());
  std::fflush(stderr);
}
}  // namespace Agni::lsp
