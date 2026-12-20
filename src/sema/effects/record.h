#ifndef AGNI_SRC_SEMA_EFFECTS_RECORD_H_
#define AGNI_SRC_SEMA_EFFECTS_RECORD_H_

#include <memory>
#include <string>
#include <vector>

#include "model/BodyEffects.hpp"

namespace Agni {

struct Program;
struct Structure;
struct Enumeration;
struct Interface;
struct InstanceCall;
struct Function;
struct Type;

// A temporary view of one active effect scope. Serial checks append to
// pending records, speculative bodies to their worker's result. A failed
// capture taints the whole plain function even after diagnostics recover.
class EffectRecorder {
 public:
  EffectRecorder(const Program& program, const std::string& function,
                 bool& failed, std::vector<RecordedEffect>* pending,
                 BodyEffects* trace)
      : program_(program),
        function_(function),
        failed_(failed),
        pending_(pending),
        trace_(trace) {}
  void TypeInstance(const Structure* structure, const Enumeration* enumeration,
                    const std::vector<Type>& args);
  void Tuple(const std::vector<Type>& elements);
  void ResultShape(const Type& result);
  void DynamicCall(
      const Interface& iface, const Type& concrete,
      const std::vector<std::shared_ptr<const InstanceCall>>& slot_calls);
  void FunctionArgs(SummaryEffect kind, const Function& fn,
                    const std::vector<Type>& args, bool concrete);
  void AsyncOperation(const Function& fn);

 private:
  void Push(RecordedEffect effect);
  const Program& program_;
  const std::string& function_;
  bool& failed_;
  std::vector<RecordedEffect>* pending_;
  BodyEffects* trace_;
};

}  // namespace Agni

#endif  // AGNI_SRC_SEMA_EFFECTS_RECORD_H_
