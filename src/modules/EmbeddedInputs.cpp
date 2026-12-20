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

#include "diagnostics/recovery.h"
#include "model/annotation.h"
#include "model/arena.h"
#include "model/ast.h"
#include "model/module.h"
#include "model/unit.h"
#include "modules/InputLog.hpp"
#include "modules/path_scope.h"
#include "platform/files.h"
#include "source/filesystem_probe.h"
#include "source/input_probe.h"
#include "source/package_plan.h"
#include "source/shipped_std.h"
#include "source/source_file.h"
#include "source/source_limits.h"
#include "source/span.h"
#include "utf8.h"

namespace crux::modules_internal
{
namespace fs = std::filesystem;
namespace
{
// The shipped library and each package have distinct confinement roots.
[[nodiscard]]
auto EmbedRoot(const Unit& unit, const fs::path& moduleRoot, const SourcePlan* sourcePlan) -> fs::path
{
    if (unit.shipped_std && !shipped_std_root().empty())
    {
        return shipped_std_root();
    }
    if (sourcePlan && !unit.package_id.empty())
    {
        return sourcePlan->packages.at(unit.package_id).root;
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
    for (char c : stem)
    {
        upper += c >= 'a' && c <= 'z' ? static_cast<char>(c - 'a' + 'A') : c;
    }
    static constexpr std::array<std::string_view, 6> kFixed = {"CON", "PRN", "AUX", "NUL", "CONIN$", "CONOUT$"};
    if (std::find(kFixed.begin(), kFixed.end(), upper) != kFixed.end())
    {
        return true;
    }
    if (upper.size() < 4 || (!upper.starts_with("COM") && !upper.starts_with("LPT")))
    {
        return false;
    }
    const auto digit = std::string_view(upper).substr(3);
    return (digit.size() == 1 && digit[0] >= '0' && digit[0] <= '9') || digit == "\xC2\xB9" || digit == "\xC2\xB2" ||
           digit == "\xC2\xB3";
}

void ValidateEmbedPath(Source& source, const std::string& spelled, const std::string& written, Span span)
{
    const auto refuse = [&](const std::string& why)
    {
        source.fail("E0890", spelled + " path '" + written + "' refused: " + why, span);
    };
    if (written.empty())
    {
        refuse("the path is empty");
    }
    for (const char c : written)
    {
        const auto byte = static_cast<unsigned char>(c);
        if (byte < 0x20 || byte == 0x7f)
        {
            refuse("control character in the path");
        }
        if (c == '\\')
        {
            refuse("use '/' separators ('\\' is not portable)");
        }
        if (c == ':')
        {
            refuse("':' (drive, stream or device syntax) is not allowed");
        }
    }
    if (written.front() == '/')
    {
        refuse("absolute path; embed paths are relative to the source file");
    }
    size_t at = 0;
    while (at <= written.size())
    {
        const size_t end = std::min(written.find('/', at), written.size());
        const auto component = std::string_view(written).substr(at, end - at);
        if (component.empty())
        {
            refuse("empty path component");
        }
        if (component != "." && component != ".." && (component.back() == '.' || component.back() == ' '))
        {
            refuse("a component ends with '.' or a space");
        }
        if (DeviceName(component))
        {
            refuse("'" + std::string(component) + "' is a reserved device name");
        }
        at = end + 1;
    }
}

void EmbedFile(Unit& unit, Expr& e, const fs::path& moduleRoot, const SourcePlan* sourcePlan,
               std::vector<InputProbe>& inputLog)
{
    auto& source = *unit.source;
    const std::string written = e.text;
    const std::string spelled = e.literal == Expr::Literal::Bytes ? "@build::embed" : "@build::embed_text";
    const auto refuse = [&](const std::string& why)
    {
        source.fail("E0890", spelled + " path '" + written + "' refused: " + why, e.span);
    };
    ValidateEmbedPath(source, spelled, written, e.span);
    std::error_code error;
    const auto allowed = fs::canonical(EmbedRoot(unit, moduleRoot, sourcePlan), error);
    if (error)
    {
        source.fail("E0891", "cannot resolve the package root for " + spelled, e.span);
    }
    const auto joined = fs::path(source.path).parent_path() /
                        fs::path(std::u8string(reinterpret_cast<const char8_t*>(written.data()), written.size()));
    const auto path = fs::canonical(joined, error);
    if (error)
    {
        // A missing target outside the root is an escape, not "not found": the
        // package root bound holds before existence, so a path cannot probe files
        // outside it.
        std::error_code lexical;
        const auto weak = fs::weakly_canonical(joined, lexical);
        if (!lexical && !WithinRoot(weak, allowed))
        {
            refuse("it resolves outside the package root");
        }
        source.fail("E0891", "cannot find file '" + written + "' for " + spelled, e.span);
    }
    RecordProbe(inputLog, InputProbe::Canonical, joined, ProbePathBytes(path));
    if (!WithinRoot(path, allowed))
    {
        refuse("it resolves outside the package root (symlink or junction escape)");
    }
    const bool regular = fs::is_regular_file(path, error);
    RecordProbe(inputLog, InputProbe::Regular, path, regular && !error);
    if (error || !regular)
    {
        source.fail("E0891", "'" + written + "' is not a regular file (" + spelled + ")", e.span);
    }
    InternalRaceHook("AGNI_INTERNAL_EMBED_RACE");
    // HX1.7 (L1346 / L1348, D-C331): the read re-checks the opened handle, so a
    // link swapped in after the checks above is refused, and so is a hard link.
    auto read = ReadBoundedConfined(path, embed_size_limit(), allowed);
    if (read.status == BoundedRead::kOutside)
    {
        refuse("it resolves outside the package root (a link swapped in after the "
               "check)");
    }
    if (read.status == BoundedRead::kHardLink)
    {
        refuse("the file has more than one name (hard link)");
    }
    if (read.status == BoundedRead::kTooLarge)
    {
        source.fail("E0892",
                    "'" + written + "' exceeds the embed limit of " + std::to_string(embed_size_limit()) + " bytes (" +
                        spelled + ")",
                    e.span);
    }
    if (read.status != BoundedRead::kOk)
    {
        source.fail("E0891", "cannot read '" + written + "' (" + spelled + ")", e.span);
    }
    if (e.literal == Expr::Literal::Text)
    {
        const auto validation =
            crux_utf8_validate(reinterpret_cast<const unsigned char*>(read.text.data()), read.text.size());
        if (!validation.valid)
        {
            source.fail("E0894",
                        "'" + written + "' is not valid UTF-8 (byte " + std::to_string(validation.error_offset) +
                            "); use @build::embed for bytes",
                        e.span);
        }
    }
    unit.embedded.push_back({path.string(), read.text});
    e.text = std::move(read.text);
    e.embed_pending = false;
}

void EmbedDir(Unit& unit, Expr& e, const fs::path& moduleRoot, const SourcePlan* sourcePlan,
              std::vector<InputProbe>& inputLog)
{
    auto& source = *unit.source;
    const std::string written = e.text;
    const std::string spelled = "@build::embed_dir";
    const auto refuse = [&](const std::string& why)
    {
        source.fail("E0890", spelled + " path '" + written + "' refused: " + why, e.span);
    };
    ValidateEmbedPath(source, spelled, written, e.span);
    std::error_code error;
    const auto allowed = fs::canonical(EmbedRoot(unit, moduleRoot, sourcePlan), error);
    if (error)
    {
        source.fail("E0891", "cannot resolve the package root for " + spelled, e.span);
    }
    const auto joined = fs::path(source.path).parent_path() /
                        fs::path(std::u8string(reinterpret_cast<const char8_t*>(written.data()), written.size()));
    const auto dir_path = fs::canonical(joined, error);
    if (error)
    {
        std::error_code lexical;
        const auto weak = fs::weakly_canonical(joined, lexical);
        if (!lexical && !WithinRoot(weak, allowed))
        {
            refuse("it resolves outside the package root");
        }
        source.fail("E0891", "cannot find directory '" + written + "' for " + spelled, e.span);
    }
    RecordProbe(inputLog, InputProbe::Canonical, joined, ProbePathBytes(dir_path));
    if (!WithinRoot(dir_path, allowed))
    {
        refuse("it resolves outside the package root (symlink or junction escape)");
    }
    const bool is_dir = fs::is_directory(dir_path, error);
    RecordProbe(inputLog, InputProbe::Directory, dir_path, is_dir && !error);
    if (error || !is_dir)
    {
        source.fail("E0891", "'" + written + "' is not a directory (" + spelled + ")", e.span);
    }
    struct CollectedEntry
    {
        std::string rel_path;
        std::string canon_path;
        std::string bytes;
    };
    std::set<std::string> visited_dirs;
    visited_dirs.insert(ProbePathBytes(dir_path));
    std::vector<CollectedEntry> collected;
    size_t total_bytes = 0;
    const size_t max_files = embed_dir_file_limit();
    const size_t max_total = embed_dir_size_limit();
    const size_t max_file = embed_size_limit();
    const auto msg_spelled = [&](const auto&... parts)
    {
        std::string out;
        (out.append(parts), ...);
        out.append(" (");
        out.append(spelled);
        out.push_back(')');
        return out;
    };
    auto walk = [&](auto& self, const fs::path& cur_dir, const std::string& rel_prefix) -> void
    {
        RecordProbe(inputLog, InputProbe::DirListing, cur_dir, DirectoryListingProbe(cur_dir));
        std::error_code dir_ec;
        fs::directory_iterator it(cur_dir, dir_ec);
        if (dir_ec)
        {
            source.fail("E0891", "cannot read directory '" + written + "' (" + spelled + ")", e.span);
        }
        std::vector<std::pair<std::string, fs::path>> children;
        for (; it != fs::directory_iterator(); it.increment(dir_ec))
        {
            if (dir_ec)
            {
                source.fail("E0891", msg_spelled("cannot read directory '", written, "'"), e.span);
            }
            const auto entry_path = it->path();
            const std::string name = ProbePathBytes(entry_path.filename());
            const auto utf8 = crux_utf8_validate(reinterpret_cast<const unsigned char*>(name.data()), name.size());
            if (!utf8.valid)
            {
                refuse("entry filename is not valid UTF-8");
            }
            for (const char c : name)
            {
                const auto byte = static_cast<unsigned char>(c);
                if (byte < 0x20 || byte == 0x7f || c == '/')
                {
                    refuse("invalid character in entry filename '" + name + "'");
                }
            }
            children.emplace_back(name, entry_path);
        }
        std::sort(children.begin(), children.end(),
                  [](const auto& a, const auto& b)
                  {
                      return a.first < b.first;
                  });
        for (const auto& [name, entry_path] : children)
        {
            const std::string rel = rel_prefix + name;
            std::error_code ce;
            const auto canon = fs::canonical(entry_path, ce);
            RecordProbe(inputLog, InputProbe::Canonical, entry_path, ce ? std::string("!") : ProbePathBytes(canon));
            if (ce)
            {
                source.fail("E0891", msg_spelled("cannot resolve '", rel, "'"), e.span);
            }
            if (!WithinRoot(canon, allowed))
            {
                refuse("'" + rel + "' resolves outside the package root (symlink or junction escape)");
            }
            std::error_code st_ec;
            const bool child_dir = fs::is_directory(canon, st_ec);
            if (!st_ec && child_dir)
            {
                const std::string key = ProbePathBytes(canon);
                if (!visited_dirs.insert(key).second)
                {
                    refuse("symlink cycle at '" + rel + "'");
                }
                self(self, canon, rel + "/");
                continue;
            }
            const bool child_reg = fs::is_regular_file(canon, st_ec);
            if (st_ec || !child_reg)
            {
                source.fail("E0891", msg_spelled("'", rel, "' is not a regular file or directory"), e.span);
            }
            if (collected.size() >= max_files)
            {
                source.fail("E0892",
                            msg_spelled("'", written, "' exceeds the embed_dir file limit of ",
                                        std::to_string(max_files), " files"),
                            e.span);
            }
            auto read = ReadBoundedConfined(canon, max_file, allowed);
            if (read.status == BoundedRead::kOutside)
            {
                refuse("'" + rel +
                       "' resolves outside the package root (a link swapped in after the "
                       "check)");
            }
            if (read.status == BoundedRead::kHardLink)
            {
                refuse("'" + rel + "' has more than one name (hard link)");
            }
            if (read.status == BoundedRead::kTooLarge)
            {
                source.fail("E0892",
                            msg_spelled("'", rel, "' exceeds the embed limit of ", std::to_string(max_file), " bytes"),
                            e.span);
            }
            if (read.status != BoundedRead::kOk)
            {
                source.fail("E0891", msg_spelled("cannot read '", rel, "'"), e.span);
            }
            if (read.text.size() > max_total - total_bytes)
            {
                source.fail(
                    "E0892",
                    msg_spelled("'", written, "' exceeds the embed_dir limit of ", std::to_string(max_total), " bytes"),
                    e.span);
            }
            total_bytes += read.text.size();
            collected.push_back({rel, canon.string(), std::move(read.text)});
        }
    };
    walk(walk, dir_path, "");
    std::sort(collected.begin(), collected.end(),
              [](const auto& a, const auto& b)
              {
                  return a.rel_path < b.rel_path;
              });
    e.args.clear();
    e.args.reserve(collected.size() * 2);
    for (auto& item : collected)
    {
        unit.embedded.push_back({item.canon_path, item.bytes});
        auto path_expr = make_expr();
        path_expr->kind = Expr::Integer;
        path_expr->literal = Expr::Literal::Text;
        path_expr->text = std::move(item.rel_path);
        path_expr->span = e.span;
        auto bytes_expr = make_expr();
        bytes_expr->kind = Expr::Integer;
        bytes_expr->literal = Expr::Literal::Bytes;
        bytes_expr->text = std::move(item.bytes);
        bytes_expr->span = e.span;
        e.args.push_back(std::move(path_expr));
        e.args.push_back(std::move(bytes_expr));
    }
    e.text.clear();
    e.embed_pending = false;
}

} // namespace
void ResolveEmbeds(Unit& unit, const fs::path& moduleRoot, const SourcePlan* sourcePlan,
                   std::vector<InputProbe>& inputLog)
{
    AstArenaScope arena_scope(ensure_arena(unit.module).get());
    auto& source = *unit.source;
    for (const auto& site : unit.module.embeds)
    {
        auto& e = *site.node;
        if (!e.embed_pending)
        {
            continue;
        }
        const bool resolved = recover(source,
                                      [&]
                                      {
                                          if (e.literal == Expr::Literal::DirEntries)
                                          {
                                              EmbedDir(unit, e, moduleRoot, sourcePlan, inputLog);
                                          }
                                          else
                                          {
                                              EmbedFile(unit, e, moduleRoot, sourcePlan, inputLog);
                                          }
                                      });
        if (!resolved)
        {
            e.embed_pending = false; // reported; checked on as empty content
            e.text.clear();
            e.args.clear();
        }
    }
}

} // namespace crux::modules_internal
