#include "source/PackageSpelling.hpp"

#include <cstddef>
#include <map>
#include <memory>
#include <string>
#include <utility>

#include "source/PackagePlan.hpp"

namespace Agni
{

auto BuildPackageSpellings(const SourcePlan& plan) -> std::shared_ptr<const PackageSpellings>
{
    // A label equal to the identity (no usable name, or name and version both
    // repeat) gets a readable stand-in, numbered in identity order.
    std::map<std::string, size_t> repeats;
    auto spellings = std::make_shared<PackageSpellings>();
    for (const auto& [k_Id, k_Package] : plan.m_Packages)
    {
        auto label = k_Package.m_Label;
        if (label.empty() || label == k_Id)
        {
            auto base = k_Package.m_Name.empty() ? std::string("package") : k_Package.m_Name;
            if (!k_Package.m_Name.empty() && !k_Package.m_Version.empty())
            {
                base += '@' + k_Package.m_Version;
            }
            label = base + '#' + std::to_string(++repeats[base]);
        }
        spellings->emplace(k_Id, PackageSpelling{std::move(label), k_Id == plan.m_EntryPackage});
    }
    return spellings;
}
void RegisterPackageNames(const SourcePlan& plan)
{
    SetDefaultPackageSpellings(BuildPackageSpellings(plan));
}

} // namespace Agni
