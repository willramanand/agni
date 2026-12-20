#ifndef AGNI_SRC_SEMA_BODY_CLOSURE_SCAN_H_
#define AGNI_SRC_SEMA_BODY_CLOSURE_SCAN_H_

#include <functional>
#include <string>
#include <vector>

namespace crux {

struct Function;

// Resolve a nested literal only when encountered. The owner controls the
// recursion guard and publication of the nested function's captures.
using NestedClosureLookup = std::function<const Function*(const std::string&)>;

// Scan one unmodified body. Save uses and argument slots on the function and
// return the names introduced inside it for the caller's shadowing diagnostics.
void ScanClosure(Function& function, std::vector<std::string>& rebound,
                 const NestedClosureLookup& nested);

}  // namespace crux

#endif  // AGNI_SRC_SEMA_BODY_CLOSURE_SCAN_H_
