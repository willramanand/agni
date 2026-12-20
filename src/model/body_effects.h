#ifndef AGNI_SRC_MODEL_BODY_EFFECTS_H_
#define AGNI_SRC_MODEL_BODY_EFFECTS_H_

#include <bitset>
#include <cstddef>
#include <string>
#include <vector>

namespace crux {

// L4.1 observations are per build. They never enter the wire format or decide
// eligibility.
enum class SummaryEffect {
  kTypeInstance,
  kTuple,
  kResultShape,
  kDynamicCall,
  kGenericCall,
  kClosure,
  kAsyncOperation,
  kAsyncPoll,
  kOperationPoll,
  kWriteInstance,
  kDiagnostic,
  kRegistry,
  kBorrowDiagnostic,
  kCount
};
struct BodyEffects {
  std::bitset<static_cast<size_t>(SummaryEffect::kCount)> kinds;
  SummaryEffect first = SummaryEffect::kCount;
  void Add(SummaryEffect kind) {
    if (kinds.none()) {
      first = kind;
    }
    kinds.set(static_cast<size_t>(kind));
  }
};

constexpr size_t kSummaryEffectLimit = size_t{1}
                                       << 20;  // L4.2: max fx records per unit
constexpr size_t kSummaryEffectArgLimit =
    size_t{1} << 12;  // L4.2: max args per fx record
constexpr size_t kSummaryEffectStrLimit =
    size_t{1} << 16;  // L4.2: max string/key bytes per field
constexpr size_t kSummaryEffectDepthLimit =
    32;  // L4.2: max bracket nesting depth
struct RecordedEffect {
  SummaryEffect kind{};
  std::string primary;
  std::string member;
  std::vector<std::string> args;
  bool operator==(const RecordedEffect&) const = default;
};

bool ValidateRecordedEffect(const RecordedEffect& effect);

}  // namespace crux

#endif  // AGNI_SRC_MODEL_BODY_EFFECTS_H_
