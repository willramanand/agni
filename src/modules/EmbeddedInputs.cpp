#include "modules/EmbeddedInputs.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <filesystem>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "base/Cancellation.hpp"
#include "diagnostics/Diagnostic.hpp"
#include "diagnostics/Recovery.hpp"
#include "model/Annotation.hpp"
#include "model/Arena.hpp"
#include "model/Ast.hpp"
#include "model/Module.hpp"
#include "model/Unit.hpp"
#include "modules/InputLog.hpp"
#include "modules/PathScope.hpp"
#include "platform/Files.hpp"
#include "source/FilesystemProbe.hpp"
#include "source/InputProbe.hpp"
#include "source/PackagePlan.hpp"
#include "source/ShippedStd.hpp"
#include "source/SourceFile.hpp"
#include "source/SourceLimits.hpp"
#include "source/Span.hpp"
#include "Utf8.h"

namespace Agni::ModulesInternal
{
namespace Fs = std::filesystem;
namespace
{
// The shipped library and each package have distinct confinement roots.
[[nodiscard]]
auto EmbedRoot(const Unit& unit, const Fs::path& moduleRoot, const SourcePlan* sourcePlan) -> Fs::path
{
    if (unit.m_ShippedStd && !ShippedStdRoot().empty())
    {
        return ShippedStdRoot();
    }
    if (sourcePlan && !unit.m_PackageId.empty())
    {
        return sourcePlan->m_Packages.at(unit.m_PackageId).m_Root;
    }
    return moduleRoot;
}

// Reject Windows device names on every host for portable input resolution.
[[nodiscard]]
auto DeviceName(std::string_view component) -> bool
{
    auto stem = component.substr(0, component.find('.'));
    while (!stem.empty() && stem.back() == ' ')
    {
        stem.remove_suffix(1);
    }
    std::string upper;
    for (const char k_C : stem)
    {
        upper += k_C >= 'a' && k_C <= 'z' ? static_cast<char>(k_C - 'a' + 'A') : k_C;
    }
    static constexpr std::array<std::string_view, 6> k_Fixed = {"CON", "PRN", "AUX", "NUL", "CONIN$", "CONOUT$"};
    if (std::find(k_Fixed.begin(), k_Fixed.end(), upper) != k_Fixed.end())
    {
        return true;
    }
    if (upper.size() < 4 || (!upper.starts_with("COM") && !upper.starts_with("LPT")))
    {
        return false;
    }
    const auto k_Digit = std::string_view(upper).substr(3);
    return (k_Digit.size() == 1 && k_Digit[0] >= '0' && k_Digit[0] <= '9') || k_Digit == "\xC2\xB9" ||
           k_Digit == "\xC2\xB2" || k_Digit == "\xC2\xB3";
}

void FailEmbed(Source& source, std::string code, std::string message, Span span)
{
    RecordFailure(source, Diagnostic{std::move(code), std::move(message), span, source.Locate(span)});
}

[[nodiscard]]
auto ValidateEmbedPath(Source& source, const std::string& spelled, const std::string& written, Span span) -> bool
{
    const auto k_Refuse = [&](const std::string& why)
    {
        FailEmbed(source, "E0890", spelled + " path '" + written + "' refused: " + why, span);
        return false;
    };
    if (written.empty())
    {
        return k_Refuse("the path is empty");
    }
    for (const char k_C : written)
    {
        const auto k_Byte = static_cast<unsigned char>(k_C);
        if (k_Byte < 0x20 || k_Byte == 0x7f)
        {
            return k_Refuse("control character in the path");
        }
        if (k_C == '\\')
        {
            return k_Refuse("use '/' separators ('\\' is not portable)");
        }
        if (k_C == ':')
        {
            return k_Refuse("':' (drive, stream or device syntax) is not allowed");
        }
    }
    if (written.front() == '/')
    {
        return k_Refuse("absolute path; embed paths are relative to the source file");
    }
    size_t at = 0;
    while (at <= written.size())
    {
        const size_t k_End = std::min(written.find('/', at), written.size());
        const auto k_Component = std::string_view(written).substr(at, k_End - at);
        if (k_Component.empty())
        {
            return k_Refuse("empty path component");
        }
        if (k_Component != "." && k_Component != ".." && (k_Component.back() == '.' || k_Component.back() == ' '))
        {
            return k_Refuse("a component ends with '.' or a space");
        }
        if (DeviceName(k_Component))
        {
            return k_Refuse("'" + std::string(k_Component) + "' is a reserved device name");
        }
        at = k_End + 1;
    }
    return true;
}

[[nodiscard]]
auto Utf8Path(std::string_view written) -> Fs::path
{
    std::u8string text;
    text.reserve(written.size());
    for (const char k_C : written)
    {
        text.push_back(static_cast<char8_t>(static_cast<unsigned char>(k_C)));
    }
    return Fs::path(text);
}

[[nodiscard]]
auto ValidateUtf8(std::string_view text) -> AgniUtf8Validation
{
    AgniUtf8Validation result{1, 0, 0};
    while (result.error_offset < text.size())
    {
        if (static_cast<unsigned char>(text[result.error_offset]) < 0x80U)
        {
            ++result.error_offset;
            ++result.scalar_count;
            continue;
        }
        const size_t k_Remaining = std::min<size_t>(4U, text.size() - result.error_offset);
        std::array<unsigned char, 4> bytes{};
        for (size_t i = 0; i < k_Remaining; ++i)
        {
            bytes[i] = static_cast<unsigned char>(text[result.error_offset + i]);
        }
        const AgniUtf8Scalar k_Scalar = agni_utf8_decode(bytes.data(), k_Remaining);
        if (k_Scalar.width == 0)
        {
            result.valid = 0;
            return result;
        }
        result.error_offset += k_Scalar.width;
        ++result.scalar_count;
    }
    return result;
}

[[nodiscard]]
auto EmbedFile(Unit& unit, Expr& e, const Fs::path& moduleRoot, const SourcePlan* sourcePlan,
               std::vector<InputProbe>& inputLog) -> bool
{
    auto& source = *unit.m_Source;
    const std::string k_Written = e.m_Text;
    const std::string k_Spelled = e.m_Literal == Expr::Literal::Bytes ? "@build::embed" : "@build::embed_text";
    constexpr const char* k_OutOfRootHint =
        "; declare the embed in the package that owns the file and export a public constant or accessor";
    const auto k_Refuse = [&](const std::string& why)
    {
        FailEmbed(source, "E0890", k_Spelled + " path '" + k_Written + "' refused: " + why, e.m_Span);
        return false;
    };
    if (!ValidateEmbedPath(source, k_Spelled, k_Written, e.m_Span))
    {
        return false;
    }
    std::error_code error;
    const auto k_Allowed = Fs::canonical(EmbedRoot(unit, moduleRoot, sourcePlan), error);
    if (error)
    {
        FailEmbed(source, "E0891", "cannot resolve the package root for " + k_Spelled, e.m_Span);
        return false;
    }
    const auto k_Joined = Fs::path(source.m_Path).parent_path() / Utf8Path(k_Written);
    const auto k_Path = Fs::canonical(k_Joined, error);
    if (error)
    {
        // A missing target outside the root is an escape, not "not found": the
        // package root bound holds before existence, so a path cannot probe files
        // outside it.
        std::error_code lexical;
        const auto k_Weak = Fs::weakly_canonical(k_Joined, lexical);
        if (!lexical && !WithinRoot(k_Weak, k_Allowed))
        {
            return k_Refuse(std::string("it resolves outside the package root") + k_OutOfRootHint);
        }
        FailEmbed(source, "E0891", "cannot find file '" + k_Written + "' for " + k_Spelled, e.m_Span);
        return false;
    }
    RecordProbe(inputLog, InputProbe::Kind::Canonical, k_Joined, ProbePathBytes(k_Path));
    if (!WithinRoot(k_Path, k_Allowed))
    {
        return k_Refuse(std::string("it resolves outside the package root (symlink or junction escape)") +
                        k_OutOfRootHint);
    }
    const bool k_Regular = Fs::is_regular_file(k_Path, error);
    RecordProbe(inputLog, InputProbe::Kind::Regular, k_Path, k_Regular && !error);
    if (error || !k_Regular)
    {
        FailEmbed(source, "E0891", "'" + k_Written + "' is not a regular file (" + k_Spelled + ")", e.m_Span);
        return false;
    }
    InternalRaceHook("AGNI_INTERNAL_EMBED_RACE");
    // HX1.7 (L1346 / L1348, D-C331): the read re-checks the opened handle, so a
    // link swapped in after the checks above is refused, and so is a hard link.
    auto read = ReadBoundedConfined(k_Path, EmbedSizeLimit(), k_Allowed);
    if (read.m_Status == BoundedRead::Status::Outside)
    {
        return k_Refuse(std::string("it resolves outside the package root (a link swapped in after the check)") +
                        k_OutOfRootHint);
    }
    if (read.m_Status == BoundedRead::Status::HardLink)
    {
        return k_Refuse("the file has more than one name (hard link)");
    }
    if (read.m_Status == BoundedRead::Status::TooLarge)
    {
        FailEmbed(source, "E0892",
                  "'" + k_Written + "' exceeds the embed limit of " + std::to_string(EmbedSizeLimit()) + " bytes (" +
                      k_Spelled + ")",
                  e.m_Span);
        return false;
    }
    if (read.m_Status != BoundedRead::Status::Ok)
    {
        FailEmbed(source, "E0891", "cannot read '" + k_Written + "' (" + k_Spelled + ")", e.m_Span);
        return false;
    }
    if (e.m_Literal == Expr::Literal::Text)
    {
        const auto k_Validation = ValidateUtf8(read.m_Text);
        if (!k_Validation.valid)
        {
            FailEmbed(source, "E0894",
                      "'" + k_Written + "' is not valid UTF-8 (byte " + std::to_string(k_Validation.error_offset) +
                          "); use @build::embed for bytes",
                      e.m_Span);
            return false;
        }
    }
    unit.m_Embedded.push_back({k_Path.string(), read.m_Text});
    e.m_Text = std::move(read.m_Text);
    e.m_EmbedPending = false;
    return true;
}

[[nodiscard]]
auto EmbedDir(Unit& unit, Expr& e, const Fs::path& moduleRoot, const SourcePlan* sourcePlan,
              std::vector<InputProbe>& inputLog) -> bool
{
    auto& source = *unit.m_Source;
    const std::string k_Written = e.m_Text;
    const std::string k_Spelled = "@build::embed_dir";
    const auto k_Refuse = [&](const std::string& why)
    {
        FailEmbed(source, "E0890", k_Spelled + " path '" + k_Written + "' refused: " + why, e.m_Span);
        return false;
    };
    if (!ValidateEmbedPath(source, k_Spelled, k_Written, e.m_Span))
    {
        return false;
    }
    std::error_code error;
    const auto k_Allowed = Fs::canonical(EmbedRoot(unit, moduleRoot, sourcePlan), error);
    if (error)
    {
        FailEmbed(source, "E0891", "cannot resolve the package root for " + k_Spelled, e.m_Span);
        return false;
    }
    const auto k_Joined = Fs::path(source.m_Path).parent_path() / Utf8Path(k_Written);
    const auto k_DirPath = Fs::canonical(k_Joined, error);
    if (error)
    {
        std::error_code lexical;
        const auto k_Weak = Fs::weakly_canonical(k_Joined, lexical);
        if (!lexical && !WithinRoot(k_Weak, k_Allowed))
        {
            return k_Refuse("it resolves outside the package root");
        }
        FailEmbed(source, "E0891", "cannot find directory '" + k_Written + "' for " + k_Spelled, e.m_Span);
        return false;
    }
    RecordProbe(inputLog, InputProbe::Kind::Canonical, k_Joined, ProbePathBytes(k_DirPath));
    if (!WithinRoot(k_DirPath, k_Allowed))
    {
        return k_Refuse("it resolves outside the package root (symlink or junction escape)");
    }
    const bool k_IsDir = Fs::is_directory(k_DirPath, error);
    RecordProbe(inputLog, InputProbe::Kind::Directory, k_DirPath, k_IsDir && !error);
    if (error || !k_IsDir)
    {
        FailEmbed(source, "E0891", "'" + k_Written + "' is not a directory (" + k_Spelled + ")", e.m_Span);
        return false;
    }
    struct CollectedEntry
    {
        std::string m_RelPath;
        std::string m_CanonPath;
        std::string m_Bytes;
    };
    std::set<std::string> visitedDirs;
    visitedDirs.insert(ProbePathBytes(k_DirPath));
    std::vector<CollectedEntry> collected;
    size_t totalBytes = 0;
    const size_t k_MaxFiles = EmbedDirFileLimit();
    const size_t k_MaxTotal = EmbedDirSizeLimit();
    const size_t k_MaxFile = EmbedSizeLimit();
    const auto k_MsgSpelled = [&](const auto&... parts)
    {
        std::string out;
        (out.append(parts), ...);
        out.append(" (");
        out.append(k_Spelled);
        out.push_back(')');
        return out;
    };
    auto walk = [&](auto& self, const Fs::path& curDir, const std::string& relPrefix) -> bool
    {
        RecordProbe(inputLog, InputProbe::Kind::DirListing, curDir, DirectoryListingProbe(curDir));
        std::error_code dirEc;
        Fs::directory_iterator it(curDir, dirEc);
        if (dirEc)
        {
            FailEmbed(source, "E0891", "cannot read directory '" + k_Written + "' (" + k_Spelled + ")", e.m_Span);
            return false;
        }
        std::vector<std::pair<std::string, Fs::path>> children;
        for (; it != Fs::directory_iterator(); it.increment(dirEc))
        {
            if (dirEc)
            {
                FailEmbed(source, "E0891", k_MsgSpelled("cannot read directory '", k_Written, "'"), e.m_Span);
                return false;
            }
            const auto k_EntryPath = it->path();
            const std::string k_Name = ProbePathBytes(k_EntryPath.filename());
            const auto k_Utf8 = ValidateUtf8(k_Name);
            if (!k_Utf8.valid)
            {
                return k_Refuse("entry filename is not valid UTF-8");
            }
            for (const char k_C : k_Name)
            {
                const auto k_Byte = static_cast<unsigned char>(k_C);
                if (k_Byte < 0x20 || k_Byte == 0x7f || k_C == '/')
                {
                    return k_Refuse("invalid character in entry filename '" + k_Name + "'");
                }
            }
            children.emplace_back(k_Name, k_EntryPath);
        }
        std::sort(children.begin(), children.end(),
                  [](const auto& a, const auto& b)
                  {
                      return a.first < b.first;
                  });
        for (const auto& [k_Name, k_EntryPath] : children)
        {
            const std::string k_Rel = relPrefix + k_Name;
            std::error_code ce;
            const auto k_Canon = Fs::canonical(k_EntryPath, ce);
            RecordProbe(inputLog, InputProbe::Kind::Canonical, k_EntryPath,
                        ce ? std::string("!") : ProbePathBytes(k_Canon));
            if (ce)
            {
                FailEmbed(source, "E0891", k_MsgSpelled("cannot resolve '", k_Rel, "'"), e.m_Span);
                return false;
            }
            if (!WithinRoot(k_Canon, k_Allowed))
            {
                return k_Refuse("'" + k_Rel + "' resolves outside the package root (symlink or junction escape)");
            }
            std::error_code stEc;
            const bool k_ChildDir = Fs::is_directory(k_Canon, stEc);
            if (!stEc && k_ChildDir)
            {
                const std::string k_Key = ProbePathBytes(k_Canon);
                if (!visitedDirs.insert(k_Key).second)
                {
                    return k_Refuse("symlink cycle at '" + k_Rel + "'");
                }
                if (!self(self, k_Canon, k_Rel + "/"))
                {
                    return false;
                }
                continue;
            }
            const bool k_ChildReg = Fs::is_regular_file(k_Canon, stEc);
            if (stEc || !k_ChildReg)
            {
                FailEmbed(source, "E0891", k_MsgSpelled("'", k_Rel, "' is not a regular file or directory"), e.m_Span);
                return false;
            }
            if (collected.size() >= k_MaxFiles)
            {
                FailEmbed(source, "E0892",
                          k_MsgSpelled("'", k_Written, "' exceeds the embed_dir file limit of ",
                                       std::to_string(k_MaxFiles), " files"),
                          e.m_Span);
                return false;
            }
            auto read = ReadBoundedConfined(k_Canon, k_MaxFile, k_Allowed);
            if (read.m_Status == BoundedRead::Status::Outside)
            {
                return k_Refuse("'" + k_Rel +
                                "' resolves outside the package root (a link swapped in after the "
                                "check)");
            }
            if (read.m_Status == BoundedRead::Status::HardLink)
            {
                return k_Refuse("'" + k_Rel + "' has more than one name (hard link)");
            }
            if (read.m_Status == BoundedRead::Status::TooLarge)
            {
                FailEmbed(
                    source, "E0892",
                    k_MsgSpelled("'", k_Rel, "' exceeds the embed limit of ", std::to_string(k_MaxFile), " bytes"),
                    e.m_Span);
                return false;
            }
            if (read.m_Status != BoundedRead::Status::Ok)
            {
                FailEmbed(source, "E0891", k_MsgSpelled("cannot read '", k_Rel, "'"), e.m_Span);
                return false;
            }
            if (read.m_Text.size() > k_MaxTotal - totalBytes)
            {
                FailEmbed(source, "E0892",
                          k_MsgSpelled("'", k_Written, "' exceeds the embed_dir limit of ", std::to_string(k_MaxTotal),
                                       " bytes"),
                          e.m_Span);
                return false;
            }
            totalBytes += read.m_Text.size();
            collected.push_back({k_Rel, k_Canon.string(), std::move(read.m_Text)});
        }
        return true;
    };
    if (!walk(walk, k_DirPath, ""))
    {
        return false;
    }
    std::sort(collected.begin(), collected.end(),
              [](const auto& a, const auto& b)
              {
                  return a.m_RelPath < b.m_RelPath;
              });
    e.m_Args.clear();
    e.m_Args.reserve(collected.size() * 2);
    for (auto& item : collected)
    {
        unit.m_Embedded.push_back({item.m_CanonPath, item.m_Bytes});
        auto pathExpr = MakeExpr();
        pathExpr->m_Kind = Expr::Kind::Integer;
        pathExpr->m_Literal = Expr::Literal::Text;
        pathExpr->m_Text = std::move(item.m_RelPath);
        pathExpr->m_Span = e.m_Span;
        auto bytesExpr = MakeExpr();
        bytesExpr->m_Kind = Expr::Kind::Integer;
        bytesExpr->m_Literal = Expr::Literal::Bytes;
        bytesExpr->m_Text = std::move(item.m_Bytes);
        bytesExpr->m_Span = e.m_Span;
        e.m_Args.push_back(std::move(pathExpr));
        e.m_Args.push_back(std::move(bytesExpr));
    }
    e.m_Text.clear();
    e.m_EmbedPending = false;
    return true;
}

} // namespace
auto ResolveEmbeds(Unit& unit, const Fs::path& moduleRoot, const SourcePlan* sourcePlan,
                   std::vector<InputProbe>& inputLog) -> LoadOutcome
{
    const AstArenaScope k_ArenaScope(EnsureArena(unit.m_Module).get());
    auto& source = *unit.m_Source;
    for (const auto& site : unit.m_Module.m_Embeds)
    {
        auto& e = *site.m_Node;
        if (!e.m_EmbedPending)
        {
            continue;
        }
        if (PollCancellationNonThrowing())
        {
            return LoadOutcome::Cancelled;
        }
        const auto k_Before = LastFailure().m_Count;
        const bool k_Resolved = e.m_Literal == Expr::Literal::DirEntries
                                    ? EmbedDir(unit, e, moduleRoot, sourcePlan, inputLog)
                                    : EmbedFile(unit, e, moduleRoot, sourcePlan, inputLog);
        if (!k_Resolved)
        {
            const auto k_Mark = LastFailure();
            if (k_Mark.m_Count == k_Before || k_Mark.m_Source != &source || source.m_Diagnostics.empty() ||
                source.m_Diagnostics.back().m_Code == "E0002")
            {
                return LoadOutcome::Stopped;
            }
            if (const size_t k_Limit = ErrorLimit(); k_Limit != 0 && source.m_Diagnostics.size() >= k_Limit)
            {
                FailEmbed(source, "E0002", ErrorLimitNote(k_Limit), source.m_Diagnostics.back().m_Span);
                return LoadOutcome::Stopped;
            }
            e.m_EmbedPending = false; // reported; checked on as empty content
            e.m_Text.clear();
            e.m_Args.clear();
        }
    }
    return LoadOutcome::Ok;
}

} // namespace Agni::ModulesInternal
