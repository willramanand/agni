#include "backend/IrFailure.hpp"

#include "platform/Files.hpp"

#include <algorithm>
#include <expected>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>

namespace Agni
{
namespace
{
// Each line of `text`, without its line end.
template <class F>
void EachLine(const std::string& text, F visit)
{
    size_t start = 0;
    while (start < text.size())
    {
        auto end = text.find('\n', start);
        if (end == std::string::npos)
        {
            end = text.size();
        }
        auto line = text.substr(start, end - start);
        if (!line.empty() && line.back() == '\r')
        {
            line.pop_back();
        }
        if (visit(line))
        {
            return;
        }
        start = end + 1;
    }
}
void ReplaceAll(std::string& text, const std::string& from, const std::string& to)
{
    if (from.empty())
    {
        return;
    }
    for (auto at = text.find(from); at != std::string::npos; at = text.find(from, at + to.size()))
    {
        text.replace(at, from.size(), to);
    }
}
} // namespace

auto ParseIrFault(const std::optional<std::string>& value) -> IrFault
{
    if (value == "ir-text")
    {
        return IrFault::Text;
    }
    if (value == "ir-verify")
    {
        return IrFault::Verify;
    }
    if (value == "ir-type")
    {
        return IrFault::Type;
    }
    if (value == "ir-width")
    {
        return IrFault::Width;
    }
    if (value == "sink-mismatch")
    {
        return IrFault::SinkMismatch;
    }
    if (value == "llvm-fatal")
    {
        return IrFault::LlvmFatal;
    }
    if (value == "llvm-fatal-refault")
    {
        return IrFault::LlvmFatalRefault;
    }
    if (value == "llvm-crash")
    {
        return IrFault::LlvmCrash;
    }
    if (value == "llvm-abort")
    {
        return IrFault::LlvmAbort;
    }
    return IrFault::None;
}
void InjectSinkFault(std::string& checkedText, IrFault fault)
{
    if (fault == IrFault::SinkMismatch)
    {
        // A function only the text side has: parses, verifies, and the LlvmSink never builds it.
        checkedText += "define internal void @crux.sink.fault() {\n"
                       "entry:\n"
                       "  ret void\n"
                       "}\n";
    }
}
void InjectIrFault(std::string& ir, IrFault fault)
{
    if (fault == IrFault::Text)
    {
        ir += "crux_internal_ir_fault ir-text\n";
    }
}
auto IrErrorExcerpt(const std::string& diagnostics, const std::string& staged, const std::string& dumpName,
                    size_t limit) -> std::string
{
    std::string excerpt;
    EachLine(diagnostics,
             [&](const std::string& line)
             {
                 if (line.find("error:") == std::string::npos)
                 {
                     return false;
                 }
                 excerpt = line;
                 return true;
             });
    ReplaceAll(excerpt, staged, dumpName);
    auto generic = staged;
    std::replace(generic.begin(), generic.end(), '\\', '/');
    ReplaceAll(excerpt, generic, dumpName);
    for (auto& c : excerpt)
    {
        auto const k_Byte = static_cast<unsigned char>(c);
        if (k_Byte < 0x20 || k_Byte > 0x7e)
        {
            c = '?';
        }
    }
    if (excerpt.size() > limit)
    {
        excerpt.resize(limit);
    }
    return excerpt;
}
auto FailedIrPath(const std::filesystem::path& slot) -> std::filesystem::path
{
    return slot / "failed-module.ll";
}
auto TrySaveFailedIr(const std::filesystem::path& staged, const std::filesystem::path& dump)
    -> std::expected<void, std::string>
{
    return TryPublishFile(staged, dump);
}
} // namespace Agni
