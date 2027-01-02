#pragma once

#include <cstdint>
#include <string>
#include <unordered_set>
#include <vector>

#include "backend/x64/FunctionIr.hpp"
#include "backend/x64/Object.hpp"
#include "ir/Builder.hpp"

namespace Agni::X64
{

struct FunctionEnvironment
{
    Lowering::IrTypes& m_Types;
    const std::vector<ModVal>& m_ModuleValues;
    const std::unordered_set<std::string>& m_LocalSymbols;
    bool m_IsWindows;
    bool m_IsWindowsGnu;
    bool m_DebugLines;
};

struct EncodedFunction
{
    std::vector<uint8_t> m_Code;
    std::vector<ObjReloc> m_Relocs;
    std::vector<DbgLineEntry> m_Lines;
    std::string m_Error;
};

// Assign stack slots in the function record and return owned machine code.
// All references in the environment are borrowed for this call only.
auto EncodeFunction(FastFunc& fn, FunctionEnvironment environment) -> EncodedFunction;

} // namespace Agni::X64
