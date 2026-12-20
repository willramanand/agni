#pragma once

#include <vector>

#include "partition/Instantiator.hpp"

namespace Agni {

struct Function;

struct MemoTemplate {
  int next_sym = 0;
  bool parallel = false;
  std::vector<Instantiator::ParamWarmSpec> param_types;
};
// Pointers into the checked function and its type declarations are borrowed
// for one replay. Scan once even when the template has many instances.
MemoTemplate AnalyzeMemoTemplate(const Instantiator& instantiator,
                                 const Function& tmpl);

}  // namespace Agni
