#include "link/ResponseFile.hpp"

#include <cerrno>
#include <cstddef>
#include <cstdlib>
#include <expected>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

#include "platform/Environment.hpp"
#include "platform/Files.hpp"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>  // IWYU pragma: keep
#endif

namespace Agni {
namespace fs = std::filesystem;

namespace {
// The response file's bytes. Windows arguments are narrow strings in the ANSI
// code page (that is what RunProcess() gives _spawnv), but lld-link reads a
// response file without a BOM as UTF-8, so a non-ASCII path would not open.
// Transcode ACP -> UTF-8 (pure ASCII is identical either way).
std::string ResponseFileBytes(const std::string& text) {
#ifdef _WIN32
  bool ascii = true;
  for (const char c : text) {
    ascii = ascii && static_cast<unsigned char>(c) < 0x80;
  }
  if (ascii) {
    return text;
  }
  const int length = static_cast<int>(text.size());
  const int wide_size =
      MultiByteToWideChar(CP_ACP, 0, text.data(), length, nullptr, 0);
  if (wide_size <= 0) {
    return text;
  }
  std::wstring wide(static_cast<std::size_t>(wide_size), L'\0');
  MultiByteToWideChar(CP_ACP, 0, text.data(), length, wide.data(), wide_size);
  const int utf8_size = WideCharToMultiByte(CP_UTF8, 0, wide.data(), wide_size,
                                            nullptr, 0, nullptr, nullptr);
  if (utf8_size <= 0) {
    return text;
  }
  std::string utf8(static_cast<std::size_t>(utf8_size), '\0');
  WideCharToMultiByte(CP_UTF8, 0, wide.data(), wide_size, utf8.data(),
                      utf8_size, nullptr, nullptr);
  return utf8;
#else
  return text;
#endif
}
}  // namespace

std::size_t LinkResponseThreshold() {
  constexpr std::size_t kFallback = 30000;
  const auto raw = TryEnvironmentValue("AGNI_INTERNAL_LINK_RSP_THRESHOLD");
  if (!raw || !*raw || (*raw)->empty()) {
    return kFallback;
  }
  const char* value = (*raw)->c_str();
  // strtoull skips leading spaces and accepts a sign (" -1" wraps): digits
  // only.
  if (*value < '0' || *value > '9') {
    return kFallback;
  }
  char* end = nullptr;
  errno = 0;
  const auto parsed = std::strtoull(value, &end, 10);
  if (errno != 0 || *end != '\0') {
    return kFallback;
  }
  return static_cast<std::size_t>(parsed);
}

std::string ResponseFileArgument(std::string_view argument) {
  std::string quoted = "\"";
#ifdef _WIN32
  // CommandLineToArgvW rules (LLVM's Windows tokenizer, lld-link's default): 2n
  // backslashes
  // + quote -> n backslashes and a toggle, 2n+1 + quote -> n and a literal
  // quote; other backslashes are literal. Same scheme as RunProcess() puts on
  // the command line.
  std::size_t slashes = 0;
  for (const char c : argument) {
    if (c == '\\') {
      ++slashes;
      continue;
    }
    quoted.append(slashes * (c == '"' ? 2 : 1), '\\');
    slashes = 0;
    if (c == '"') {
      quoted += '\\';
    }
    quoted += c;
  }
  quoted.append(slashes * 2, '\\');
#else
  // GNU rules (ld.lld's default on a non-Windows host): inside double quotes a
  // backslash escapes the next character, whatever it is (a newline included).
  for (const char c : argument) {
    if (c == '\\' || c == '"') {
      quoted += '\\';
    }
    quoted += c;
  }
#endif
  quoted += '"';
  return quoted;
}

std::expected<std::vector<std::string>, std::string> WithResponseFile(
    std::vector<std::string> arguments, const fs::path& response_file) {
  // The joined length as the command line holds it: each argument quoted,
  // space-separated (the response file's newline separators count the same).
  std::string listed;
  for (std::size_t i = 1; i < arguments.size(); ++i) {
    listed += ResponseFileArgument(arguments[i]);
    listed += '\n';
  }
  const std::size_t joined =
      ResponseFileArgument(arguments[0]).size() + listed.size();
  if (joined <= LinkResponseThreshold()) {
    return arguments;
  }
  if (const auto written =
          TryWriteWholeFile(response_file, ResponseFileBytes(listed));
      !written) {
    return std::unexpected(written.error());
  }
  return std::vector<std::string>{arguments[0], "@" + response_file.string()};
}

}  // namespace Agni
