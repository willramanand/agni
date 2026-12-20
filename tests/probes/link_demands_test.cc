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

#include "diagnostics/stop.h"
#include "model/function.h"
#include "model/program.h"
#include "model/unit.h"
#include "partition/partition.h"
#include "source/source_file.h"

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
  crux::Source root;
  crux::Source imported;
  crux::Program program;
  for (auto* source : {&root, &imported}) {
    auto unit = std::make_unique<crux::Unit>();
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
  vendor.c_abi = crux::Function::CAbi::Extern;
  auto& library = vendor.annotations.emplace_back();
  library.space = "link";
  library.name = "library";
  library.text = "sqlite";
  auto& marker = vendor.annotations.emplace_back();
  marker.space = "link";
  marker.name = "vendor";
  crux::ValidateDeclaredLinkLibraries(program);
  crux::Partition partition;
  partition.reached_extern_functions.emplace_back(1, &vendor);
  auto selected =
      crux::TryCollectProgramLinkDemands(program, partition, &VendorRoot);
  Require(selected.has_value(), selected ? "" : selected.error().c_str());
  Require(lookups == 0 &&
              selected->vendor_needed == std::vector<std::string>{"sqlite"} &&
              selected->system_links.empty(),
          "unreached declarations and explicit vendors");
  partition.reached_extern_globals.emplace_back(1, &system);
  selected =
      crux::TryCollectProgramLinkDemands(program, partition, &VendorRoot);
  Require(selected.has_value(), selected ? "" : selected.error().c_str());
  Require(lookups == 1 && selected->system_links ==
                              std::vector<std::string>{"pthread", "dl"},
          "system link order, uniqueness and lazy lookup");
  names.text = "../invalid";
  try {
    crux::ValidateDeclaredLinkLibraries(program);
  } catch (const crux::Stop&) {
    Require(root.diagnostics.size() == 1 && imported.diagnostics.size() == 1 &&
                root.diagnostics[0].code == "E0801" &&
                root.diagnostics[0].message == imported.diagnostics[0].message,
            "diagnostic propagation from imported declaration");
    return;
  }
  Require(false, "invalid library accepted");
}
}  // namespace

int main() {
  Require(crux::ValidDeclaredLinkLibrary(std::string(128, 'a')) &&
              !crux::ValidDeclaredLinkLibrary(std::string(129, 'a')) &&
              !crux::ValidDeclaredLinkLibrary("-bad") &&
              !crux::ValidDeclaredLinkLibrary("a..b"),
          "library name limits");
  Require(crux::VendorArchiveSystemLinks("sqlite", "linux") ==
                  std::vector<std::string_view>{"pthread"} &&
              crux::VendorArchiveSystemLinks("ngtcp2", "windows") ==
                  std::vector<std::string_view>{"ws2_32"},
          "platform dependencies");
  CheckInputs();
}
