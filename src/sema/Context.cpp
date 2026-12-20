#include "sema/Context.hpp"

#include <mutex>
#include <string>

#include "diagnostic_render.hpp"
#include "model/Program.hpp"
#include "source/SourceFile.hpp"

namespace Agni
{
CheckIndex::CheckIndex(Program& program, Start start)
    : m_Program(program), m_Outer(program.m_CheckIndex), m_Declarations(program)
{
    if (start == Start::Bodies)
    {
        PrepareBodies();
    }
    m_Program.m_CheckIndex = this;
}

CheckIndex::~CheckIndex()
{
    m_Program.m_CheckIndex = m_Outer;
}

void CheckIndex::PrepareBodies()
{
    m_Declarations.BuildBodyIndexes(m_Program);
}

auto CheckIndex::EditHash(const Source& source) const -> std::string
{
    const std::lock_guard k_Guard(m_EditLock);
    const auto [k_Entry, k_Inserted] = m_EditHashes.try_emplace(&source);
    if (k_Inserted)
    {
        k_Entry->second = sha256_hex(source.m_Text);
    }
    return k_Entry->second;
}
} // namespace Agni
