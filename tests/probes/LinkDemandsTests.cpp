#include "driver/LinkDemands.hpp"

#include <cstdio>
#include <cstdlib>
#include <expected>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "model/Function.hpp"
#include "model/Program.hpp"
#include "model/Unit.hpp"
#include "partition/Partition.hpp"
#include "source/SourceFile.hpp"

namespace
{
void Require(bool ok, const char* message)
{
    if (!ok)
    {
        std::fprintf(stderr, "%s\n", message);
        std::exit(1);
    }
}
struct LookupCounter
{
    static auto Count() -> int&
    {
        static int lookups = 0;
        return lookups;
    }
};
auto VendorRoot() -> std::expected<std::filesystem::path, std::string>
{
    ++LookupCounter::Count();
    return std::filesystem::path{};
}
void CheckInputs()
{
    Agni::Source root;
    Agni::Source imported;
    Agni::Program program;
    for (auto* source : {&root, &imported})
    {
        auto unit = std::make_unique<Agni::Unit>();
        unit->m_Source = source;
        program.m_Units.push_back(std::move(unit));
    }
    auto& module = program.m_Units.back()->m_Module;
    module.m_Name = "imported";
    auto& system = module.m_Globals.emplace_back();
    system.m_CExtern = true;
    auto& names = system.m_Annotations.emplace_back();
    names.m_Space = "link";
    names.m_Name = "library";
    names.m_Text = "pthread";
    names.m_MoreTexts = {"dl", "pthread"};
    auto& vendor = module.m_Functions.emplace_back();
    vendor.m_CAbi = Agni::Function::CAbi::Extern;
    auto& library = vendor.m_Annotations.emplace_back();
    library.m_Space = "link";
    library.m_Name = "library";
    library.m_Text = "sqlite";
    auto& marker = vendor.m_Annotations.emplace_back();
    marker.m_Space = "link";
    marker.m_Name = "vendor";
    Require(Agni::ValidateDeclaredLinkLibraries(program), "valid library rejected");
    Agni::Partition partition;
    partition.m_ReachedExternFunctions.emplace_back(1, &vendor);
    auto selected = Agni::TryCollectProgramLinkDemands(program, partition, &VendorRoot);
    Require(selected.has_value(), selected ? "" : selected.error().c_str());
    Require(LookupCounter::Count() == 0 && selected->m_VendorNeeded == std::vector<std::string>{"sqlite"} &&
                selected->m_SystemLinks.empty(),
            "unreached declarations and explicit vendors");
    partition.m_ReachedExternGlobals.emplace_back(1, &system);
    selected = Agni::TryCollectProgramLinkDemands(program, partition, &VendorRoot);
    Require(selected.has_value(), selected ? "" : selected.error().c_str());
    Require(LookupCounter::Count() == 1 && selected->m_SystemLinks == std::vector<std::string>{"pthread", "dl"},
            "system link order, uniqueness and lazy lookup");
    names.m_Text = "../invalid";
    Require(!Agni::ValidateDeclaredLinkLibraries(program), "invalid library accepted");
    Require(root.m_Diagnostics.size() == 1 && imported.m_Diagnostics.size() == 1 &&
                root.m_Diagnostics[0].m_Code == "E0801" &&
                root.m_Diagnostics[0].m_Message == imported.m_Diagnostics[0].m_Message,
            "diagnostic propagation from imported declaration");
}
} // namespace

auto main() -> int
{
    Require(Agni::ValidDeclaredLinkLibrary(std::string(128, 'a')) &&
                !Agni::ValidDeclaredLinkLibrary(std::string(129, 'a')) && !Agni::ValidDeclaredLinkLibrary("-bad") &&
                !Agni::ValidDeclaredLinkLibrary("a..b"),
            "library name limits");
    Require(Agni::VendorArchiveSystemLinks("sqlite", "linux") == std::vector<std::string_view>{"pthread"} &&
                Agni::VendorArchiveSystemLinks("ngtcp2", "windows") == std::vector<std::string_view>{"ws2_32"},
            "platform dependencies");
    CheckInputs();
}
