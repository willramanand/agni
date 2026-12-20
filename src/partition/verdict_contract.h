#ifndef AGNI_SRC_PARTITION_VERDICT_CONTRACT_H_
#define AGNI_SRC_PARTITION_VERDICT_CONTRACT_H_

#include <cstddef>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>

#include "base/Hash.hpp"
#include "model/Function.hpp"
#include "model/StorePlan.hpp"
#include "model/Type.hpp"
#include "model/WideConstant.hpp"

namespace Agni {

struct Program;
struct Interface;

namespace verdict_internal {
void HashWide(Hasher& h, Wide w);
void HashWideConst(Hasher& h, const WideConstant& wc);
void HashStorePlan(Hasher& h, const StorePlan& plan);
void HashTypeStructural(Hasher& h, const Type& t, int depth = 0);
void HashReceiverView(Hasher& h, const ReceiverView& rv);
void HashFnContract(Hasher& h, const Function& f);
void HashFnSourceOrAst(const Program& program, size_t unit, const Function& f,
                       Hasher& h);
void HashLayoutAndCaps(const Program& program, Hasher& h, const Type& t,
                       std::unordered_set<std::string>& seen_nominals,
                       int depth = 0);
void HashConformanceFor(
    const Program& program, const Interface& iface, const Type& target,
    const std::unordered_map<std::string_view, size_t>& fn_unit_map, Hasher& h);
}  // namespace verdict_internal

}  // namespace Agni

#endif  // AGNI_SRC_PARTITION_VERDICT_CONTRACT_H_
