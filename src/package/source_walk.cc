#include "project.hpp"
#include "git_source.hpp"
#include <algorithm>
#include <set>
#include <vector>
#include "package/manifest.h"
#include "package/paths.h"
#include <filesystem>

namespace crux::project::internal {
namespace {

// Regular .agni files under `directory`, in sorted order. Links are neither followed nor
// formatted (a rename would replace the link), and `package_root`, when given, keeps the walk
// inside that package: a nested directory with its own manifest is another package.
void CollectSources(const fs::path& directory, const fs::path* package_root,
                     std::set<fs::path>& sources) {
    if (!fs::is_directory(directory)) {
        return;
    }
    for (auto iterator = fs::recursive_directory_iterator(directory);
         iterator != fs::recursive_directory_iterator(); ++iterator) {
        const auto& entry = *iterator;
        const auto own = entry.symlink_status().type();
        if (own == fs::file_type::directory) {
            const auto name = entry.path().filename().string();
            if (name.starts_with('.') || UnownedDirectories().contains(name) ||
                (package_root && entry.path() != *package_root && HasManifest(entry.path()))) {
                iterator.disable_recursion_pending();
            }
            continue;
        }
        if (own == fs::file_type::regular && entry.path().extension() == ".agni") {
            sources.insert(entry.path().lexically_normal());
        }
    }
}


} // namespace
} // namespace crux::project::internal

namespace crux::project {

std::vector<fs::path> package_sources(const fs::path& root) {
    const auto package = internal::ReadPackage(GitFetch::unprepared, root, root, {}, {}, nullptr, nullptr, false);
    std::set<fs::path> sources;
    for (const auto& directory : {package.source_root, root / "tests", root / "examples"}) {
        internal::CollectSources(directory, &root, sources);
    }
    if (fs::is_regular_file(package.entry) && package.entry.extension() == ".agni") {
        sources.insert(package.entry.lexically_normal());
    }
    return {sources.begin(), sources.end()};
}


std::vector<fs::path> module_sources(const Package& package) {
    std::set<fs::path> sources;
    internal::CollectSources(package.source_root, &package.root, sources);
    // A source root that is the package root also holds the tests and examples, which are
    // programs of their own, not modules of the package.
    if (fs::is_directory(package.source_root) &&
        fs::equivalent(package.source_root, package.root)) {
        for (const auto& name : {"tests", "examples"}) {
            const auto skipped = (package.root / name).lexically_normal();
            std::erase_if(sources, [&](const fs::path& file) {
                return std::mismatch(skipped.begin(), skipped.end(), file.begin(), file.end())
                           .first == skipped.end();
            });
        }
    }
    return {sources.begin(), sources.end()};
}


std::vector<fs::path> directory_sources(const fs::path& directory) {
    std::set<fs::path> sources;
    internal::CollectSources(directory, nullptr, sources);
    return {sources.begin(), sources.end()};
}


} // namespace crux::project
