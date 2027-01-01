#include "borrow/Pinning.hpp"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

#include "borrow/Check.hpp"
#include "diagnostics/Diagnostic.hpp"
#include "diagnostics/Recovery.hpp"
#include "model/Program.hpp"
#include "modules/Load.hpp"
#include "sema/CheckProgram.hpp"
#include "source/SourceFile.hpp"
#include "syntax/Lexer.hpp"
#include "syntax/Parser.hpp"
#include "Target.hpp"

namespace Fs = std::filesystem;
using namespace Agni;

namespace
{

auto ReadText(const Fs::path& p) -> std::optional<std::string>
{
    const std::ifstream k_In(p, std::ios::binary);
    if (!k_In)
    {
        return std::nullopt;
    }
    std::ostringstream ss;
    ss << k_In.rdbuf();
    return ss.str();
}

auto JsonEscape(std::string_view s) -> std::string
{
    std::string out;
    out.reserve(s.size() + 8);
    for (const char k_C : s)
    {
        switch (k_C)
        {
        case '\\':
            out += "\\\\";
            break;
        case '"':
            out += "\\\"";
            break;
        case '\n':
            out += "\\n";
            break;
        case '\r':
            out += "\\r";
            break;
        case '\t':
            out += "\\t";
            break;
        default:
            if (static_cast<unsigned char>(k_C) < 0x20)
            {
                char buf[8];
                std::snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned char>(k_C));
                out += buf;
            }
            else
            {
                out += k_C;
            }
            break;
        }
    }
    return out;
}

void EmitDiag(const Diagnostic& d, bool& first)
{
    if (!first)
    {
        std::cout << ',';
    }
    first = false;
    std::string notes;
    if (d.m_Facts)
    {
        for (const auto& orig : d.m_Facts->m_Origin)
        {
            if (!notes.empty())
            {
                notes += "; ";
            }
            notes += orig.m_Message;
        }
    }
    for (const auto& rel : d.m_Related)
    {
        if (!notes.empty())
        {
            notes += "; ";
        }
        notes += rel.second;
    }
    std::string loc;
    if (d.m_Location)
    {
        loc = d.m_Location->m_File + ":" + std::to_string(d.m_Location->m_Start.first);
    }
    std::cout << "{\"code\":\"" << JsonEscape(d.m_Code) << "\""
              << ",\"severity\":\"error\""
              << ",\"loc\":\"" << JsonEscape(loc) << "\""
              << ",\"message\":\"" << JsonEscape(d.m_Message) << "\""
              << ",\"notes\":\"" << JsonEscape(notes) << "\"}";
}

using DiagLocKey = std::tuple<std::string, size_t, size_t, bool, std::string, size_t, size_t, size_t, size_t>;

auto MakeDiagLocKey(const Diagnostic& d) -> DiagLocKey
{
    if (d.m_Location)
    {
        return DiagLocKey{d.m_Code,
                          d.m_Span.m_Start,
                          d.m_Span.m_End,
                          true,
                          d.m_Location->m_File,
                          d.m_Location->m_Start.first,
                          d.m_Location->m_Start.second,
                          d.m_Location->m_End.first,
                          d.m_Location->m_End.second};
    }
    return DiagLocKey{d.m_Code, d.m_Span.m_Start, d.m_Span.m_End, false, {}, 0, 0, 0, 0};
}

void Analyze(Source& entry, Program& program, const Fs::path& srcPath, const TargetDescription& target,
             std::unordered_map<const Source*, size_t>& prePinCounts)
{
    ClearThreadBail();
    std::vector<Token> toks;
    Module mod;
    if (!TryLex(entry, toks) || !TryParse(entry, toks, mod))
    {
        return;
    }
    // Bare filenames have an empty parent_path(); resolve against "." so
    // Fs::canonical in LoadProgram agrees with dot-relative and absolute paths.
    const Fs::path k_Root = srcPath.parent_path().empty() ? Fs::path(".") : srcPath.parent_path();
    program = LoadProgram(entry, std::move(mod), k_Root, nullptr, target);
    if (HasThreadBail())
    {
        ClearThreadBail();
        return;
    }
    Check(program, true);
    if (HasThreadBail())
    {
        ClearThreadBail();
        return;
    }
    uint64_t borrowWork = 0;
    if (!TryCheckBorrows(program, borrowWork) || HasThreadBail())
    {
        ClearThreadBail();
        return;
    }
    for (const auto& u : program.m_Units)
    {
        if (u && u->m_Source)
        {
            prePinCounts[u->m_Source] = u->m_Source->m_Diagnostics.size();
        }
    }
    (void)Pinning::CheckPinning(program, entry);
    ClearThreadBail();
}

} // namespace

// NOLINTNEXTLINE(misc-const-correctness) -- mirrors main(int, char**) argv pointer type
static auto RunProbe(int argc, char** argv) -> int
{
    if (argc < 2)
    {
        std::cerr << "usage: pin_probe [--audit] <file.agni>\n";
        return 2;
    }
    bool runAudit = false;
    Fs::path srcPath;
    for (int i = 1; i < argc; ++i)
    {
        const std::string_view k_Arg(argv[i]);
        if (k_Arg == "--audit")
        {
            runAudit = true;
        }
        else
        {
            srcPath = Fs::path(k_Arg);
        }
    }
    if (srcPath.empty())
    {
        return 2;
    }

    const auto k_Text = ReadText(srcPath);
    if (!k_Text)
    {
        std::fprintf(stderr, "cannot read %s\n", srcPath.string().c_str());
        return 1;
    }
    Source entry{srcPath.string(), *k_Text, {}};
    const TargetDescription k_Target = HostTarget();
    Program program;
    std::unordered_map<const Source*, size_t> prePinCounts;
    Analyze(entry, program, srcPath, k_Target, prePinCounts);

    std::vector<std::string> audit;
    if (runAudit)
    {
        audit = Pinning::AuditFixedMutMethods(program);
    }

    bool firstDiag = true;
    int errorCount = 0;
    std::cout << "{\"diagnostics\":[";
    const auto k_DumpDiag = [&](const Diagnostic& d)
    {
        ++errorCount;
        EmitDiag(d, firstDiag);
    };
    if (program.m_Units.empty())
    {
        for (const auto& d : entry.m_Diagnostics)
        {
            k_DumpDiag(d);
        }
    }
    else
    {
        // Entry is the single authority for pre-pinning diagnostics merged from
        // dependencies. Track (code, span, location) counts so merged dependency
        // diagnostics are not emitted twice (even if SpellItemPaths rewrote the
        // message in entry) while distinct same-text spans are preserved.
        const Source* entrySource = program.m_Units.front() ? program.m_Units.front()->m_Source : &entry;
        std::map<DiagLocKey, size_t> mergedFromEntry;
        if (entrySource)
        {
            for (const auto& d : entrySource->m_Diagnostics)
            {
                ++mergedFromEntry[MakeDiagLocKey(d)];
                k_DumpDiag(d);
            }
        }
        for (size_t i = 1; i < program.m_Units.size(); ++i)
        {
            const auto& u = program.m_Units[i];
            if (!u || !u->m_Source || u->m_Source == entrySource)
            {
                continue;
            }
            const auto k_PreIt = prePinCounts.find(u->m_Source);
            const size_t k_PrePin = k_PreIt != prePinCounts.end() ? k_PreIt->second : u->m_Source->m_Diagnostics.size();
            for (size_t di = 0; di < u->m_Source->m_Diagnostics.size(); ++di)
            {
                const auto& d = u->m_Source->m_Diagnostics[di];
                if (di < k_PrePin)
                {
                    const auto k_Key = MakeDiagLocKey(d);
                    if (const auto k_Match = mergedFromEntry.find(k_Key);
                        k_Match != mergedFromEntry.end() && k_Match->second > 0)
                    {
                        --k_Match->second;
                        continue;
                    }
                }
                k_DumpDiag(d);
            }
        }
    }
    std::cout << "],\"audit\":[";
    for (size_t i = 0; i < audit.size(); ++i)
    {
        if (i != 0)
        {
            std::cout << ',';
        }
        std::cout << "\"" << JsonEscape(audit[i]) << "\"";
    }
    std::cout << "],\"error_count\":" << errorCount << "}\n";
    return errorCount == 0 ? 0 : 1;
}

auto main(int argc, char** argv) -> int
{
    return RunProbe(argc, argv);
}
