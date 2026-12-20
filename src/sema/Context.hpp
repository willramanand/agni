#pragma once

#include <mutex>
#include <string>
#include <unordered_map>

#include "sema/DeclarationIndex.hpp"

namespace Agni
{
struct Program;
struct Source;

// One stack owner per check, including nested and incremental checks. Only
// that owner can prepare the body tables. Readers see a const CheckIndex.
struct CheckIndex final
{
    enum class Start
    {
        Declarations,
        Bodies
    };
    explicit CheckIndex(Program& program, Start start = Start::Declarations);
    ~CheckIndex();
    CheckIndex(const CheckIndex&) = delete;
    auto operator=(const CheckIndex&) -> CheckIndex& = delete;

    void PrepareBodies();
    auto Declarations() const -> const DeclarationIndex&
    {
        return m_Declarations;
    }
    auto BodyDeclarations() const -> const DeclarationIndex*
    {
        return m_Declarations.BodiesReady() ? &m_Declarations : nullptr;
    }
    auto EditHash(const Source& source) const -> std::string;

private:
    Program& m_Program;
    const CheckIndex* m_Outer;
    DeclarationIndex m_Declarations;

    // Only diagnostics use this memo. Source addresses can be reused on the
    // next editor check, so the hashes share the scope of the active check.
    mutable std::mutex m_EditLock;
    mutable std::unordered_map<const Source*, std::string> m_EditHashes;
};
} // namespace Agni
