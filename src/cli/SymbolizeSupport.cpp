// H1.6 (D85, D86, D519-D525): out-of-process symbolization of an Agni panic
// trace. The program prints `agni-trace build-id=<hex>` + `agni-frame <n>
// 0x<image-relative return address>` after the panic line (runtime/panic.c);
// this rewrites each frame line through llvm-symbolizer (argv spawn, never a
// shell) into `  #<n> <function> at <file:line:col>`.
//
// Trust (docs/history.md#2026-11-21-h1-security): the log, the executable and
// the symbolizer's output are all untrusted bytes. Every count is bounded
// (SymbolizeLimits), every read is bounds-checked, and any failure leaves the
// log as it was plus a warning. The pure parts (ScanTrace, RewriteTrace,
// ExecutableBuildId) are what tests/fuzz/fuzz_symbolize.cpp fuzzes.
#include "cli/SymbolizeSupport.hpp"

#include <algorithm>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <ios>
#include <set>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "NativeTools.hpp"
#include "platform/Environment.hpp"
#include "platform/InputLimits.hpp"
#include "platform/Subprocess.hpp"

namespace Agni::Cli
{
namespace Fs = std::filesystem;
namespace
{
auto Trimmed(std::string_view line) -> std::string_view
{
    while (!line.empty() && (line.back() == '\r' || line.back() == ' '))
    {
        line.remove_suffix(1);
    }
    return line;
}
auto AllDigits(std::string_view text) -> bool
{
    if (text.empty())
    {
        return false;
    }
    for (const char k_C : text)
    {
        if (k_C < '0' || k_C > '9')
        {
            return false;
        }
    }
    return true;
}
auto AllHex(std::string_view text) -> bool
{
    for (const char k_C : text)
    {
        if ((k_C < '0' || k_C > '9') && (k_C < 'a' || k_C > 'f'))
        {
            return false;
        }
    }
    return true;
}
// `agni-frame <n> 0x<hex>` (line already Trimmed and within max_line).
auto ParseFrame(std::string_view line, TraceFrame& frame) -> bool
{
    constexpr std::string_view k_Prefix = "agni-frame ";
    if (!line.starts_with(k_Prefix))
    {
        return false;
    }
    line.remove_prefix(k_Prefix.size());
    const auto k_Space = line.find(' ');
    if (k_Space == std::string_view::npos || k_Space > 9 || !AllDigits(line.substr(0, k_Space)))
    {
        return false;
    }
    unsigned index = 0;
    const auto k_Digits = line.substr(0, k_Space);
    std::from_chars(k_Digits.data(), k_Digits.data() + k_Digits.size(), index);
    auto hex = line.substr(k_Space + 1);
    if (!hex.starts_with("0x") || hex.size() < 3 || hex.size() > 18)
    {
        return false;
    }
    hex.remove_prefix(2);
    unsigned long long value = 0;
    const auto [k_End, k_Error] = std::from_chars(hex.data(), hex.data() + hex.size(), value, 16);
    if (k_Error != std::errc() || k_End != hex.data() + hex.size() || value == 0)
    {
        return false;
    }
    frame.m_Index = index;
    frame.m_Address = value;
    return true;
}
// DWARF and the ELF symbol table carry the linkage name:
// `agni_fn_p_<hash>.<module>$<fn>` in a package, `agni_fn_<module>$<fn>`
// outside one (PDB the short one): show `<module>::<fn>`.
auto DisplayName(std::string_view name) -> std::string
{
    constexpr std::string_view k_PackagePrefix = "agni_fn_p_";
    constexpr std::string_view k_Prefix = "agni_fn_";
    const auto k_Dot = name.find('.');
    std::string_view rest;
    if (name.starts_with(k_PackagePrefix) && k_Dot != std::string_view::npos)
    {
        rest = name.substr(k_Dot + 1);
    }
    else if (name.starts_with(k_Prefix) && name.find('$') != std::string_view::npos)
    {
        rest = name.substr(k_Prefix.size());
    }
    else
    {
        return std::string(name);
    }
    std::string shown;
    for (const char k_C : rest)
    {
        shown += k_C == '$' ? std::string("::") : std::string(1, k_C);
    }
    return shown;
}
// `file:line:col` -> line == 0 (compiler-generated code: no source line to
// show).
auto LineZero(std::string_view location) -> bool
{
    const auto k_Col = location.rfind(':');
    if (k_Col == std::string_view::npos || k_Col == 0)
    {
        return false;
    }
    const auto k_Line = location.rfind(':', k_Col - 1);
    return k_Line != std::string_view::npos && location.substr(k_Line + 1, k_Col - k_Line - 1) == "0";
}
// Little-endian reads with bounds checks: `image` is an untrusted file.
struct Reader
{
    std::string_view m_Bytes;
    [[nodiscard]]
    auto Fits(uint64_t offset, uint64_t size) const -> bool
    {
        return offset <= m_Bytes.size() && size <= m_Bytes.size() - offset;
    }
    [[nodiscard]]
    auto Number(uint64_t offset, unsigned size) const -> uint64_t
    {
        uint64_t value = 0;
        for (unsigned i = 0; i < size; ++i)
        {
            value |= uint64_t{static_cast<unsigned char>(m_Bytes[offset + i])} << (8 * i);
        }
        return value;
    }
};
auto HexOf(std::string_view bytes) -> std::string
{
    static constexpr char k_Digits[] = "0123456789abcdef";
    std::string text;
    for (const char k_C : bytes)
    {
        const auto k_Byte = static_cast<unsigned char>(k_C);
        text += k_Digits[k_Byte >> 4U];
        text += k_Digits[k_Byte & 15U];
    }
    return text;
}
auto PeBuildId(const Reader& r) -> std::string
{
    if (!r.Fits(0x3c, 4))
    {
        return {};
    }
    const auto k_Nt = r.Number(0x3c, 4);
    if (!r.Fits(k_Nt, 24) || r.m_Bytes.substr(k_Nt, 4) != std::string_view("PE\0\0", 4))
    {
        return {};
    }
    const auto k_Sections = r.Number(k_Nt + 6, 2);
    const auto k_OptionalSize = r.Number(k_Nt + 20, 2);
    const auto k_Stamp = r.m_Bytes.substr(k_Nt + 8, 4);
    const auto k_Optional = k_Nt + 24;
    if (!r.Fits(k_Optional, k_OptionalSize) || k_OptionalSize < 2)
    {
        return {};
    }
    const auto k_Magic = r.Number(k_Optional, 2);
    const uint64_t k_Directories = k_Magic == 0x20b ? 112 : k_Magic == 0x10b ? 96 : 0;
    // Data directories are 8 bytes each: debug = entry 6 (offset 48), 7 entries
    // needed (56).
    constexpr uint64_t k_DebugEntry = 48;
    constexpr uint64_t k_ThroughDebug = 56;
    if (k_Directories == 0 || k_OptionalSize < k_Directories + k_ThroughDebug || k_OptionalSize < 60)
    {
        return {};
    }
    const auto k_ImageSize = r.m_Bytes.substr(k_Optional + 56, 4);
    const auto k_DebugRva = r.Number(k_Optional + k_Directories + k_DebugEntry, 4);
    const auto k_DebugSize = r.Number(k_Optional + k_Directories + k_DebugEntry + 4, 4);
    // Debug directory RVA -> file offset through the section table.
    uint64_t debugOffset = 0;
    bool mapped = false;
    const auto k_Table = k_Optional + k_OptionalSize;
    for (uint64_t i = 0; i < k_Sections && i < 96 && k_DebugRva && k_DebugSize; ++i)
    {
        const auto k_At = k_Table + i * 40;
        if (!r.Fits(k_At, 40))
        {
            break;
        }
        const auto k_Address = r.Number(k_At + 12, 4);
        const auto k_RawSize = r.Number(k_At + 16, 4);
        const auto k_Raw = r.Number(k_At + 20, 4);
        if (k_DebugRva >= k_Address && k_DebugRva - k_Address < k_RawSize)
        {
            debugOffset = k_Raw + (k_DebugRva - k_Address);
            mapped = true;
            break;
        }
    }
    for (uint64_t i = 0; mapped && i < k_DebugSize / 28 && i < 64; ++i)
    {
        const auto k_Entry = debugOffset + i * 28;
        if (!r.Fits(k_Entry, 28))
        {
            break;
        }
        const auto k_Type = r.Number(k_Entry + 12, 4);
        const auto k_Size = r.Number(k_Entry + 16, 4);
        const auto k_Rva = r.Number(k_Entry + 20, 4);
        const auto k_Raw = r.Number(k_Entry + 24, 4);
        // IMAGE_DEBUG_TYPE_CODEVIEW (2) with an RSDS record: GUID + age, as stored.
        if (k_Type == 2 && k_Rva && k_Size >= 24 && r.Fits(k_Raw, 24) && r.m_Bytes.substr(k_Raw, 4) == "RSDS")
        {
            return HexOf(r.m_Bytes.substr(k_Raw + 4, 20));
        }
    }
    return HexOf(std::string(k_Stamp) + std::string(k_ImageSize));
}
auto ElfBuildId(const Reader& r) -> std::string
{
    // ELF64 little-endian only (the hosts Agni targets); anything else = unknown.
    if (!r.Fits(0, 64) || r.m_Bytes[4] != 2 || r.m_Bytes[5] != 1)
    {
        return {};
    }
    const auto k_Phoff = r.Number(0x20, 8);
    const auto k_Entsize = r.Number(0x36, 2);
    const auto k_Count = r.Number(0x38, 2);
    if (k_Entsize < 56)
    {
        return {};
    }
    // Aggregate work bounds across all PT_NOTE program headers so crafted
    // overlapping or repeated segments cannot force repeated full-file scans.
    constexpr uint64_t k_MaxNoteEntries = 4096;
    constexpr uint64_t k_MaxTotalNoteBytes = uint64_t{4} << 20U;
    std::set<std::pair<uint64_t, uint64_t>> seenRanges;
    uint64_t totalNotes = 0;
    uint64_t totalBytes = 0;
    for (uint64_t i = 0; i < k_Count; ++i)
    {
        if (k_Phoff > r.m_Bytes.size() || i > (r.m_Bytes.size() - k_Phoff) / k_Entsize)
        {
            break;
        }
        const auto k_At = k_Phoff + i * k_Entsize;
        if (!r.Fits(k_At, 56) || r.Number(k_At, 4) != 4)
        { // PT_NOTE
            continue;
        }
        auto note = r.Number(k_At + 8, 8);
        const auto k_Size = r.Number(k_At + 32, 8);
        if (k_Size < 12 || !r.Fits(note, k_Size))
        {
            continue;
        }
        if (!seenRanges.emplace(note, k_Size).second)
        {
            continue;
        }
        const auto k_Limit = note + k_Size;
        while (k_Limit - note >= 12)
        {
            if (totalNotes >= k_MaxNoteEntries || k_MaxTotalNoteBytes - totalBytes < 12)
            {
                return {};
            }
            ++totalNotes;
            const auto k_NameSize = r.Number(note, 4);
            const auto k_DescSize = r.Number(note + 4, 4);
            const auto k_Type = r.Number(note + 8, 4);
            const auto k_Name = note + 12;
            const auto k_NameAligned = (k_NameSize + 3) & ~uint64_t{3};
            const auto k_Desc = k_Name + k_NameAligned;
            if (k_Desc > k_Limit || k_DescSize > k_Limit - k_Desc)
            {
                totalBytes += 12;
                break;
            }
            const auto k_PayloadEnd = k_Desc + k_DescSize;
            if (k_PayloadEnd - note > k_MaxTotalNoteBytes - totalBytes)
            {
                return {};
            }
            if (k_Type == 3 && k_NameSize == 4 && r.m_Bytes.substr(k_Name, 4) == std::string_view("GNU\0", 4))
            {
                return HexOf(r.m_Bytes.substr(k_Desc, k_DescSize));
            }
            const auto k_Next = k_Desc + ((k_DescSize + 3) & ~uint64_t{3});
            if (k_Next > k_Limit)
            {
                totalBytes += std::min(k_Limit - note, k_MaxTotalNoteBytes - totalBytes);
                break;
            }
            if (k_Next - note > k_MaxTotalNoteBytes - totalBytes)
            {
                return {};
            }
            totalBytes += k_Next - note;
            note = k_Next;
        }
    }
    return {};
}
auto ReadImage(const Fs::path& path) -> std::string
{
    std::error_code error;
    const auto k_Size = Fs::file_size(path, error);
    if (error || k_Size > SymbolizeLimits::k_Image)
    {
        return {};
    }
    std::ifstream in(path, std::ios::binary);
    std::string bytes(static_cast<size_t>(k_Size), '\0');
    in.read(bytes.data(), static_cast<std::streamsize>(k_Size));
    if (static_cast<uint64_t>(in.gcount()) != k_Size)
    {
        return {};
    }
    return bytes;
}
} // namespace

auto ScanTrace(std::string_view log) -> TraceScan
{
    TraceScan scan;
    size_t start = 0;
    while (start < log.size())
    {
        auto end = log.find('\n', start);
        const size_t k_Next = end == std::string_view::npos ? log.size() : end + 1;
        if (end == std::string_view::npos)
        {
            end = log.size();
        }
        const auto k_Content = end - start;
        const bool k_Crlf = k_Content > 0 && log[end - 1] == '\r';
        const auto k_Line = Trimmed(log.substr(start, k_Content));
        if (k_Line.size() <= SymbolizeLimits::k_Line)
        {
            constexpr std::string_view k_Header = "agni-trace build-id=";
            TraceFrame frame{start, k_Next, k_Crlf ? "\r\n" : (k_Next > end ? "\n" : ""), 0, 0};
            if (k_Line.starts_with(k_Header))
            {
                const auto k_Id = k_Line.substr(k_Header.size());
                if (k_Id.size() <= 128 && AllHex(k_Id) && scan.m_BuildIds.size() < SymbolizeLimits::k_Frames)
                {
                    scan.m_BuildIds.emplace_back(k_Id);
                }
            }
            else if (ParseFrame(k_Line, frame))
            {
                if (scan.m_Frames.size() < SymbolizeLimits::k_Frames)
                {
                    scan.m_Frames.push_back(frame);
                }
                else
                {
                    scan.m_OverFrames = true;
                }
            }
        }
        start = k_Next;
    }
    return scan;
}

auto RewriteTrace(std::string_view log, const TraceScan& scan, std::string_view symbolizerOutput, bool& resolved)
    -> std::string
{
    resolved = false;
    // LLVM output style: per address, (function, file:line:col) pairs (inlined
    // frames first), then a blank line.
    std::vector<std::vector<std::pair<std::string_view, std::string_view>>> blocks(1);
    size_t start = 0;
    while (start < symbolizerOutput.size() && blocks.size() <= scan.m_Frames.size())
    {
        const auto k_End = symbolizerOutput.find('\n', start);
        const auto k_Line = Trimmed(
            symbolizerOutput.substr(start, k_End == std::string_view::npos ? std::string_view::npos : k_End - start));
        start = k_End == std::string_view::npos ? symbolizerOutput.size() : k_End + 1;
        if (k_Line.empty())
        {
            if (!blocks.back().empty())
            {
                blocks.emplace_back();
            }
            continue;
        }
        if (start >= symbolizerOutput.size())
        {
            break;
        }
        const auto k_After = symbolizerOutput.find('\n', start);
        const auto k_Location = Trimmed(symbolizerOutput.substr(
            start, k_After == std::string_view::npos ? std::string_view::npos : k_After - start));
        start = k_After == std::string_view::npos ? symbolizerOutput.size() : k_After + 1;
        if (k_Location.empty())
        {
            // Blank line ends this frame's block; an empty location is not usable.
            blocks.emplace_back();
            continue;
        }
        if (blocks.back().size() < SymbolizeLimits::k_Inlined)
        {
            blocks.back().emplace_back(k_Line, k_Location);
        }
    }
    std::string rewritten;
    size_t copied = 0;
    size_t number = 0;
    bool stopped = false;
    bool located = false;
    for (size_t f = 0; f < scan.m_Frames.size(); ++f)
    {
        const auto& frame = scan.m_Frames[f];
        if (frame.m_Index == 0)
        { // a new trace: numbering restarts, main not seen yet
            number = 0;
            stopped = false;
        }
        rewritten.append(log.substr(copied, frame.m_Begin - copied));
        copied = frame.m_Begin;
        if (f >= blocks.size())
        {
            continue; // no symbolizer answer: the raw line stays
        }
        std::string text;
        bool known = false;
        bool entry = false;
        for (const auto& [k_Function, k_Location] : blocks[f])
        {
            if (k_Function == "??" && k_Location.starts_with("??"))
            {
                continue;
            }
            known = true;
            const auto k_Name = DisplayName(k_Function);
            if (stopped || k_Location.starts_with("??") || LineZero(k_Location))
            {
                continue; // runtime glue / CRT / libc frames, or past the Crux entry
                          // point
            }
            text += "  #" + std::to_string(number++) + ' ' + k_Name + " at " + std::string(k_Location) +
                    std::string(frame.m_Ending.empty() ? std::string_view("\n") : frame.m_Ending);
            entry = entry || k_Name == "main" || k_Name == "main::main";
            located = true;
        }
        stopped = stopped || entry;
        if (!known)
        {
            continue; // unresolved: the raw line stays
        }
        resolved = true;
        if (!text.empty() && frame.m_Ending.empty())
        {
            text.pop_back(); // the log's last line had no line break
        }
        rewritten += text;
        copied = frame.m_End;
    }
    if (!located)
    {
        // Names but no file:line anywhere (an unstripped --release ELF: `<fn>` +
        // `??:0:0` per frame): dropping the name-only frames would delete the whole
        // trace. Leave it raw, so the caller warns that there is no debug info
        // (D520, D526).
        resolved = false;
        return std::string(log);
    }
    rewritten.append(log.substr(copied));
    return rewritten;
}

auto ExecutableBuildId(std::string_view image) -> std::string
{
    const Reader k_Reader{image};
    if (image.starts_with("MZ"))
    {
        return PeBuildId(k_Reader);
    }
    if (image.starts_with("\x7f"
                          "ELF"))
    {
        return ElfBuildId(k_Reader);
    }
    return {};
}

auto SymbolizeLog(const Fs::path& executable, const std::string& log, std::string& warning) -> std::string
{
    const auto k_Scan = ScanTrace(log);
    if (k_Scan.m_Frames.empty())
    {
        return log;
    }
    // D525: a log from another build would name the wrong lines; leave it raw.
    const auto k_Image = ReadImage(executable);
    if (k_Image.empty())
    {
        warning = "cannot read " + executable.string() + "; frames left raw";
        return log;
    }
    const auto k_Id = ExecutableBuildId(k_Image);
    for (const auto& logged : k_Scan.m_BuildIds)
    {
        if (!k_Id.empty() && !logged.empty() && logged != k_Id)
        {
            warning =
                "build id mismatch: the trace is from another build of " + executable.string() + "; frames left raw";
            return log;
        }
    }
    // Test-only (D528): AGNI_INTERNAL_SYMBOLIZER names a fake symbolizer
    // (hanging, chatty, failing) and AGNI_INTERNAL_SYMBOLIZER_TIMEOUT_MS can only
    // lower the wall-time bound, so the timeout and output bounds are testable
    // without a 30 s wait. The override is clamped to >= 1 ms: process() reads 0
    // as "no timeout", so a 0 override would remove the bound (D529).
    std::string symbolizer = NativeTools::Symbolizer().string();
    if (auto fake = TryEnvironmentValue("AGNI_INTERNAL_SYMBOLIZER"); fake && *fake)
    {
        symbolizer = **fake;
    }
    const auto k_TimeoutMs = static_cast<unsigned>(
        std::max<size_t>(1, ReadLoweredLimit("AGNI_INTERNAL_SYMBOLIZER_TIMEOUT_MS", SymbolizeLimits::k_TimeoutMs)));
    std::error_code fileEc;
    if (symbolizer.empty() || symbolizer.ends_with("-NOTFOUND") || !Fs::is_regular_file(symbolizer, fileEc) || fileEc)
    {
        warning = "no llvm-symbolizer configured; frames left raw";
        return log;
    }
    // --relativenames: DWARF paths without the compile directory (the remapped
    // source path, as the panic line prints it, D523).
    std::vector<std::string> command{symbolizer, "--obj=" + executable.string(), "--relativenames"};
#ifdef _WIN32
    command.emplace_back("--relative-address"); // PE frames are RVAs; ELF ones are file vaddrs
#endif
    char buffer[24];
    for (const auto& frame : k_Scan.m_Frames)
    {
        // A return address points past the call: look up the call instruction
        // itself.
        const auto [k_End, k_Error] = std::to_chars(buffer, buffer + sizeof(buffer), frame.m_Address - 1, 16);
        (void)k_Error;
        command.push_back("0x" + std::string(buffer, k_End));
    }
    const auto k_Proc = Agni::TryCaptureProcess(command, SymbolizeLimits::k_SymbolizerOutput, false, k_TimeoutMs);
    if (!k_Proc)
    {
        warning = k_Proc.error() + "; frames left raw";
        return log;
    }
    const ProcessOutput& result = *k_Proc;
    if (result.m_ExitCode != 0)
    {
        warning = "llvm-symbolizer failed; frames left raw";
        return log;
    }
    if (result.m_Truncated)
    {
        warning = "llvm-symbolizer output over " + std::to_string(SymbolizeLimits::k_SymbolizerOutput >> 20U) +
                  " MiB; frames left raw";
        return log;
    }
    bool resolved = false;
    auto rewritten = RewriteTrace(log, k_Scan, result.m_Out, resolved);
    if (!resolved)
    {
        // D520: say why nothing changed (a --release build has no debug info by
        // default).
        warning = "no debug info in " + executable.string() + "; frames left raw (build with --debug)";
        return log;
    }
    if (k_Scan.m_OverFrames)
    {
        warning = "over " + std::to_string(SymbolizeLimits::k_Frames) + " frames; the rest left raw";
    }
    return rewritten;
}
} // namespace Agni::Cli
