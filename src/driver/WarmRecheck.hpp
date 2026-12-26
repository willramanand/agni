#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "daemon/WarmProgram.hpp"

namespace Agni
{
struct BuildIdentity;
struct FileSession;
struct FilePlan;
struct Module;
struct Unit;
enum class IrFault;

struct RecheckOptions
{
    bool m_Executable;
    bool m_Retry;
    bool m_SyntaxFailed;
    IrFault m_Fault;
};

// A hit temporarily transfers ownership of the cached program to the driver.
// A refused attempt either restores the checked baseline or discards it.
// The dirty set is retained for code generation and cache publication.
struct WarmRecheck
{
    bool m_Eligible = false;
    std::string m_IneligibleReason;
    std::string m_MissReason;
    std::string m_Key;
    uint64_t m_Generation = 0;
    std::unique_ptr<WarmProgramEntry> m_Cached;
    WarmPinGuard m_Pin;
    bool m_Reused = false;
    bool m_RootDirty = false;
    std::vector<std::size_t> m_DirtyUnits;
};

auto TryWarmRecheck(FileSession& session, const FilePlan& filePlan, const BuildIdentity& buildIdentity, Module& module,
                    RecheckOptions options) -> WarmRecheck;

auto UnitHasSkippedBody(const Unit& unit) -> bool;
} // namespace Agni
