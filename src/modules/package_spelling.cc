#include "source/package_spelling.h"

#include <cstddef>
#include <map>
#include <memory>
#include <string>
#include <utility>

#include "modules/source_plan.h"

namespace crux {

std::shared_ptr<const PackageSpellings> package_spellings(const SourcePlan& plan) {
    // A label equal to the identity (no usable name, or name and version both repeat) gets a
    // readable stand-in, numbered in identity order.
    std::map<std::string, size_t> repeats;
    auto spellings = std::make_shared<PackageSpellings>();
    for (const auto& [id, package] : plan.packages) {
        auto label = package.label;
        if (label.empty() || label == id) {
            auto base = package.name.empty() ? std::string("package") : package.name;
            if (!package.name.empty() && !package.version.empty()) {
                base += '@' + package.version;
            }
            label = base + '#' + std::to_string(++repeats[base]);
        }
        spellings->emplace(id, PackageSpelling{std::move(label), id == plan.entry_package});
    }
    return spellings;
}
void register_package_names(const SourcePlan& plan) {
    SetDefaultPackageSpellings(package_spellings(plan));
}

} // namespace crux
