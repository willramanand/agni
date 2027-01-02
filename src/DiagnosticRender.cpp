#include "DiagnosticRender.hpp"

#include "DiagnosticIndex.hpp"
#include "DiagnosticRelated.hpp"
#include "DiagnosticRules.hpp"
#include "platform/Environment.hpp"
#include "platform/Files.hpp"
#include "source/SourceLimits.hpp"
#include "support/ToolName.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <io.h>
#include <windows.h>
#else
#include <unistd.h>
#endif

namespace Fs = std::filesystem;

namespace Agni
{
namespace
{

auto DiagColorFlag() noexcept -> std::atomic<bool>&
{
    static std::atomic<bool> diagColor{false};
    return diagColor;
}

auto DiagStyleFlag() noexcept -> std::atomic<DiagnosticStyle>&
{
    static std::atomic<DiagnosticStyle> diagStyle{DiagnosticStyle::Short};
    return diagStyle;
}

auto DecimalDigits(size_t n) -> size_t
{
    size_t digits = 1;
    while (n >= 10)
    {
        n /= 10;
        ++digits;
    }
    return digits;
}

auto RjustNumber(size_t n, size_t width) -> std::string
{
    auto s = std::to_string(n);
    if (s.size() < width)
    {
        s.insert(0, width - s.size(), ' ');
    }
    return s;
}

struct LineView
{
    std::string m_Expanded;
    // Source::position counts Unicode scalars. Map each scalar boundary to its
    // column after expanding tabs, including the boundary after the final scalar.
    std::vector<size_t> m_VisualCol;
};

auto RawLineAt(std::string_view text, size_t targetLine) -> std::optional<std::string_view>
{
    if (targetLine == 0)
    {
        return std::nullopt;
    }
    size_t line = 1;
    size_t pos = 0;
    while (line < targetLine && pos < text.size())
    {
        const auto k_Nl = text.find('\n', pos);
        if (k_Nl == std::string_view::npos)
        {
            return std::nullopt;
        }
        pos = k_Nl + 1;
        ++line;
    }
    if (line != targetLine || pos > text.size())
    {
        return std::nullopt;
    }
    if (pos == text.size() && !text.empty() && text.back() == '\n')
    {
        return std::nullopt;
    }
    auto end = text.find('\n', pos);
    if (end == std::string_view::npos)
    {
        end = text.size();
    }
    if (end > pos && text[end - 1] == '\r')
    {
        --end;
    }
    return text.substr(pos, end - pos);
}

auto ExpandLineTabs(std::string_view raw) -> LineView
{
    LineView out;
    out.m_Expanded.reserve(raw.size());
    out.m_VisualCol.reserve(raw.size() + 1);
    size_t col = 0;
    for (char const k_C : raw)
    {
        if ((static_cast<unsigned char>(k_C) & 0xc0U) == 0x80U)
        {
            out.m_Expanded.push_back(k_C);
            continue;
        }
        out.m_VisualCol.push_back(col);
        if (k_C == '\t')
        {
            out.m_Expanded.append(4, ' ');
            col += 4;
        }
        else
        {
            out.m_Expanded.push_back(k_C);
            ++col;
        }
    }
    out.m_VisualCol.push_back(col);
    return out;
}

auto LoadSourceText(const Source& primarySource, const std::string& file,
                    std::unordered_map<std::string, std::optional<std::string>>& cache)
    -> std::optional<std::string_view>
{
    if (file.empty())
    {
        return std::nullopt;
    }
    if (file == primarySource.m_Path)
    {
        return std::string_view(primarySource.m_Text);
    }
    if (const auto k_Found = cache.find(file); k_Found != cache.end())
    {
        if (!k_Found->second)
        {
            return std::nullopt;
        }
        return std::string_view(*k_Found->second);
    }
    if (!primarySource.m_Path.empty() && SamePath(Fs::path(file), Fs::path(primarySource.m_Path)))
    {
        return std::string_view(primarySource.m_Text);
    }
    auto read = ReadBounded(Fs::path(file), SourceSizeLimit());
    if (read.m_Status != BoundedRead::Status::Ok)
    {
        cache.emplace(file, std::nullopt);
        return std::nullopt;
    }
    auto [it, inserted] = cache.emplace(file, std::move(read.m_Text));
    (void)inserted;
    if (!it->second)
    {
        return std::nullopt;
    }
    return std::string_view(*it->second);
}

struct VisualSpan
{
    size_t m_StartCol = 0; // 0-based visual column
    size_t m_Length = 1;
};

auto ComputeVisualSpan(const LineView& lv, const Location& loc) -> VisualSpan
{
    const size_t k_MaxScalarCol = lv.m_VisualCol.empty() ? 0 : lv.m_VisualCol.size() - 1;
    const size_t k_RawStart = loc.m_Start.second > 0 ? loc.m_Start.second - 1 : 0;
    const size_t k_ClampedStart = std::min(k_RawStart, k_MaxScalarCol);
    const size_t k_StartVis = lv.m_VisualCol.empty() ? 0 : lv.m_VisualCol[k_ClampedStart];

    size_t rawEnd = k_RawStart + 1;
    if (loc.m_End.first == loc.m_Start.first && loc.m_End.second > loc.m_Start.second)
    {
        rawEnd = loc.m_End.second - 1;
    }
    else if (loc.m_End.first > loc.m_Start.first)
    {
        rawEnd = std::max(k_RawStart + 1, k_MaxScalarCol);
    }
    const size_t k_ClampedEnd = std::min(rawEnd, k_MaxScalarCol);
    const size_t k_EndVis = lv.m_VisualCol.empty() ? 0 : lv.m_VisualCol[k_ClampedEnd];
    const size_t k_Len = k_EndVis > k_StartVis ? (k_EndVis - k_StartVis) : 1;
    return {k_StartVis, k_Len};
}

} // namespace

auto ValidColorValue(std::string_view value) -> bool
{
    return value == "auto" || value == "always" || value == "never";
}

auto ValidDiagnosticStyle(std::string_view value) -> bool
{
    return value == "auto" || value == "short" || value == "plain" || value == "rich";
}

auto StdoutTerminal() -> bool
{
#ifdef _WIN32
    DWORD mode = 0;
    auto* handle = std::bit_cast<HANDLE>(_get_osfhandle(1));
    return handle != INVALID_HANDLE_VALUE && GetConsoleMode(handle, &mode) != 0;
#else
    return ::isatty(1) != 0;
#endif
}

auto EnableTerminalVt(bool forStdout) -> bool
{
#ifdef _WIN32
#ifndef ENABLE_VIRTUAL_TERMINAL_PROCESSING
#define ENABLE_VIRTUAL_TERMINAL_PROCESSING 0x0004
#endif
    auto* handle = GetStdHandle(forStdout ? STD_OUTPUT_HANDLE : STD_ERROR_HANDLE);
    if (handle == nullptr || handle == INVALID_HANDLE_VALUE)
    {
        return false;
    }
    DWORD mode = 0;
    if (GetConsoleMode(handle, &mode) == 0)
    {
        return false;
    }
    if ((mode & ENABLE_VIRTUAL_TERMINAL_PROCESSING) != 0)
    {
        return true;
    }
    return SetConsoleMode(handle, mode | ENABLE_VIRTUAL_TERMINAL_PROCESSING) != 0;
#else
    (void)forStdout;
    return true;
#endif
}

auto ResolveColor(std::string_view flag, bool json, bool forStdout) -> bool
{
    if (json)
    {
        return false;
    }
    if (flag == "always")
    {
        (void)EnableTerminalVt(forStdout);
        return true;
    }
    if (flag == "never")
    {
        return false;
    }
    if (const auto k_EnvColor = TryAgniEnv("COLOR"); k_EnvColor && *k_EnvColor && !(*k_EnvColor)->empty())
    {
        if (**k_EnvColor == "always")
        {
            (void)EnableTerminalVt(forStdout);
            return true;
        }
        if (**k_EnvColor == "never")
        {
            return false;
        }
    }
    if (const auto k_NoColor = TryEnvironmentValue("NO_COLOR"); k_NoColor && *k_NoColor && !(*k_NoColor)->empty())
    {
        return false;
    }
    if (const auto k_Term = TryEnvironmentValue("TERM"); k_Term && *k_Term == "dumb")
    {
        return false;
    }
    const bool k_IsTty = forStdout ? StdoutTerminal() : StderrIsTerminal();
    if (!k_IsTty)
    {
        return false;
    }
    return EnableTerminalVt(forStdout);
}

auto ResolveDiagnosticStyle(std::string_view styleFlag, std::string_view colorFlag, bool json) -> DiagnosticStyle
{
    if (json)
    {
        return DiagnosticStyle::Short;
    }
    const auto k_EnvStyle = TryAgniEnv("DIAGNOSTIC_STYLE");
    if ((styleFlag.empty() || styleFlag == "auto") && k_EnvStyle && *k_EnvStyle)
    {
        styleFlag = **k_EnvStyle;
    }
    if (styleFlag == "rich")
    {
        return DiagnosticStyle::Rich;
    }
    if (styleFlag == "plain")
    {
        return DiagnosticStyle::Plain;
    }
    if (styleFlag == "short")
    {
        return DiagnosticStyle::Short;
    }
    const auto k_EnvColor = TryAgniEnv("COLOR");
    return StderrIsTerminal() || colorFlag == "always" || (k_EnvColor && *k_EnvColor == "always")
               ? DiagnosticStyle::Rich
               : DiagnosticStyle::Short;
}

auto DiagnosticStyleName(enum DiagnosticStyle style) -> const char*
{
    switch (style)
    {
    case DiagnosticStyle::Rich:
        return "rich";
    case DiagnosticStyle::Plain:
        return "plain";
    case DiagnosticStyle::Short:
        return "short";
    }
    return "short";
}

void SetDiagnosticColor(bool enabled)
{
    DiagColorFlag().store(enabled, std::memory_order_relaxed);
}

auto DiagnosticColor() -> bool
{
    return DiagColorFlag().load(std::memory_order_relaxed);
}

void SetDiagnosticStyle(enum DiagnosticStyle style)
{
    DiagStyleFlag().store(style, std::memory_order_relaxed);
}

auto CurrentDiagnosticStyle() -> DiagnosticStyle
{
    return DiagStyleFlag().load(std::memory_order_relaxed);
}

auto MakeAnsiPalette(bool color) -> AnsiPalette
{
    if (!color)
    {
        return {};
    }
    return {"\x1b[0m", "\x1b[1m", "\x1b[1;31m", "\x1b[1;33m", "\x1b[1;34m", "\x1b[1;36m", "\x1b[1;32m"};
}

void RenderDiagnosticsHuman(const Source& primarySource,
                            const std::vector<std::pair<const Diagnostic*, const char*>>& all, std::ostream& err,
                            bool color, enum DiagnosticStyle style, bool denyWarnings)
{
    const auto k_P = MakeAnsiPalette(color);
    if (style != DiagnosticStyle::Rich)
    {
        const bool k_Plain = style == DiagnosticStyle::Plain;
        for (const auto& [k_D, k_Severity] : all)
        {
            const auto k_Location = k_D->m_Location.value_or(primarySource.Locate(k_D->m_Span));
            const auto [k_Line, k_Col] = k_Location.m_Start;
            const bool k_IsErr = std::string_view(k_Severity) == "error";
            const auto k_SevColor = k_IsErr ? k_P.m_RedBold : k_P.m_YellowBold;
            err << k_Location.m_File << ':' << k_Line << ':' << k_Col << ": " << k_SevColor << k_Severity << ' '
                << k_D->m_Code << k_P.m_Reset << ": "
                << (k_Plain ? DiagnosticRules::HumanSummary(*k_D) : UserText(k_D->m_Message)) << '\n';
            ForEachRelated(*k_D, k_Plain,
                           [&](const Location& related, const std::string& message)
                           {
                               err << related.m_File << ':' << related.m_Start.first << ':' << related.m_Start.second
                                   << ": " << k_P.m_CyanBold << "note:" << k_P.m_Reset << ' ' << UserText(message)
                                   << '\n';
                           });
            if (k_Plain)
            {
                DiagnosticRules::ForEachHelp(*k_D,
                                             [&](const std::string& note)
                                             {
                                                 err << k_Location.m_File << ':' << k_Line << ':' << k_Col << ": "
                                                     << k_P.m_CyanBold << "help:" << k_P.m_Reset << ' ' << note << '\n';
                                             });
            }
        }
        return;
    }

    std::unordered_map<std::string, std::optional<std::string>> fileCache;
    for (const auto& [k_D, k_Severity] : all)
    {
        const auto k_Location = k_D->m_Location.value_or(primarySource.Locate(k_D->m_Span));
        const auto [k_Line, k_Col] = k_Location.m_Start;
        const bool k_IsErr = std::string_view(k_Severity) == "error";
        const auto k_SevColor = k_IsErr ? k_P.m_RedBold : k_P.m_YellowBold;

        err << k_SevColor << k_Severity << '[' << k_D->m_Code << ']' << k_P.m_Reset << k_P.m_Bold << ": "
            << DiagnosticRules::HumanSummary(*k_D) << k_P.m_Reset << '\n';

        size_t maxLine = k_Line;
        ForEachRelated(*k_D, true,
                       [&](const Location& related, const std::string&)
                       {
                           maxLine = std::max(maxLine, related.m_Start.first);
                       });
        const size_t k_GutterWidth = DecimalDigits(maxLine);
        const std::string k_Pad(k_GutterWidth, ' ');

        if (!k_Location.m_File.empty())
        {
            err << k_Pad << k_P.m_BlueBold << "-->" << k_P.m_Reset << ' ' << k_Location.m_File << ':' << k_Line << ':'
                << k_Col;
            if (k_Location.m_End.first > k_Line)
            {
                err << ".." << k_Location.m_End.first << ':' << k_Location.m_End.second;
            }
            err << '\n';
        }

        bool primaryVisible = false;
        const bool k_HasPrimarySpan = k_D->m_Span.m_Start != 0 || k_D->m_Span.m_End != 0 || k_D->m_Location.has_value();
        if (k_HasPrimarySpan && k_Line >= 1)
        {
            if (const auto k_Text = LoadSourceText(primarySource, k_Location.m_File, fileCache))
            {
                if (const auto k_Raw = RawLineAt(*k_Text, k_Line))
                {
                    const auto k_Lv = ExpandLineTabs(*k_Raw);
                    const auto k_Vs = ComputeVisualSpan(k_Lv, k_Location);
                    err << k_Pad << ' ' << k_P.m_BlueBold << '|' << k_P.m_Reset << '\n';
                    err << k_P.m_BlueBold << RjustNumber(k_Line, k_GutterWidth) << " |" << k_P.m_Reset << ' '
                        << k_Lv.m_Expanded << '\n';
                    err << k_Pad << ' ' << k_P.m_BlueBold << '|' << k_P.m_Reset << ' '
                        << std::string(k_Vs.m_StartCol, ' ') << k_SevColor << std::string(k_Vs.m_Length, '^')
                        << k_P.m_Reset << '\n';
                    primaryVisible = true;
                }
            }
        }

        ForEachRelated(*k_D, true,
                       [&](const Location& related, const std::string& relMsg)
                       {
                           const auto k_RelLine = related.m_Start.first;
                           const auto k_RelCol = related.m_Start.second;
                           std::optional<std::string_view> relRaw;
                           if (k_RelLine >= 1)
                           {
                               if (const auto k_RelText = LoadSourceText(primarySource, related.m_File, fileCache))
                               {
                                   relRaw = RawLineAt(*k_RelText, k_RelLine);
                               }
                           }
                           if (relRaw)
                           {
                               if (!related.m_File.empty() && related.m_File != k_Location.m_File)
                               {
                                   err << k_Pad << k_P.m_BlueBold << ":::" << k_P.m_Reset << ' ' << related.m_File
                                       << ':' << k_RelLine << ':' << k_RelCol << '\n';
                               }
                               const auto k_Lv = ExpandLineTabs(*relRaw);
                               const auto k_Vs = ComputeVisualSpan(k_Lv, related);
                               // Stack every related marker directly below a shared source line.
                               if (!primaryVisible || k_RelLine != k_Line || related.m_File != k_Location.m_File)
                               {
                                   primaryVisible = false;
                                   err << k_P.m_BlueBold << RjustNumber(k_RelLine, k_GutterWidth) << " |" << k_P.m_Reset
                                       << ' ' << k_Lv.m_Expanded << '\n';
                               }
                               err << k_Pad << ' ' << k_P.m_BlueBold << '|' << k_P.m_Reset << ' '
                                   << std::string(k_Vs.m_StartCol, ' ') << k_P.m_BlueBold
                                   << std::string(k_Vs.m_Length, '-') << ' ' << UserText(relMsg) << k_P.m_Reset << '\n';
                           }
                           else
                           {
                               primaryVisible = false;
                               err << k_Pad << ' ' << k_P.m_BlueBold << '=' << k_P.m_Reset << ' ' << k_P.m_Bold
                                   << "note:" << k_P.m_Reset << ' ';
                               if (!related.m_File.empty())
                               {
                                   err << related.m_File << ':' << k_RelLine << ':' << k_RelCol << ": ";
                               }
                               err << UserText(relMsg) << '\n';
                           }
                       });
        DiagnosticRules::ForEachHelp(*k_D,
                                     [&](const std::string& note)
                                     {
                                         err << k_Pad << ' ' << k_P.m_BlueBold << '=' << k_P.m_Reset << ' '
                                             << k_P.m_CyanBold << "help:" << k_P.m_Reset << ' ' << note << '\n';
                                     });

        if (k_D->m_Fix)
        {
            if (k_D->m_Fix->empty())
            {
                err << k_Pad << ' ' << k_P.m_BlueBold << '=' << k_P.m_Reset << ' ' << k_P.m_CyanBold
                    << "help:" << k_P.m_Reset << " remove this code\n";
            }
            else if (k_D->m_Fix->find('\n') == std::string::npos && k_D->m_Fix->size() <= 120)
            {
                err << k_Pad << ' ' << k_P.m_BlueBold << '=' << k_P.m_Reset << ' ' << k_P.m_CyanBold
                    << "help:" << k_P.m_Reset << " try: " << k_P.m_GreenBold << *k_D->m_Fix << k_P.m_Reset << '\n';
            }
        }

        err << '\n';
    }

    if (!all.empty())
    {
        const size_t k_ErrorCount = primarySource.m_Diagnostics.size();
        const auto k_WarningCount = std::count_if(primarySource.m_Warnings.begin(), primarySource.m_Warnings.end(),
                                                  [](const auto& d)
                                                  {
                                                      return d.m_LintLevel != LintLevel::Info;
                                                  });
        if (k_ErrorCount > 0)
        {
            err << k_P.m_RedBold << "error" << k_P.m_Reset << k_P.m_Bold << ": aborting due to " << k_ErrorCount
                << " previous " << (k_ErrorCount == 1 ? "error" : "errors");
            if (k_WarningCount > 0)
            {
                err << "; " << k_WarningCount << (k_WarningCount == 1 ? " warning" : " warnings") << " emitted";
            }
            err << k_P.m_Reset << '\n';
        }
        else if (k_WarningCount > 0)
        {
            err << k_P.m_YellowBold << "warning" << k_P.m_Reset << k_P.m_Bold << ": " << k_WarningCount
                << (k_WarningCount == 1 ? " warning" : " warnings") << " emitted" << k_P.m_Reset << '\n';
            if (denyWarnings)
            {
                err << k_P.m_RedBold << "error:" << k_P.m_Reset << " check failed because --deny-warnings is enabled\n";
            }
        }
        const auto& first = *all.front().first;
        if (ExplainDiagnostic(first.m_Code))
        {
            err << k_P.m_CyanBold << "help:" << k_P.m_Reset << " Run `" << k_ToolName << " explain " << first.m_Code
                << "` for details.\n";
        }
    }
}

namespace
{

auto Rotr32(uint32_t x, uint32_t n) -> uint32_t
{
    return (x >> n) | (x << (32U - n));
}

void Sha256CompressBlock(std::array<uint32_t, 8>& h, const uint8_t block[64]) noexcept
{
    static constexpr std::array<uint32_t, 64> k_K = {
        0x428a2f98U, 0x71374491U, 0xb5c0fbcfU, 0xe9b5dba5U, 0x3956c25bU, 0x59f111f1U, 0x923f82a4U, 0xab1c5ed5U,
        0xd807aa98U, 0x12835b01U, 0x243185beU, 0x550c7dc3U, 0x72be5d74U, 0x80deb1feU, 0x9bdc06a7U, 0xc19bf174U,
        0xe49b69c1U, 0xefbe4786U, 0x0fc19dc6U, 0x240ca1ccU, 0x2de92c6fU, 0x4a7484aaU, 0x5cb0a9dcU, 0x76f988daU,
        0x983e5152U, 0xa831c66dU, 0xb00327c8U, 0xbf597fc7U, 0xc6e00bf3U, 0xd5a79147U, 0x06ca6351U, 0x14292967U,
        0x27b70a85U, 0x2e1b2138U, 0x4d2c6dfcU, 0x53380d13U, 0x650a7354U, 0x766a0abbU, 0x81c2c92eU, 0x92722c85U,
        0xa2bfe8a1U, 0xa81a664bU, 0xc24b8b70U, 0xc76c51a3U, 0xd192e819U, 0xd6990624U, 0xf40e3585U, 0x106aa070U,
        0x19a4c116U, 0x1e376c08U, 0x2748774cU, 0x34b0bcb5U, 0x391c0cb3U, 0x4ed8aa4aU, 0x5b9cca4fU, 0x682e6ff3U,
        0x748f82eeU, 0x78a5636fU, 0x84c87814U, 0x8cc70208U, 0x90befffaU, 0xa4506cebU, 0xbef9a3f7U, 0xc67178f2U};
    std::array<uint32_t, 64> w{};
    for (size_t i = 0; i < 16; ++i)
    {
        const size_t k_J = i * 4;
        w[i] = (static_cast<uint32_t>(block[k_J]) << 24U) | (static_cast<uint32_t>(block[k_J + 1]) << 16U) |
               (static_cast<uint32_t>(block[k_J + 2]) << 8U) | static_cast<uint32_t>(block[k_J + 3]);
    }
    for (size_t i = 16; i < 64; ++i)
    {
        const uint32_t k_S0 = Rotr32(w[i - 15], 7) ^ Rotr32(w[i - 15], 18) ^ (w[i - 15] >> 3U);
        const uint32_t k_S1 = Rotr32(w[i - 2], 17) ^ Rotr32(w[i - 2], 19) ^ (w[i - 2] >> 10U);
        w[i] = w[i - 16] + k_S0 + w[i - 7] + k_S1;
    }
    uint32_t a = h[0];
    uint32_t b = h[1];
    uint32_t c = h[2];
    uint32_t d = h[3];
    uint32_t e = h[4];
    uint32_t f = h[5];
    uint32_t g = h[6];
    uint32_t hh = h[7];
    for (size_t i = 0; i < 64; ++i)
    {
        const uint32_t k_S1 = Rotr32(e, 6) ^ Rotr32(e, 11) ^ Rotr32(e, 25);
        const uint32_t k_Ch = (e & f) ^ ((~e) & g);
        const uint32_t k_Temp1 = hh + k_S1 + k_Ch + k_K[i] + w[i];
        const uint32_t k_S0 = Rotr32(a, 2) ^ Rotr32(a, 13) ^ Rotr32(a, 22);
        const uint32_t k_Maj = (a & b) ^ (a & c) ^ (b & c);
        const uint32_t k_Temp2 = k_S0 + k_Maj;
        hh = g;
        g = f;
        f = e;
        e = d + k_Temp1;
        d = c;
        c = b;
        b = a;
        a = k_Temp1 + k_Temp2;
    }
    h[0] += a;
    h[1] += b;
    h[2] += c;
    h[3] += d;
    h[4] += e;
    h[5] += f;
    h[6] += g;
    h[7] += hh;
}

class Sha256Stream
{
public:
    void Update(std::string_view chunk) noexcept
    {
        const size_t k_Len = chunk.size();
        m_TotalBytes += static_cast<uint64_t>(k_Len);
        size_t offset = 0;
        if (m_BufLen > 0)
        {
            const size_t k_Take = std::min(size_t{64} - m_BufLen, k_Len);
            std::memcpy(m_Buf.data() + m_BufLen, chunk.data(), k_Take);
            m_BufLen += k_Take;
            offset += k_Take;
            if (m_BufLen == 64)
            {
                Sha256CompressBlock(m_H, m_Buf.data());
                m_BufLen = 0;
            }
        }
        while (offset + 64 <= k_Len)
        {
            std::array<uint8_t, 64> block{};
            std::memcpy(block.data(), chunk.data() + offset, 64);
            Sha256CompressBlock(m_H, block.data());
            offset += 64;
        }
        if (offset < k_Len)
        {
            m_BufLen = k_Len - offset;
            std::memcpy(m_Buf.data(), chunk.data() + offset, m_BufLen);
        }
    }

    auto FinishHex() -> std::string
    {
        const uint64_t k_TotalBits = m_TotalBytes * 8U;
        m_Buf[m_BufLen++] = 0x80U;
        if (m_BufLen > 56)
        {
            std::memset(m_Buf.data() + m_BufLen, 0, size_t{64} - m_BufLen);
            Sha256CompressBlock(m_H, m_Buf.data());
            m_BufLen = 0;
        }
        std::memset(m_Buf.data() + m_BufLen, 0, size_t{56} - m_BufLen);
        for (size_t i = 0; i < 8; ++i)
        {
            m_Buf[63 - i] = static_cast<uint8_t>((k_TotalBits >> (i * 8U)) & 0xffU);
        }
        Sha256CompressBlock(m_H, m_Buf.data());

        static constexpr char k_HexDigits[] = "0123456789abcdef";
        std::string out;
        out.reserve(64);
        for (uint32_t const k_Word : m_H)
        {
            for (int shift = 28; shift >= 0; shift -= 4)
            {
                out.push_back(k_HexDigits[(k_Word >> static_cast<uint32_t>(shift)) & 0xfU]);
            }
        }
        return out;
    }

private:
    std::array<uint32_t, 8> m_H = {0x6a09e667U, 0xbb67ae85U, 0x3c6ef372U, 0xa54ff53aU,
                                   0x510e527fU, 0x9b05688cU, 0x1f83d9abU, 0x5be0cd19U};
    std::array<uint8_t, 64> m_Buf{};
    size_t m_BufLen = 0;
    uint64_t m_TotalBytes = 0;
};

} // namespace

auto Sha256Hex(std::string_view data) -> std::string
{
    Sha256Stream hasher;
    if (!data.empty())
    {
        hasher.Update(data);
    }
    return hasher.FinishHex();
}

auto Sha256FileHex(const std::filesystem::path& path, uint64_t& outSize, uint64_t maxBytes)
    -> std::optional<std::string>
{
    outSize = 0;
    std::error_code ec;
    const auto k_Status = std::filesystem::symlink_status(path, ec);
    if (ec || std::filesystem::is_symlink(k_Status) || !std::filesystem::is_regular_file(k_Status))
    {
        return std::nullopt;
    }
    std::ifstream in(path, std::ios::binary);
    if (!in.is_open())
    {
        return std::nullopt;
    }
    Sha256Stream hasher;
    std::array<char, 65536> buf{};
    uint64_t total = 0;
    while (in)
    {
        in.read(buf.data(), static_cast<std::streamsize>(buf.size()));
        const std::streamsize k_Got = in.gcount();
        if (k_Got > 0)
        {
            const auto k_Chunk = static_cast<uint64_t>(k_Got);
            if (total > maxBytes || k_Chunk > maxBytes - total)
            {
                return std::nullopt;
            }
            total += k_Chunk;
            hasher.Update(std::string_view(buf.data(), static_cast<size_t>(k_Got)));
        }
        if (in.bad())
        {
            return std::nullopt;
        }
    }
    outSize = total;
    return hasher.FinishHex();
}

} // namespace Agni
