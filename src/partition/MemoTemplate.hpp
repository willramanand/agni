#pragma once

#include <vector>

#include "partition/Instantiator.hpp"

namespace Agni
{

struct Function;

struct MemoTemplate
{
    int m_NextSym = 0;
    bool m_Parallel = false;
    std::vector<Instantiator::ParamWarmSpec> m_ParamTypes;
};
// Pointers into the checked function and its type declarations are borrowed
// for one replay. Scan once even when the template has many instances.
auto AnalyzeMemoTemplate(const Instantiator& instantiator, const Function& tmpl) -> MemoTemplate;

} // namespace Agni
