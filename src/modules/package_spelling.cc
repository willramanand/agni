#include "source/PackageSpelling.hpp"

#include <cstddef>
#include <map>
#include <memory>
#include <string>
#include <utility>

#include "source/PackagePlan.hpp"

namespace Agni {

std::shared_ptr<const PackageSpellings> BuildPackageSpellings(
    const SourcePlan& plan) {
  // A label equal to the identity (no usable name, or name and version both
  // repeat) gets a readable stand-in, numbered in identity order.
  std::map<std::string, size_t> repeats;
  auto spellings = std::make_shared<PackageSpellings>();
  for (const auto& [id, package] : plan.m_Packages) {
    auto label = package.m_Label;
    if (label.empty() || label == id) {
      auto base = package.m_Name.empty() ? std::string("package") : package.m_Name;
      if (!package.m_Name.empty() && !package.m_Version.empty()) {
        base += '@' + package.m_Version;
      }
      label = base + '#' + std::to_string(++repeats[base]);
    }
    spellings->emplace(
        id, PackageSpelling{std::move(label), id == plan.m_EntryPackage});
  }
  return spellings;
}
void RegisterPackageNames(const SourcePlan& plan) {
  SetDefaultPackageSpellings(BuildPackageSpellings(plan));
}

}  // namespace Agni
