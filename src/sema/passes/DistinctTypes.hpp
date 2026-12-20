#pragma once

#include <functional>

namespace Agni
{

struct Enumeration;
struct Structure;
struct Unit;
class DeclarationRecovery;

struct DistinctTypeRangeChecks
{
    std::function<void(const Structure&)> m_CEnumRanges;
    std::function<void(Enumeration&)> m_BackedEnumRanges;
};

// H3.1c / R6a.7 / HX1.5: validate distinct types, c enums, and integer-backed
// enum declarations (and populate sequential discriminants for unbacked enums).
void CheckDistinctTypesAndEnums(Unit& unit, DeclarationRecovery& recovery,
                                const DistinctTypeRangeChecks& rangeChecks = {});

} // namespace Agni
