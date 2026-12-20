#include "driver/link_demands.h"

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
#include "partition/partition.h"
#include "source/SourceFile.hpp"

namespace {
void Require(bool ok, const char* message) {
  if (!ok) {
    std::fprintf(stderr, "%s\n", message);
    std::exit(1);
  }
}
int lookups = 0;
std::expected<std::filesystem::path, std::string> VendorRoot() {
  ++lookups;
  return std::filesystem::path{};
}
void CheckInputs() {
  Agni::Source root;
  Agni::Source imported;
  Agni::Program program;
  for (auto* source : {&root, &imported}) {
    auto unit = std::make_unique<Agni::Unit>();
    unit->source = source;
    program.units.push_back(std::move(unit));
  }
  auto& module = program.units.back()->module;
  module.name = "imported";
  auto& system = module.globals.emplace_back();
  system.c_extern = true;
  auto& names = system.annotations.emplace_back();
  names.space = "link";
  names.name = "library";
  names.text = "pthread";
  names.more_texts = {"dl", "pthread"};
  auto& vendor = module.functions.emplace_back();
  vendor.c_abi = Agni::Function::CAbi::Extern;
  auto& library = vendor.annotations.emplace_back();
  library.space = "link";
  library.name = "library";
  library.text = "sqlite";
  auto& marker = vendor.annotations.emplace_back();
  marker.space = "link";
  marker.name = "vendor";
  Require(Agni::ValidateDeclaredLinkLibraries(program),
          "valid library rejected");
  Agni::Partition partition;
  partition.reached_extern_functions.emplace_back(1, &vendor);
  auto selected =
      Agni::TryCollectProgramLinkDemands(program, partition, &VendorRoot);
  Require(selected.has_value(), selected ? "" : selected.error().c_str());
  Require(lookups == 0 &&
              selected->vendor_needed == std::vector<std::string>{"sqlite"} &&
              selected->system_links.empty(),
          "unreached declarations and explicit vendors");
  partition.reached_extern_globals.emplace_back(1, &system);
  selected =
      Agni::TryCollectProgramLinkDemands(program, partition, &VendorRoot);
  Require(selected.has_value(), selected ? "" : selected.error().c_str());
  Require(lookups == 1 && selected->system_links ==
                              std::vector<std::string>{"pthread", "dl"},
          "system link order, uniqueness and lazy lookup");
  names.text = "../invalid";
  Require(!Agni::ValidateDeclaredLinkLibraries(program),
          "invalid library accepted");
  Require(root.m_Diagnostics.size() == 1 && imported.m_Diagnostics.size() == 1 &&
              root.m_Diagnostics[0].m_Code == "E0801" &&
              root.m_Diagnostics[0].m_Message == imported.m_Diagnostics[0].m_Message,
          "diagnostic propagation from imported declaration");
}
}  // namespace

int main() {
  Require(Agni::ValidDeclaredLinkLibrary(std::string(128, 'a')) &&
              !Agni::ValidDeclaredLinkLibrary(std::string(129, 'a')) &&
              !Agni::ValidDeclaredLinkLibrary("-bad") &&
              !Agni::ValidDeclaredLinkLibrary("a..b"),
          "library name limits");
  Require(Agni::VendorArchiveSystemLinks("sqlite", "linux") ==
                  std::vector<std::string_view>{"pthread"} &&
              Agni::VendorArchiveSystemLinks("ngtcp2", "windows") ==
                  std::vector<std::string_view>{"ws2_32"},
          "platform dependencies");
  CheckInputs();
}
