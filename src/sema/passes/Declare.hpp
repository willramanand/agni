#pragma once

#include <map>

namespace Agni
{

struct Function;
struct Program;
class CSymbolTable;
class DeclarationRecovery;

// Shared only across the declaration and signature passes. A lifted literal
// inherits its lexical parent's resolved bounds, even after AST replay.
struct LexicalBinder
{
    const Function* m_Parent = nullptr;
    bool m_BoundsReady = false;
};
using LexicalBinders = std::map<const Function*, LexicalBinder>;

class PhaseUnits;
void DeclareProgram(Program& program, const PhaseUnits& phaseUnits, DeclarationRecovery& recovery,
                    LexicalBinders& lexicalBinders, CSymbolTable& cSymbols);
} // namespace Agni
