#pragma once

#include <filesystem>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "analysis/ResolutionIndex.hpp"
#include "lsp/storage/IndexStorage.hpp"
#include "model/Program.hpp"
#include "source/PackagePlan.hpp"

namespace Agni::Lsp
{
// Per discovery. The loader still resolves imports (including overlays)
// before any checked state is eligible for reuse.
class CheckedDependencies
{
public:
    // False means decoded pointers may have been installed. Discard the
    // program and rerun from source, never mix a failed fixup with a check.
    auto Restore(Program& program, const SourcePlan* plan, const std::filesystem::path& root, ResolutionIndex& index)
        -> bool;
    auto Save(const Program& program, const ResolutionIndex& index) -> size_t;
    size_t m_Reused = 0;

private:
    struct Group
    {
        std::filesystem::path m_Root;
        std::string m_Id;
        std::vector<size_t> m_Units;
        std::set<std::string> m_Requires;
        Digest m_Key{};
        bool m_Ready = false;
        bool m_Hit = false;
    };
    IndexStorage m_Storage;
    std::map<std::string, Group> m_Groups;
    std::vector<Group*> m_Order;
    auto Load(Group& group, Program& program, ResolutionIndex& index) -> bool;
};
} // namespace Agni::Lsp
