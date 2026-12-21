#pragma once

#include <filesystem>
#include <map>
#include <string>
#include <vector>

namespace Agni
{

// Resolved source identities used by the loader, editor and cache key.
struct CompilerPackage
{
    std::filesystem::path m_Root, m_SourceRoot, m_Entry;
    // name/version: optional plan fields; label: the runtime panic path prefix
    // (modules/SourcePlan.cpp). language: optional per-package mode ("legacy" or "2026").
    std::string m_Name, m_Version, m_Label, m_Language;
    std::map<std::string, std::string> m_Dependencies;
    // H5.3a slice 2 (plan schema 2): sorted enabled / declared feature names of
    // this package.
    std::vector<std::string> m_Features, m_DeclaredFeatures;
    // Tree moves allocate under the Windows debug STL. Keep these small input
    // records copyable.
    CompilerPackage() = default;
    CompilerPackage(const CompilerPackage&) = default;
    auto operator=(const CompilerPackage&) -> CompilerPackage& = default;
};
struct SourcePlan
{
    std::string m_EntryPackage, m_Identity;
    // H5.3a slice 2: the active profile chain (`bench`, `release`); empty = by
    // --release.
    std::vector<std::string> m_Profiles;
    std::map<std::string, CompilerPackage> m_Packages;
    SourcePlan() = default;
    SourcePlan(const SourcePlan&) = delete;
    auto operator=(const SourcePlan&) -> SourcePlan& = delete;
};

} // namespace Agni
