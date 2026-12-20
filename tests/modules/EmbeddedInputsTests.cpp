#include "modules/Load.hpp"

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <system_error>

#include "diagnostics/Diagnostic.hpp"
#include "model/Ast.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/Unit.hpp"
#include "modules/SourceProvider.hpp"
#include "source/InputProbe.hpp"
#include "source/SourceFile.hpp"
#include "syntax/Lexer.hpp"
#include "syntax/Parser.hpp"
#include "target.hpp"

namespace
{
namespace Fs = std::filesystem;

struct DiskSources final : Agni::SourceProvider
{
    [[nodiscard]]
    auto Text(const Fs::path&) const noexcept -> const std::string* override
    {
        return nullptr;
    }
};

[[nodiscard]]
auto Write(const Fs::path& path, std::string_view contents) -> bool
{
    std::ofstream file(path, std::ios::binary);
    file << contents;
    file.close();
    return file.good();
}

[[nodiscard]]
auto ParseFixture(Agni::Source& source) -> Agni::Module
{
    auto module = Agni::Parse(source, Agni::Lex(source));
    // Text literals add an implicit standard string view import. Isolate the
    // embed walk from the installed library and its transitive source probes.
    module.m_Imports.clear();
    return module;
}

[[nodiscard]]
auto ReadInputs(const Fs::path& root) -> bool
{
    std::error_code error;
    if (!Fs::create_directories(root / "assets" / "pictures", error))
    {
        return false;
    }
    const std::string k_Binary("a\0b", 3);
    if (!Write(root / "assets" / "z", "last") || !Write(root / "assets" / "pictures" / "logo", k_Binary) ||
        !Write(root / "assets" / "a", "first"))
    {
        return false;
    }
    Agni::Source entry{(root / "main.agni").string(),
                       R"(module app;
           fn read() {
               let bytes = @build::embed("assets/pictures/logo");
               let dir = @build::embed_dir("assets");
           })",
                       {}};
    if (!entry.TryValidate())
    {
        return false;
    }
    const auto k_Program = Agni::LoadProgram(entry, ParseFixture(entry), root);
    if (!entry.m_Diagnostics.empty() || k_Program.m_Units.size() != 1)
    {
        return false;
    }
    const auto& unit = *k_Program.m_Units.front();
    if (unit.m_Embedded.size() != 4 || unit.m_Embedded[0].m_Bytes != k_Binary ||
        unit.m_Embedded[1].m_Bytes != "first" || unit.m_Embedded[2].m_Bytes != k_Binary ||
        unit.m_Embedded[3].m_Bytes != "last" || unit.m_Module.m_Embeds.size() != 2)
    {
        return false;
    }
    const auto& entries = unit.m_Module.m_Embeds[1].m_Node->m_Args;
    if (entries.size() != 6 || entries[0]->m_Text != "a" || entries[1]->m_Text != "first" ||
        entries[2]->m_Text != "pictures/logo" || entries[3]->m_Text != k_Binary || entries[4]->m_Text != "z" ||
        entries[5]->m_Text != "last")
    {
        return false;
    }
    unsigned listings = 0;
    for (const auto& probe : k_Program.m_InputsLog)
    {
        if (probe.m_Kind == Agni::InputProbe::Kind::DirListing)
        {
            ++listings;
        }
    }
    return listings == 2;
}

[[nodiscard]]
auto RecoverInOrder(const Fs::path& root) -> bool
{
    if (!Write(root / "invalid.txt", "\xff") || !Write(root / "valid.txt", "ok"))
    {
        return false;
    }
    Agni::Source entry{(root / "other.agni").string(),
                       R"(module other;
        fn read() {
            let reserved = @build::embed("NUL.txt");
            let missing = @build::embed("absent");
            let invalid = @build::embed_text("invalid.txt");
            let valid = @build::embed_text("valid.txt");
        })",
                       {}};
    if (!entry.TryValidate())
    {
        return false;
    }
    const DiskSources k_Files;
    const auto k_Program =
        Agni::LoadProgramPartial(entry, ParseFixture(entry), root, nullptr, Agni::host_target(), k_Files);
    if (entry.m_Diagnostics.size() != 3 || entry.m_Diagnostics[0].m_Code != "E0890" ||
        entry.m_Diagnostics[1].m_Code != "E0891" || entry.m_Diagnostics[2].m_Code != "E0894" ||
        k_Program.m_Units.size() != 1)
    {
        return false;
    }
    const auto& unit = *k_Program.m_Units.front();
    if (unit.m_Module.m_Embeds.size() != 4 || unit.m_Embedded.size() != 1 || unit.m_Embedded[0].m_Bytes != "ok")
    {
        return false;
    }
    for (const auto& site : unit.m_Module.m_Embeds)
    {
        if (site.m_Node->m_EmbedPending)
        {
            return false;
        }
    }
    return unit.m_Module.m_Embeds[0].m_Node->m_Text.empty() && unit.m_Module.m_Embeds[1].m_Node->m_Text.empty() &&
           unit.m_Module.m_Embeds[2].m_Node->m_Text.empty() && unit.m_Module.m_Embeds[3].m_Node->m_Text == "ok";
}
} // namespace

auto main() -> int
{
    std::error_code error;
    const auto k_Temp = Fs::temp_directory_path(error);
    if (error)
    {
        return 1;
    }
    const auto k_Stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    const auto k_Root = k_Temp / ("agni-embedded-inputs-" + std::to_string(k_Stamp));
    if (!Fs::create_directory(k_Root, error))
    {
        return 1;
    }
    const bool k_Read = ReadInputs(k_Root);
    const bool k_Recovered = RecoverInOrder(k_Root);
    Fs::remove_all(k_Root, error);
    if (!k_Read)
    {
        std::fputs("Embedded bytes, order or directory probes differ\n", stderr);
    }
    if (!k_Recovered)
    {
        std::fputs("Embed diagnostics or later recovery differ\n", stderr);
    }
    return k_Read && k_Recovered && !error ? 0 : 1;
}
